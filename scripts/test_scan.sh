#!/bin/bash
# test_scan.sh - functional checks for scan.c. Usage: scripts/test_scan.sh [cpu]
# Builds into a temp dir, so it never touches ./scan. Needs root for SCHED_FIFO;
# strace is optional (that check is skipped without it).
set -u
cd "$(dirname "$0")/.."
CPU=${1:-$(( $(nproc) - 1 ))}
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
CC="gcc -O2 -Wall -Wextra -pthread -Wl,-z,now"
fail=0
check() { if eval "$2"; then echo "PASS  $1"; else echo "FAIL  $1"; fail=1; fi; }
field() { grep -o "$2=[^ ]*" <<<"$1" | head -1 | cut -d= -f2; }

$CC -o $T/scan src/scan.c src/rt_common.c -lm || exit 1
$CC -DRING_CAP=1024 -o $T/scan_small src/scan.c src/rt_common.c -lm || exit 1

out=$($T/scan --duration 10 --cpu "$CPU" --log $T/l.csv --ctl-ms 1000)
check "sine/alarm logic: at least 2 alarm rises in 10 s at 0.2 Hz" \
      '[ "$(field "$out" alarm_rises)" -ge 2 ]'
check "log complete: written == cycles, nothing dropped" \
      '[ "$(field "$out" written)" = "$(field "$out" cycles)" ] && [ "$(field "$out" dropped)" = 0 ]'
check "log has no cycle gaps" \
      '[ "$(awk -F, "NR>2 && \$1!=p+1{g++} {p=\$1} END{print g+0}" $T/l.csv)" = 0 ]'
check "control thread updated the PI-protected parameters" \
      '[ "$(field "$(grep control: <<<"$out")" updates)" -gt 0 ]'

out=$($T/scan --duration 5 --cpu "$CPU" --stall-us 800 --stall-every 100)
check "watchdog: 50 injected stalls -> exec_overruns=50, TRIPPED" \
      '[ "$(field "$out" exec_overruns)" = 50 ] && [ "$(field "$out" watchdog)" = TRIPPED ]'

out=$($T/scan --duration 3 --cpu "$CPU")
check "clean run: watchdog ok, 0 exec overruns" \
      '[ "$(field "$out" watchdog)" = ok ] && [ "$(field "$out" exec_overruns)" = 0 ]'
check "no page faults inside the timed loop (minflt=0 majflt=0)" \
      '[ "$(field "$out" minflt)" = 0 ] && [ "$(field "$out" majflt)" = 0 ]'

out=$($T/scan_small --duration 6 --cpu "$CPU" --log $T/l2.csv --logger-pause-s 4)
check "stuck logger: ring full -> drops counted, scan finished all cycles" \
      '[ "$(field "$out" dropped)" -gt 0 ] && [ "$(field "$out" cycles)" = 6000 ]'
check "written + dropped == cycles" \
      '[ $(( $(field "$out" written) + $(field "$out" dropped) )) = 6000 ]'

if command -v strace >/dev/null; then
    strace -f -o $T/st -- $T/scan --duration 2 --cpu "$CPU" --log $T/l3.csv --ctl-ms 100 >/dev/null 2>&1
    tid=$(grep -m1 'clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME' $T/st | awk '{print $1}')
    # In the loop, the scan thread may only call clock_nanosleep (its resumed
    # halves show as "<..."). Setup and thread exit calls come outside the loop.
    bad=$(awk -v t="$tid" '$1==t{ if(!s && $2 ~ /^clock_nanosleep/) s=1; if(s){split($2,a,"("); print a[1]} }' $T/st \
          | grep -vE '^(clock_nanosleep|<\.\.\.|getrusage|rt_sigprocmask|madvise|exit|\+\+\+)$' | sort -u)
    check "scan loop makes only clock_nanosleep syscalls (no futex/write/mmap)" '[ -z "$bad" ]'
    [ -n "$bad" ] && echo "      unexpected: $bad"
else
    echo "SKIP  syscall check (strace not installed)"
fi
exit $fail
