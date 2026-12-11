#!/bin/bash
# outlier_probe.sh - run the scan cycle while recording everything needed to
# say WHY the slow cycles were slow (step 6 of the plan).
#
# Usage: sudo scripts/outlier_probe.sh [--cpu 3] [--duration 120] [--period-us 1000]
#                                      [--threshold-us 200] [--out DIR] [--load]
#                                      [--tracers SECONDS]
#
# Records, for the same run:
#   scan.csv          per-cycle log from `scan --log` (CLOCK_MONOTONIC wake times)
#   trace.txt         ftrace events on the scan CPU only: sched_switch, irq/softirq,
#                     irq_vectors (IPIs, local timer), hrtimer expiry, page faults, tick_stop
#   counters.txt      before/after deltas for the scan CPU: /proc/interrupts, /proc/softirqs,
#                     thermal-throttle counters, SMI count (MSR 0x34, if rdmsr+msr module),
#                     temperatures, AC power
#   turbostat.txt     frequency / package temperature / SMI column (if turbostat exists)
#   scan.txt          the scan summary, including minflt/majflt and involuntary switches
#   attribution.md    scripts/outlier_report.py output
# With --tracers S (needs the osnoise and hwlat tracers, i.e. CONFIG_OSNOISE_TRACER/
# CONFIG_HWLAT_TRACER; absent in many VMs) it first runs each for S seconds:
#   hwlat.txt         hardware/firmware latency (SMIs) - it detects them, nothing else does
#   osnoise.txt       noise on the scan CPU split into IRQ / softirq / thread / NMI
#
# Run it on the isolated core, loaded, with the configuration you are judging.
set -u
CPU=3; DUR=120; PERIOD=1000; THR=200; OUT=results/outliers; LOAD=0; TRACERS=0
while [ $# -gt 0 ]; do
    case $1 in
        --cpu) CPU=${2:-}; shift 2 ;;
        --duration) DUR=${2:-}; shift 2 ;;
        --period-us) PERIOD=${2:-}; shift 2 ;;
        --threshold-us) THR=${2:-}; shift 2 ;;
        --out) OUT=${2:-}; shift 2 ;;
        --load) LOAD=1; shift ;;
        --tracers) TRACERS=${2:-}; shift 2 ;;
        -h|--help) sed -n '2,29p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
[ "$(id -u)" = 0 ] || { echo "must run as root" >&2; exit 1; }
cd "$(dirname "$0")/.."
make scan >/dev/null || exit 1
mkdir -p "$OUT"
NCPU=$(nproc --all)
[ "$CPU" -lt "$NCPU" ] || { echo "--cpu out of range" >&2; exit 2; }
HK=$(seq 0 $((NCPU-1)) | grep -vx "$CPU" | paste -sd,)    # housekeeping CPUs

TR=/sys/kernel/tracing; [ -d $TR/events ] || TR=/sys/kernel/debug/tracing
[ -d $TR/events ] || { mount -t tracefs nodev /sys/kernel/tracing 2>/dev/null && TR=/sys/kernel/tracing; }
[ -d $TR/events ] || { echo "no tracefs" >&2; exit 1; }

# ---- counters snapshots -------------------------------------------------------
col() { # <file> : print the column of CPU $CPU for each row, as "label value"
    awk -v c=$((CPU+2)) 'NR>1 && $c ~ /^[0-9]+$/ { lbl=$1; for(i=NF;i>0;i--) if ($i !~ /^[0-9]+$/) {lbl=$1" "$i; break}; print lbl, $c }' "$1"; }
