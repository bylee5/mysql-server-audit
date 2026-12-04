#!/bin/bash
# Entrypoint for sanitizer runs (tests/integration/sanitize.sh).
#
# The sanitizer runtime (SAN_PRELOAD) must be preloaded into mysqld only.
# The official mysqld carries a file capability (cap_sys_nice), so the
# dynamic loader runs it in secure-execution mode and ignores LD_PRELOAD.
# A copy has no capabilities. /usr/local/sbin comes first in PATH, so
# docker-entrypoint.sh starts the wrapper below instead of /usr/sbin/mysqld.
# Pass --basedir=/usr so that the copy finds the usual files.
set -e
cp /usr/sbin/mysqld /usr/local/sbin/mysqld.bin
cat > /usr/local/sbin/mysqld <<'EOF'
#!/bin/bash
export LD_PRELOAD="$SAN_PRELOAD"
export LD_LIBRARY_PATH=/san/lib  # libubsan for the ASAN+UBSAN plugin
if [ -n "${SAN_SETARCH:-}" ]; then
  # TSAN of GCC 11 needs a fixed address layout on recent kernels
  exec /san/lib/setarch "$(uname -m)" -R /usr/local/sbin/mysqld.bin "$@"
fi
exec /usr/local/sbin/mysqld.bin "$@"
EOF
chmod 755 /usr/local/sbin/mysqld
exec docker-entrypoint.sh "$@"
