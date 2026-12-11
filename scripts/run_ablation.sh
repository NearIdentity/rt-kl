#!/bin/bash
# run_ablation.sh - one row of the tuning ladder: a loaded latency run on
# SCHED_FIFO 80 with the first N tuning steps applied (cumulative).
#
# Usage: sudo scripts/run_ablation.sh --step N [--cpu 3] [--duration 600]
#                                     [--period-us 1000] [--out results/ablation]
#                                     [--no-load] [--force-cmdline]
#
#   step 0  baseline: FIFO 80, not pinned
#   step 1  + pinned to --cpu (sched_setaffinity)
#   step 2  + IRQs steered off --cpu
#   step 3  + governor/EPP = performance
#   step 4  + deep C-states held off (/dev/cpu_dma_latency = 0)
#   step 5  + isolcpus on the kernel command line       (REBOOT needed)
#   step 6  + nohz_full + rcu_nocbs on the command line (REBOOT needed)
#   step 7  + the SMT sibling of --cpu also isolated    (REBOOT needed)
#
# Runtime steps (0-4) are applied at the start and fully reverted when the
# script exits, so every invocation is independent. Steps 5-7 depend on the
# boot command line: the script checks /proc/cmdline matches the step and
# refuses to run otherwise (a row must never be mislabelled), unless
# --force-cmdline. Install the boot parameters with rt_isolate_install.sh.
#
# Load: stress-ng workers on ALL CPUs, unpinned (as in the first iteration), so
# isolcpus has something to keep away from the test core.
# Output: <out>/stepN.csv (lateness), stepN.txt (summary), stepN.meta
# (kernel, cmdline, governor, temperatures, thermal-throttle counters).
set -u
STEP=""; CPU=3; DUR=600; PERIOD=1000; OUT=results/ablation; LOAD=1; FORCE=0
while [ $# -gt 0 ]; do
    case $1 in
        --step) STEP=${2:-}; shift 2 ;;
        --cpu) CPU=${2:-}; shift 2 ;;
        --duration) DUR=${2:-}; shift 2 ;;
        --period-us) PERIOD=${2:-}; shift 2 ;;
        --out) OUT=${2:-}; shift 2 ;;
        --no-load) LOAD=0; shift ;;
        --force-cmdline) FORCE=1; shift ;;
        -h|--help) sed -n '2,29p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
case $STEP in [0-7]) ;; *) echo "--step must be 0..7" >&2; exit 2 ;; esac
[ "$(id -u)" = 0 ] || { echo "must run as root" >&2; exit 1; }
cd "$(dirname "$0")/.."
[ -x ./periodic ] || make periodic >/dev/null || exit 1

NCPU=$(nproc --all)
[ "$CPU" -lt "$NCPU" ] || { echo "--cpu out of range" >&2; exit 2; }
expand() { tr ',' '\n' <<<"$1" | awk -F- 'NF==2{for(i=$1;i<=$2;i++)print i; next} NF==1&&$1!=""{print $1}'; }
cmdval() { grep -oE "(^| )$1=[^ ]+" /proc/cmdline | head -1 | sed 's/.*=//'; }
in_list() { expand "$2" | grep -qx "$1"; }
isol_list() { cmdval isolcpus | sed -E 's/^([a-z_]+,)*//'; }   # drop flags like domain,managed_irq

# --- preflight: command line must match the step ---------------------------
SIBS=$(cat /sys/devices/system/cpu/cpu$CPU/topology/thread_siblings_list 2>/dev/null || echo "$CPU")
isolated=0; in_list "$CPU" "$(isol_list)" && isolated=1
nohz=0; in_list "$CPU" "$(cmdval nohz_full)" && nohz=1
sib_ok=1; for s in $(expand "$SIBS"); do in_list "$s" "$(isol_list)" || sib_ok=0; done
need() { echo "step $STEP needs: $1 (see scripts/rt_isolate_install.sh); --force-cmdline to override" >&2; [ $FORCE = 1 ] || exit 1; }
if [ "$STEP" -lt 5 ] && [ $isolated = 1 ]; then need "CPU $CPU NOT in isolcpus (boot without it)"; fi
if [ "$STEP" -ge 5 ] && [ $isolated = 0 ]; then need "isolcpus containing $CPU"; fi
if [ "$STEP" -eq 5 ] && [ $nohz = 1 ]; then need "no nohz_full on $CPU for step 5"; fi
if [ "$STEP" -ge 6 ] && [ $nohz = 0 ]; then need "nohz_full and rcu_nocbs containing $CPU"; fi
if [ "$STEP" -eq 7 ] && [ $sib_ok = 0 ]; then need "SMT sibling(s) $SIBS also in isolcpus"; fi

