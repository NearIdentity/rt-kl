#!/bin/bash
# rt_apply.sh - runtime half of the isolation setup. Idempotent; run as root
# at every boot (rt_isolate_install.sh installs it as a systemd service), or by
# hand. Everything it sets is volatile, so a reboot reverts it.
#
# Usage: rt_apply.sh [--cpus LIST] [--conf FILE] [--dry-run]
#   --cpus LIST   CPUs to keep quiet, e.g. 3 or 2,3 or 2-3
#                 (default: ISOL_CPUS from the conf file, else 3)
#   --conf FILE   default /etc/rt-kl/rt-kl.conf
#
# Actions:
#   1. CPU governor -> performance on every CPU; on intel_pstate also the
#      energy/performance preference -> performance
#   2. IRQ affinity -> every movable IRQ restricted to the non-isolated CPUs
# Reports (read only): SMT sibling of the isolated CPU, P/E core type,
# isolcpus/nohz_full on the command line, turbo, AC power, RT throttling.
set -u
CONF=/etc/rt-kl/rt-kl.conf
CPUS=""
DRY=0
while [ $# -gt 0 ]; do
    case $1 in
        --cpus) CPUS=${2:-}; shift 2 ;;
        --conf) CONF=${2:-}; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        -h|--help) sed -n '2,17p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
# shellcheck disable=SC1090
[ -r "$CONF" ] && . "$CONF"
CPUS=${CPUS:-${ISOL_CPUS:-3}}
[ "$DRY" = 1 ] || [ "$(id -u)" = 0 ] || { echo "must run as root (or --dry-run)" >&2; exit 1; }

say() { echo "[rt-apply] $*"; }
put() { # put <value> <file>
    if [ "$DRY" = 1 ]; then echo "  (dry-run) echo $1 > $2"; else echo "$1" > "$2" 2>/dev/null; fi
}

# expand "2,3" / "2-3" / "0-2,5" into one CPU per line
expand() { tr ',' '\n' <<<"$1" | awk -F- 'NF==2{for(i=$1;i<=$2;i++)print i; next} NF==1&&$1!=""{print $1}'; }
# compress a sorted one-per-line list to ranges: 0-2,5
compress() { awk 'NR==1{s=p=$1;next} $1==p+1{p=$1;next} {printf "%s%s",(o++?",":""),(s==p?s:s"-"p); s=p=$1} END{if(NR)printf "%s%s\n",(o?",":""),(s==p?s:s"-"p)}'; }

NCPU=$(nproc --all)
ISOL=$(expand "$CPUS" | sort -n | uniq)
for c in $ISOL; do
    [ "$c" -lt "$NCPU" ] || { echo "CPU $c does not exist (0..$((NCPU-1)))" >&2; exit 2; }
done
OTHERS=$(seq 0 $((NCPU-1)) | grep -vxFf <(echo "$ISOL") | compress)
[ -n "$OTHERS" ] || { echo "no CPUs left outside the isolated set" >&2; exit 2; }
say "isolated CPUs: $(echo "$ISOL" | compress); housekeeping CPUs: $OTHERS"

# 1. governor
n=0
for d in /sys/devices/system/cpu/cpu[0-9]*/cpufreq; do
    [ -w "$d/scaling_governor" ] || continue
    put performance "$d/scaling_governor"
    [ -w "$d/energy_performance_preference" ] && put performance "$d/energy_performance_preference"
    n=$((n+1))
done
if [ $n -gt 0 ]; then
    drv=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_driver 2>/dev/null)
    say "governor=performance on $n CPUs (driver: ${drv:-?})"
else
    say "no writable cpufreq (VM?): governor step skipped"
fi

# 2. IRQs
n=0; skipped=0
for f in /proc/irq/[0-9]*/smp_affinity_list; do
    [ -w "$f" ] || continue
    if [ "$DRY" = 1 ]; then n=$((n+1)); continue; fi
    if echo "$OTHERS" > "$f" 2>/dev/null; then n=$((n+1)); else skipped=$((skipped+1)); fi
done
say "IRQ affinity set to $OTHERS on $n IRQs ($skipped refused: per-CPU/managed, normal)"

# --- reports --------------------------------------------------------------
for c in $ISOL; do
    sib=$(cat /sys/devices/system/cpu/cpu$c/topology/thread_siblings_list 2>/dev/null)
    typ=core
    [ -r /sys/devices/cpu_atom/cpus ] && expand "$(cat /sys/devices/cpu_atom/cpus)" | grep -qx "$c" && typ="E-core (atom)"
    [ -r /sys/devices/cpu_core/cpus ] && expand "$(cat /sys/devices/cpu_core/cpus)" | grep -qx "$c" && typ="P-core"
    say "cpu$c: $typ, SMT siblings: ${sib:-?}"
    for s in $(expand "${sib:-$c}"); do
        grep -qx "$s" <<<"$ISOL" || say "WARNING: cpu$s shares the physical core with cpu$c and is NOT isolated; it will run other work and add jitter. Isolate it too (--also-sibling) or keep it idle."
    done
done
cmd=$(cat /proc/cmdline)
for k in isolcpus nohz_full rcu_nocbs irqaffinity; do
    v=$(grep -oE "(^| )$k=[^ ]+" <<<"$cmd" | tr -d ' ')
    say "cmdline ${k}: ${v:-NOT SET}"
done
[ -r /sys/devices/system/cpu/intel_pstate/no_turbo ] && say "turbo disabled (no_turbo)=$(cat /sys/devices/system/cpu/intel_pstate/no_turbo)  (0 = turbo on; left unchanged)"
for p in /sys/class/power_supply/A*/online /sys/class/power_supply/AC*/online; do
    [ -r "$p" ] && { say "AC power online=$(cat "$p") (must be 1 for measurements)"; break; }
done
say "RT throttling sched_rt_runtime_us=$(cat /proc/sys/kernel/sched_rt_runtime_us) (unchanged)"
