#!/bin/bash
# run_inversion.sh - record the priority-inversion experiment with trace-cmd,
# once with a plain mutex and once with PTHREAD_PRIO_INHERIT.
#
# Usage: sudo scripts/run_inversion.sh [--cpu N] [--rounds N] [--out DIR]
# Backend: trace-cmd if it works; otherwise (restricted sandboxes where
# trace-cmd cannot write /proc/sys/kernel/ftrace_enabled) the same events are
# recorded straight through tracefs, limited to the test CPU. The text output
# is the same format either way; only the tracefs fallback has no .dat file.
# Output (default results/inversion/):
#   plain.dat / pi.dat       raw trace-cmd recordings (open with kernelshark)
#   plain.txt / pi.txt       trace report text
#   plain.csv / pi.csv       per-round H lock wait
#   plain.timeline / pi.timeline   one round, only the relevant events
#   summary.txt              before/after comparison
# Events: sched_switch, sched_wakeup, sched_pi_setprio (the PI boost),
# futex enter/exit, and the program's own trace_marker lines. Clock: mono, so
# timestamps line up with CLOCK_MONOTONIC logs from the other tools.
set -u
CPU=3; ROUNDS=5; OUT=results/inversion
while [ $# -gt 0 ]; do
    case $1 in
        --cpu) CPU=${2:-}; shift 2 ;;
        --rounds) ROUNDS=${2:-}; shift 2 ;;
        --out) OUT=${2:-}; shift 2 ;;
        -h|--help) sed -n '2,14p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
[ "$(id -u)" = 0 ] || { echo "must run as root" >&2; exit 1; }
cd "$(dirname "$0")/.."
make inversion >/dev/null || exit 1
mkdir -p "$OUT"

TR=/sys/kernel/tracing; [ -d $TR/events ] || TR=/sys/kernel/debug/tracing
[ -d $TR/events ] || { mount -t tracefs nodev /sys/kernel/tracing 2>/dev/null && TR=/sys/kernel/tracing; }
[ -d $TR/events ] || { echo "no tracefs available" >&2; exit 1; }
EVENTS="sched:sched_switch sched:sched_wakeup sched:sched_pi_setprio syscalls:sys_enter_futex syscalls:sys_exit_futex"

record_tracecmd() {   # <name> <mode>
    command -v trace-cmd >/dev/null || return 1
    local ev=""; for e in $EVENTS; do ev="$ev -e $e"; done
    trace-cmd record -q -C mono -o "$OUT/$1.dat" $ev \
        ./inversion --mode "$2" --cpu "$CPU" --rounds "$ROUNDS" --trace-marker --out "$OUT/$1.csv" \
        > "$OUT/$1.run" 2>/dev/null || return 1
    trace-cmd report -i "$OUT/$1.dat" > "$OUT/$1.txt" 2>/dev/null
}

record_tracefs() {    # <name> <mode>: same events, straight through tracefs
    local mask old_mask old_clock
    mask=$(printf '%x' $((1 << CPU))); old_mask=$(cat $TR/tracing_cpumask)
    echo 0 > $TR/tracing_on; echo nop > $TR/current_tracer
    echo 0 > $TR/events/enable
    echo mono > $TR/trace_clock; echo "$mask" > $TR/tracing_cpumask
    for e in $EVENTS; do echo 1 > $TR/events/${e/://}/enable; done
    : > $TR/trace
    echo 1 > $TR/tracing_on
    ./inversion --mode "$2" --cpu "$CPU" --rounds "$ROUNDS" --trace-marker --out "$OUT/$1.csv" > "$OUT/$1.run"
    local rc=$?
    echo 0 > $TR/tracing_on
    cat $TR/trace > "$OUT/$1.txt"
    echo 0 > $TR/events/enable; echo local > $TR/trace_clock; echo "$old_mask" > $TR/tracing_cpumask
    return $rc
}

for mode in none pi; do
    name=$([ $mode = none ] && echo plain || echo pi)
    echo "[inversion] recording $name"
    if record_tracecmd $name $mode; then backend=trace-cmd
    else
        echo "[inversion] trace-cmd unavailable or failed; using raw tracefs"
        record_tracefs $name $mode || { echo "recording failed" >&2; exit 1; }
        backend=tracefs
    fi
    python3 -I scripts/inversion_timeline.py "$OUT/$name.txt" > "$OUT/$name.timeline"
done
echo "[inversion] backend: $backend"

{
    echo "Priority inversion: H (prio 80) waiting for a mutex held by L (prio 10); M (prio 50) is CPU-bound."
    echo
    for name in plain pi; do cat "$OUT/$name.run"; done
    echo
    echo "PI boost events (sched_pi_setprio) in the traces:"
    for name in plain pi; do echo "  $name: $(grep -c sched_pi_setprio "$OUT/$name.txt")"; done
} | tee "$OUT/summary.txt"
