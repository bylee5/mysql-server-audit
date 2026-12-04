/* Copyright (c) 2026, server_audit for MySQL Community 8.4 authors.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   Rotation logic follows MariaDB mysys/file_logger.c (GPLv2). */

#include "audit_log_writer.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace server_audit {

static constexpr const char *kDefaultFileName = "server_audit.log";

std::string resolve_log_path(const std::string &file_path) {
  size_t start = file_path.find_first_not_of(' ');
  if (start == std::string::npos) return kDefaultFileName;
  std::string p = file_path.substr(start);

  struct stat st;
  if (stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
    if (p.back() != '/') p.push_back('/');
    p.append(kDefaultFileName);
  }
  return p;
}

static unsigned n_dig(unsigned i) { return i == 0 ? 0 : i < 10 ? 1 : i < 100 ? 2 : 3; }

static size_t count_lines(std::string_view s) {
  return static_cast<size_t>(std::count(s.begin(), s.end(), '\n'));
}

/* ------------------------------------------------------------------ */

bool LogWriter::start(const WriterConfig &cfg, std::string *err) {
  stop();

  strategy_ = cfg.strategy;
  capacity_ = std::max<size_t>(cfg.buffer_size, 4096);
  file_mode_ = cfg.file_mode;
  {
    std::lock_guard<std::mutex> fl(file_mutex_);
    path_ = cfg.path;
    rotate_size_ = cfg.rotate_size;
    rotations_ = cfg.rotations;
    if (!open_file_locked(err)) return false;
  }
  {
    std::lock_guard<std::mutex> bl(buf_mutex_);
    stop_requested_ = false;
    front_.clear();
    front_.reserve(capacity_);
    front_events_ = 0;
  }
  if (strategy_ != WriteStrategy::SYNC)
    thread_ = std::thread(&LogWriter::writer_loop, this);
  running_ = true;
  return true;
}

void LogWriter::stop() {
  if (!running_.exchange(false)) return;
  {
    std::lock_guard<std::mutex> bl(buf_mutex_);
    stop_requested_ = true;
  }
  cv_data_.notify_all();
  cv_space_.notify_all();
  if (thread_.joinable()) thread_.join();

  std::lock_guard<std::mutex> fl(file_mutex_);
  close_file_locked();
  active_ = false;
}

bool LogWriter::write(std::string_view lines, bool droppable) {
  if (lines.empty()) return true;

  auto write_direct = [&] {
    std::lock_guard<std::mutex> fl(file_mutex_);
    events_written_.fetch_add(write_data_locked(lines));
    return true;
  };

  if (!running_.load()) return false; /* logging is off */
  if (strategy_ == WriteStrategy::SYNC) return write_direct();

  std::unique_lock<std::mutex> lk(buf_mutex_);
  if (stop_requested_) {
    lk.unlock();
    return write_direct();
  }

  auto has_room = [&] {
    return front_.empty() || front_.size() + lines.size() <= capacity_ ||
           stop_requested_;
  };

  if (!has_room()) {
    const bool drop =
        strategy_ == WriteStrategy::PERFORMANCE ||
        (strategy_ == WriteStrategy::ASYNC && droppable);
    if (drop) {
      lk.unlock();
      events_lost_.fetch_add(count_lines(lines));
      report_drop();
      return false;
    }
    cv_data_.notify_one(); /* the buffer is full: do not wait for the timer */
    cv_space_.wait(lk, has_room);
    if (stop_requested_) {
      lk.unlock();
      return write_direct();
    }
  }

  /*
    Wake the writer for the first line of a batch (it then waits up to
    kFlushInterval for more) and when the buffer gets half full. Other lines
    only append: notify_one without a waiter costs no system call.
  */
  const size_t half = capacity_ / 2;
  const bool was_empty = front_.empty();
  const bool was_below_half = front_.size() < half;
  front_.append(lines.data(), lines.size());
  front_events_ += count_lines(lines);
  const bool wake = was_empty || (was_below_half && front_.size() >= half);
  lk.unlock();
  if (wake) cv_data_.notify_one();
  return true;
}

void LogWriter::writer_loop() {
  std::string back;
  back.reserve(capacity_);
  const size_t half = capacity_ / 2;
  std::unique_lock<std::mutex> lk(buf_mutex_);
  for (;;) {
    /* idle: sleep until there is something to write */
    cv_data_.wait(lk, [&] { return !front_.empty() || stop_requested_; });
    if (front_.empty() && stop_requested_) break;
    /* collect more lines, unless somebody needs the buffer written now */
    cv_data_.wait_for(lk, kFlushInterval, [&] {
      return stop_requested_ || drain_waiters_ > 0 || front_.size() >= half;
    });

    back.swap(front_);
    front_events_ = 0;
    writing_ = true;
    lk.unlock();
    cv_space_.notify_all();

    {
      std::lock_guard<std::mutex> fl(file_mutex_);
      events_written_.fetch_add(write_data_locked(back));
    }
    back.clear();
    lk.lock();
    writing_ = false;
    cv_space_.notify_all();
  }
}