# --- save originals, always restore on exit --------------------------------
declare -A ORIG_GOV ORIG_EPP ORIG_IRQ
for d in /sys/devices/system/cpu/cpu[0-9]*/cpufreq; do
    [ -r "$d/scaling_governor" ] && ORIG_GOV[$d]=$(cat "$d/scaling_governor")
    [ -r "$d/energy_performance_preference" ] && ORIG_EPP[$d]=$(cat "$d/energy_performance_preference")
done
for f in /proc/irq/[0-9]*/smp_affinity_list; do ORIG_IRQ[$f]=$(cat "$f" 2>/dev/null); done
HOLDER=""; LOADPID=""
restore() {
    [ -n "$LOADPID" ] && kill "$LOADPID" 2>/dev/null
    [ -n "$HOLDER" ] && kill "$HOLDER" 2>/dev/null
    for d in "${!ORIG_GOV[@]}"; do echo "${ORIG_GOV[$d]}" > "$d/scaling_governor" 2>/dev/null; done
    for d in "${!ORIG_EPP[@]}"; do echo "${ORIG_EPP[$d]}" > "$d/energy_performance_preference" 2>/dev/null; done
    for f in "${!ORIG_IRQ[@]}"; do [ -n "${ORIG_IRQ[$f]}" ] && echo "${ORIG_IRQ[$f]}" > "$f" 2>/dev/null; done
}
trap restore EXIT

# --- apply the cumulative runtime steps -------------------------------------
PIN=-1
[ "$STEP" -ge 1 ] && PIN=$CPU
if [ "$STEP" -ge 2 ]; then
    OTHERS=$(seq 0 $((NCPU-1)) | grep -vx "$CPU" | paste -sd,)
    for f in "${!ORIG_IRQ[@]}"; do echo "$OTHERS" > "$f" 2>/dev/null; done
fi
if [ "$STEP" -ge 3 ]; then
    for d in "${!ORIG_GOV[@]}"; do echo performance > "$d/scaling_governor" 2>/dev/null; done
    for d in "${!ORIG_EPP[@]}"; do echo performance > "$d/energy_performance_preference" 2>/dev/null; done
fi
if [ "$STEP" -ge 4 ] && [ -w /dev/cpu_dma_latency ]; then
    ( exec 3> /dev/cpu_dma_latency; printf '\x00\x00\x00\x00' >&3; exec sleep infinity ) &
    HOLDER=$!
fi

# --- thermal / throttle bookkeeping ------------------------------------------
temps() { for z in /sys/class/thermal/thermal_zone*; do
    [ -r $z/type ] && [ -r $z/temp ] && echo "$(cat $z/type)=$(( $(cat $z/temp) / 1000 ))C"; done | paste -sd' '; }
throttle() { cat /sys/devices/system/cpu/cpu*/thermal_throttle/*_throttle_count 2>/dev/null | paste -sd+ | bc 2>/dev/null || echo n/a; }
ac() { for p in /sys/class/power_supply/A*/online /sys/class/power_supply/AC*/online; do [ -r $p ] && { cat $p; return; }; done; echo n/a; }

mkdir -p "$OUT"
NAME=$OUT/step$STEP
T0=$(temps); TH0=$(throttle)
if [ $LOAD = 1 ]; then
    scripts/load.sh $((DUR + 15)) & LOADPID=$!
    sleep 3
fi
echo "[ablation] step $STEP: cpu=$PIN period=${PERIOD}us duration=${DUR}s load=$LOAD"
./periodic --policy fifo --prio 80 --cpu "$PIN" --period-us "$PERIOD" --duration "$DUR" --out "$NAME.csv" | tee "$NAME.txt"
RC=${PIPESTATUS[0]}
T1=$(temps); TH1=$(throttle)
{
    echo "date=$(date -Is)"; echo "step=$STEP cpu=$CPU pinned=$PIN period_us=$PERIOD duration_s=$DUR load=$LOAD"
    echo "kernel=$(uname -r)"; echo "cmdline=$(cat /proc/cmdline)"
    echo "governor=$(cat /sys/devices/system/cpu/cpu$CPU/cpufreq/scaling_governor 2>/dev/null || echo n/a)"
    echo "ac_online=$(ac)"; echo "temps_start=$T0"; echo "temps_end=$T1"
    echo "throttle_count_start=$TH0 end=$TH1"
} > "$NAME.meta"
[ "$TH0" != "$TH1" ] && echo "[ablation] WARNING: thermal throttle counters changed ($TH0 -> $TH1): row is suspect" | tee -a "$NAME.meta"
[ "$(ac)" = 0 ] && echo "[ablation] WARNING: running on battery: row is suspect" | tee -a "$NAME.meta"
exit $RC
