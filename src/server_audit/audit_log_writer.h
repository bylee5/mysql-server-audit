/* Copyright (c) 2026, server_audit for MySQL Community 8.4 authors.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation. */

#ifndef SERVER_AUDIT_AUDIT_LOG_WRITER_H
#define SERVER_AUDIT_AUDIT_LOG_WRITER_H

/*
  Audit log file writer.

  Session threads append formatted lines to an in-memory buffer; a single
  writer thread moves the buffer to the file. The writer collects lines for
  up to kFlushInterval (or until the buffer is half full) before writing, so
  that a busy server does not pay a thread wake-up and a write() call per
  line. File naming and rotation are
  the same as MariaDB's file_logger (server_audit.log, server_audit.log.1,
  ...). This file does not depend on server internals.
*/

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace server_audit {

enum class WriteStrategy {
  /* Buffered. When the buffer is full, droppable (DML) lines are dropped
     and the other lines wait. Default. */
  ASYNC = 0,
  /* Buffered. When the buffer is full every line waits (no loss). */
  ASYNC_NOLOSS = 1,
  /* Buffered. When the buffer is full every line is dropped. */
  PERFORMANCE = 2,
  /* No buffer: the session thread writes the line itself. */
  SYNC = 3,
};

struct WriterConfig {
  std::string path;              /* resolved file path */
  uint64_t rotate_size = 1000000;
  unsigned rotations = 9;        /* 0 = never rotate */
  size_t buffer_size = 8 << 20;
  WriteStrategy strategy = WriteStrategy::ASYNC;
  unsigned file_mode = 0640;
};

/* Message sink for the server error log. level: 0=info 1=warning 2=error */
using ErrorReporter = void (*)(int level, const char *message);

/*
  Turn the server_audit_file_path value into a file name:
  empty -> "server_audit.log", existing directory -> dir/server_audit.log.
*/
std::string resolve_log_path(const std::string &file_path);

class LogWriter {
 public:
  /* Longest time a line stays in the buffer (buffered strategies). */
  static constexpr std::chrono::milliseconds kFlushInterval{10};

  LogWriter() = default;
  ~LogWriter() { stop(); }
  LogWriter(const LogWriter &) = delete;
  LogWriter &operator=(const LogWriter &) = delete;

  void set_error_reporter(ErrorReporter r) { reporter_ = r; }

  /* Open the file and start the writer thread. */
  bool start(const WriterConfig &cfg, std::string *err);
  /* Write everything still buffered, stop the thread, close the file. */
  void stop();
  bool running() const { return running_.load(); }

  /*
    Queue one or more complete lines. `droppable` marks low priority lines
    (DML) that may be dropped when the buffer is full.
    Returns false if the line was dropped.
  */
  bool write(std::string_view lines, bool droppable);

  /* Rotate at the next opportunity (server_audit_file_rotate_now). */
  void rotate_now();
  /* Switch to another file (server_audit_file_path). */
  bool reopen(const std::string &path, std::string *err);
  void set_rotation(uint64_t rotate_size, unsigned rotations);

  /* Status */
  std::string current_path();
  std::string last_error();
  bool active() const { return active_.load(); }
  uint64_t events_written() const { return events_written_.load(); }
  uint64_t events_lost() const { return events_lost_.load(); }
  uint64_t writes_failed() const { return writes_failed_.load(); }

 private:
  void writer_loop();
  std::unique_lock<std::mutex> drain_and_lock_file();
  /* All below require file_mutex_. */
  bool open_file_locked(std::string *err);
  void close_file_locked();
  /* Writes complete lines; returns the number of lines written. Lines that
     could not be written are counted in events_lost_. */
  uint64_t write_data_locked(std::string_view data);
  bool write_all_locked(const char *p, size_t len);
  void rotate_locked();
  std::string rotated_name(unsigned n) const;
  void set_error_locked(const std::string &msg, bool report);
  void write_failed_locked(uint64_t lines_lost);
  void write_succeeded_locked();
  void report_drop();

  /* While writes fail (e.g. disk full) the error log gets at most one
     failure message per kFailureReportInterval, and one message when
     writing works again after a reported failure. A disk that is almost
     full alternates between failing and working writes; failures that
     start within the interval are not reported on their own, their lost
     events are added to the next message. */
  static constexpr int64_t kFailureReportInterval = 60; /* seconds */

  /* configuration (rotation fields guarded by file_mutex_) */
  WriteStrategy strategy_ = WriteStrategy::ASYNC;
  size_t capacity_ = 8 << 20;
  unsigned file_mode_ = 0640;
  ErrorReporter reporter_ = nullptr;

  /* file state */
  std::mutex file_mutex_;
  std::string path_;
  int fd_ = -1;
  uint64_t size_ = 0;
  uint64_t rotate_size_ = 1000000;
  unsigned rotations_ = 9;
  std::string last_error_;
  bool failing_ = false;            /* the last write failed */
  bool failure_reported_ = false;   /* the current failure was reported */
  int64_t failure_reported_at_ = 0; /* steady clock seconds */
  uint64_t lost_since_report_ = 0;  /* lines lost since the last report */
  uint64_t lost_while_failing_ = 0; /* lines lost since the failure began */

  /* buffer state */
  std::mutex buf_mutex_;
  std::condition_variable cv_data_;
  std::condition_variable cv_space_;
  std::string front_;
  uint64_t front_events_ = 0;
  bool stop_requested_ = false;
  bool writing_ = false;        /* writer thread is writing a batch */
  unsigned drain_waiters_ = 0;  /* threads waiting in drain_and_lock_file */

  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> active_{false};
  std::atomic<uint64_t> events_written_{0};
  std::atomic<uint64_t> events_lost_{0};
  std::atomic<uint64_t> writes_failed_{0};
  std::atomic<int64_t> last_drop_report_{0};
};

}  // namespace server_audit

#endif  // SERVER_AUDIT_AUDIT_LOG_WRITER_H