/*
  Lock order is always buf_mutex_ -> file_mutex_ (nobody waits for
  buf_mutex_ while holding file_mutex_). Waiting for an empty buffer and no
  write in flight guarantees that lines queued before the call end up in
  the old file.
*/
std::unique_lock<std::mutex> LogWriter::drain_and_lock_file() {
  if (strategy_ != WriteStrategy::SYNC && running_.load()) {
    std::unique_lock<std::mutex> bl(buf_mutex_);
    ++drain_waiters_;
    cv_data_.notify_one(); /* flush now instead of after kFlushInterval */
    cv_space_.wait(bl, [&] {
      return (front_.empty() && !writing_) || stop_requested_;
    });
    --drain_waiters_;
    return std::unique_lock<std::mutex>(file_mutex_);
    /* bl released after file_mutex_ is taken */
  }
  return std::unique_lock<std::mutex>(file_mutex_);
}

void LogWriter::rotate_now() {
  if (!running_.load()) return;
  auto fl = drain_and_lock_file();
  rotate_locked();
}

bool LogWriter::reopen(const std::string &path, std::string *err) {
  auto fl = drain_and_lock_file();
  const std::string old_path = path_;
  close_file_locked();
  path_ = path;
  if (open_file_locked(err)) return true;
  /* Keep logging to the previous file if the new one cannot be opened. */
  path_ = old_path;
  std::string ignored;
  open_file_locked(&ignored);
  return false;
}

void LogWriter::set_rotation(uint64_t rotate_size, unsigned rotations) {
  std::lock_guard<std::mutex> fl(file_mutex_);
  rotate_size_ = rotate_size;
  rotations_ = rotations;
}

std::string LogWriter::current_path() {
  std::lock_guard<std::mutex> fl(file_mutex_);
  return fd_ >= 0 ? path_ : std::string();
}

std::string LogWriter::last_error() {
  std::lock_guard<std::mutex> fl(file_mutex_);
  return last_error_;
}

/* ------------------------------------------------------------------ */
/* File handling (file_mutex_ held)                                    */
/* ------------------------------------------------------------------ */

bool LogWriter::open_file_locked(std::string *err) {
  int fd = ::open(path_.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC,
                  static_cast<mode_t>(file_mode_));
  if (fd < 0) {
    std::string msg = "Could not create file '" + path_ + "': " +
                      std::strerror(errno);
    set_error_locked(msg, false);
    if (err) *err = msg;
    active_ = false;
    return false;
  }
  (void)fchmod(fd, static_cast<mode_t>(file_mode_));
  struct stat st;
  size_ = (fstat(fd, &st) == 0) ? static_cast<uint64_t>(st.st_size) : 0;
  fd_ = fd;
  last_error_.clear();
  active_ = true;
  return true;
}

void LogWriter::close_file_locked() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

std::string LogWriter::rotated_name(unsigned n) const {
  char suffix[16];
  snprintf(suffix, sizeof(suffix), ".%0*u", static_cast<int>(n_dig(rotations_)),
           n);
  return path_ + suffix;
}

/* MariaDB do_rotate(): shift path.(N-1) -> path.N ... path -> path.1 */
void LogWriter::rotate_locked() {
  if (rotations_ == 0) return;

  for (unsigned i = rotations_ - 1; i > 0; --i) {
    std::string from = rotated_name(i);
    if (access(from.c_str(), F_OK) == 0 &&
        ::rename(from.c_str(), rotated_name(i + 1).c_str()) != 0) {
      set_error_locked("Could not rename '" + from + "': " +
                           std::strerror(errno),
                       true);
      return;
    }
  }
  close_file_locked();
  if (::rename(path_.c_str(), rotated_name(1).c_str()) != 0)
    set_error_locked("Could not rename '" + path_ + "': " +
                         std::strerror(errno),
                     true);
  std::string err;
  if (!open_file_locked(&err)) {
    writes_failed_.fetch_add(1);
    if (reporter_) reporter_(2, err.c_str());
  }
}