snap() { # <prefix>
    col /proc/interrupts > "$1.irq"
    awk -v c=$((CPU+2)) 'NR>1{print $1, $c}' /proc/softirqs > "$1.softirq"
    cat /sys/devices/system/cpu/cpu$CPU/thermal_throttle/*_throttle_count 2>/dev/null | paste -sd' ' > "$1.throttle"
    ( command -v rdmsr >/dev/null && rdmsr -p $CPU 0x34 2>/dev/null ) > "$1.smi" || true
}
T=$(mktemp -d); trap 'rm -rf "$T"; [ -n "${LOADPID:-}" ] && kill $LOADPID 2>/dev/null; [ -n "${TSPID:-}" ] && kill $TSPID 2>/dev/null' EXIT

# ---- optional hwlat / osnoise tracers ---------------------------------------------
if [ "$TRACERS" -gt 0 ]; then
    for tr in hwlat osnoise; do
        if grep -qw $tr $TR/available_tracers; then
            echo "[probe] $tr tracer for ${TRACERS}s"
            echo 0 > $TR/tracing_on; echo $tr > $TR/current_tracer
            [ $tr = osnoise ] && printf '%x' $((1<<CPU)) > $TR/osnoise/cpus 2>/dev/null
            : > $TR/trace; echo 1 > $TR/tracing_on; sleep "$TRACERS"; echo 0 > $TR/tracing_on
            cat $TR/trace > "$OUT/$tr.txt"; echo nop > $TR/current_tracer
        else
            echo "[probe] $tr tracer not available in this kernel (skipped)"
            echo "not available" > "$OUT/$tr.txt"
        fi
    done
fi

# ---- the measured run ---------------------------------------------------------------
if command -v turbostat >/dev/null; then
    taskset -c "$HK" turbostat --quiet --cpu "$CPU" --interval 5 --show Core,CPU,Busy%,Bzy_MHz,PkgTmp,CoreTmp,SMI,IRQ > "$OUT/turbostat.txt" 2>&1 & TSPID=$!
fi
if [ $LOAD = 1 ]; then scripts/load.sh $((DUR + 20)) & LOADPID=$!; sleep 3; fi

snap "$T/before"
echo 0 > $TR/tracing_on; echo nop > $TR/current_tracer; echo 0 > $TR/events/enable
echo mono > $TR/trace_clock; printf '%x' $((1<<CPU)) > $TR/tracing_cpumask
echo 16384 > $TR/buffer_size_kb 2>/dev/null
for e in sched:sched_switch irq:irq_handler_entry irq:softirq_entry timer:hrtimer_expire_entry timer:tick_stop \
         exceptions:page_fault_user exceptions:page_fault_kernel \
         irq_vectors:local_timer_entry irq_vectors:reschedule_entry irq_vectors:call_function_entry \
         irq_vectors:call_function_single_entry irq_vectors:irq_work_entry irq_vectors:thermal_apic_entry \
         irq_vectors:error_apic_entry irq_vectors:spurious_apic_entry; do
    [ -d $TR/events/${e/://} ] && echo 1 > $TR/events/${e/://}/enable
done
: > $TR/trace
taskset -c "$HK" cat $TR/trace_pipe > "$OUT/trace.txt" & CATPID=$!      # stream: nothing is overwritten
echo 1 > $TR/tracing_on
echo "[probe] scan: cpu=$CPU period=${PERIOD}us duration=${DUR}s load=$LOAD"
./scan --policy fifo --prio 80 --cpu "$CPU" --period-us "$PERIOD" --duration "$DUR" --log "$OUT/scan.csv" | tee "$OUT/scan.txt"
echo 0 > $TR/tracing_on; sleep 0.5; kill $CATPID 2>/dev/null; wait $CATPID 2>/dev/null
echo 0 > $TR/events/enable; echo local > $TR/trace_clock
printf '%x' $(( (1 << NCPU) - 1 )) > $TR/tracing_cpumask
snap "$T/after"

# ---- deltas ----------------------------------------------------------------------------
{
    echo "Counter deltas on CPU $CPU during the run (${DUR}s)"; echo
    for k in irq softirq; do
        echo "== $k"
        join -j1 <(awk '{k=$1; for(i=2;i<NF;i++)k=k"_"$i; print k, $NF}' "$T/before.$k" | sort) \
                 <(awk '{k=$1; for(i=2;i<NF;i++)k=k"_"$i; print k, $NF}' "$T/after.$k" | sort) \
            | awk '$3-$2>0{printf "%-30s %d\n", $1, $3-$2}' | sort -k2 -nr | head -15
        echo
    done
    echo "== thermal throttle counters (before | after): $(cat "$T/before.throttle") | $(cat "$T/after.throttle")"
    [ -s "$T/before.smi" ] && echo "== SMI count (MSR 0x34, hex): before $(cat "$T/before.smi") after $(cat "$T/after.smi")" \
                           || echo "== SMI count: unavailable (needs msr-tools, 'modprobe msr', root); hwlat tracer or turbostat SMI column are alternatives"
    for z in /sys/class/thermal/thermal_zone*; do [ -r $z/type ] && echo "temp $(cat $z/type): $(( $(cat $z/temp) / 1000 )) C"; done
} > "$OUT/counters.txt"

python3 -I scripts/outlier_report.py "$OUT/scan.csv" "$OUT/trace.txt" --threshold-us "$THR" > "$OUT/attribution.md"
echo "[probe] done: $OUT/attribution.md"; head -25 "$OUT/attribution.md"
