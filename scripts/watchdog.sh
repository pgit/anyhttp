#!/usr/bin/env bash
#
# Runs a command and, if it is still running after SECONDS, shows what it is doing before killing
# it: each thread's state, CPU time and kernel wait channel, twice, a few seconds apart, so that a
# spin shows as CPU time that grows; gdb's backtraces of all threads, where gdb may attach; and
# the sanitizer's report of a SIGABRT, which has the stack of the thread that takes it.
#
# A test that hangs in CI then fails its step with that, instead of holding the runner until the
# job's timeout cancels it without a word.
#
# Usage: scripts/watchdog.sh SECONDS COMMAND [ARGS...]
#
set -u

limit=$1
shift

# A sanitizer prints the stack of the thread a SIGABRT lands on, if asked to.
export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}handle_abort=1"
export TSAN_OPTIONS="${TSAN_OPTIONS:+$TSAN_OPTIONS:}handle_abort=1"

#
# Yama lets a process trace its descendants only, and gdb is not the command's parent: the command
# names any process as its tracer, with PR_SET_PTRACER (0x59616d61), which outlives the exec.
#
if command -v gdb >/dev/null && command -v python3 >/dev/null; then
   python3 -I -c '
import ctypes, os, sys
ctypes.CDLL(None, use_errno=True).prctl(0x59616d61, ctypes.c_ulong(-1), 0, 0, 0)
os.execvp(sys.argv[1], sys.argv[1:])' "$@" &
else
   "$@" &
fi
pid=$!

for ((i = 0; i < limit; ++i)); do
   if ! kill -0 "$pid" 2>/dev/null; then
      wait "$pid"
      exit $?
   fi
   sleep 1
done

threads() {
   echo "--- threads of $pid: tid, state, utime+stime in ticks, wait channel"
   for task in /proc/"$pid"/task/*; do
      read -r -a stat <"$task/stat" || continue
      # After the command name in parentheses, which has no spaces here: state is field 3,
      # utime and stime are 14 and 15.
      echo "${task##*/} ${stat[2]} $((stat[13] + stat[14])) $(cat "$task/wchan" 2>/dev/null)"
   done
}

echo
echo "=== watchdog: '$*' is still running after $limit s"
threads
sleep 5
threads

# What a wait on the network waits for: the state and queues of every TCP socket, the process's
# own with its file descriptors. The tests use loopback addresses only.
echo "--- TCP sockets"
if command -v ss >/dev/null; then
   ss -tanpoi '( src 127.0.0.0/8 )' 2>&1 | sed 's/ *$//'
else
   cat /proc/net/tcp /proc/net/tcp6 2>&1
fi
echo "--- file descriptors of $pid"
ls -l /proc/"$pid"/fd 2>&1 | grep -v '^total'

if command -v gdb >/dev/null; then
   echo "--- gdb"
   timeout 120 gdb -p "$pid" -batch -nx -ex 'set pagination off' -ex 'thread apply all bt' 2>&1 |
      grep -v '^\[New LWP\|^warning: .*debug' || true
fi

echo "--- SIGABRT"
kill -ABRT "$pid" 2>/dev/null
for ((i = 0; i < 30; ++i)); do
   kill -0 "$pid" 2>/dev/null || break
   sleep 1
done
kill -KILL "$pid" 2>/dev/null
wait "$pid" 2>/dev/null
echo "=== watchdog: killed after $limit s"
exit 124