/*
  Writes all of [p, p + len) or nothing: when a write fails part way (e.g.
  the disk filled up), the part already written is truncated away so the
  file never ends with a partial line.
*/
bool LogWriter::write_all_locked(const char *p, size_t len) {
  if (fd_ < 0) {
    if (!running_.load()) return false;
    std::string err;
    if (!open_file_locked(&err)) return false;
  }
  uint64_t written = 0; /* by this call */
  while (len > 0) {
    ssize_t n = ::write(fd_, p, len);
    if (n < 0) {
      if (errno == EINTR) continue;
      const int write_errno = errno;
      if (written > 0) {
        /* Cut what this call wrote, measured from the real end of the file
           (size_ may be stale, e.g. after logrotate copytruncate). */
        struct stat st;
        if (fstat(fd_, &st) == 0 &&
            static_cast<uint64_t>(st.st_size) >= written &&
            ::ftruncate(fd_, st.st_size - static_cast<off_t>(written)) == 0)
          size_ = static_cast<uint64_t>(st.st_size) - written;
      }
      set_error_locked(std::string("Write to '") + path_ + "' failed: " +
                           std::strerror(write_errno),
                       false);
      active_ = false;
      return false;
    }
    p += n;
    len -= static_cast<size_t>(n);
    size_ += static_cast<uint64_t>(n);
    written += static_cast<uint64_t>(n);
  }
  active_ = true;
  return true;
}

/*
  Write complete lines. Like MariaDB, the size is checked before each line:
  when the file reached rotate_size it is rotated first, so a file can
  exceed the limit by at most one line.
*/
uint64_t LogWriter::write_data_locked(std::string_view data) {
  uint64_t written = 0;
  size_t off = 0;
  while (off < data.size()) {
    size_t end = data.size();
    if (rotations_ > 0) {
      if (size_ >= rotate_size_) rotate_locked();
      const uint64_t room = rotate_size_ > size_ ? rotate_size_ - size_ : 1;
      const uint64_t probe = off + room - 1;
      if (probe < data.size()) {
        size_t nl = data.find('\n', static_cast<size_t>(probe));
        end = (nl == std::string_view::npos) ? data.size() : nl + 1;
      }
    }
    if (!write_all_locked(data.data() + off, end - off)) {
      writes_failed_.fetch_add(1);
      write_failed_locked(count_lines(data.substr(off)));
      return written;
    }
    written += count_lines(data.substr(off, end - off));
    off = end;
  }
  write_succeeded_locked();
  return written;
}

void LogWriter::set_error_locked(const std::string &msg, bool report) {
  last_error_ = msg;
  if (report && reporter_) reporter_(2, msg.c_str());
}

static int64_t steady_seconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

/* Counts the lost lines and reports without flooding the error log. */
void LogWriter::write_failed_locked(uint64_t lines_lost) {
  events_lost_.fetch_add(lines_lost);
  lost_since_report_ += lines_lost;
  lost_while_failing_ += lines_lost;
  const int64_t now = steady_seconds();
  const bool interval_passed = failure_reported_at_ == 0 ||
                               now - failure_reported_at_ >= kFailureReportInterval;
  const bool new_failure = !failing_;
  failing_ = true;
  if (!interval_passed) return;

  if (reporter_) {
    std::string msg = last_error_;
    if (new_failure && lost_since_report_ == lines_lost) {
      msg += ". Audit events are lost until the file can be written again "
             "(see Server_audit_events_lost).";
    } else {
      char counts[160];
      snprintf(counts, sizeof(counts),
               " (writes keep failing, %llu events lost since the last "
               "message).",
               static_cast<unsigned long long>(lost_since_report_));
      msg += counts;
    }
    reporter_(2, msg.c_str());
  }
  failure_reported_at_ = now;
  failure_reported_ = true;
  lost_since_report_ = 0;
}

void LogWriter::write_succeeded_locked() {
  if (!failing_) return;
  failing_ = false;
  last_error_.clear();
  if (!failure_reported_) return; /* reported with the next failure */
  failure_reported_ = false;
  if (reporter_) {
    char msg[256];
    snprintf(msg, sizeof(msg),
             "Writing to '%s' works again; %llu events were lost while it "
             "failed.",
             path_.c_str(),
             static_cast<unsigned long long>(lost_while_failing_));
    reporter_(1, msg);
  }
  lost_while_failing_ = 0;
  lost_since_report_ = 0;
}

/* At most one warning per second about dropped events. */
void LogWriter::report_drop() {
  if (!reporter_) return;
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  int64_t last = last_drop_report_.load();
  if (now != last && last_drop_report_.compare_exchange_strong(last, now)) {
    char msg[160];
    snprintf(msg, sizeof(msg),
             "Audit buffer full, events dropped (total lost: %llu). "
             "Consider increasing server_audit_buffer_size.",
             static_cast<unsigned long long>(events_lost_.load()));
    reporter_(1, msg);
  }
}

}  // namespace server_audit
