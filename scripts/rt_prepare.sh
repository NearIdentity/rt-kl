#!/bin/bash
# rt_prepare.sh - put the machine in a quiet state for latency measurements
# (PLAYBOOK.md section 2). Saves what it changes to a state file so that
# rt_restore.sh can undo it exactly.
#
# Usage: sudo scripts/rt_prepare.sh [--cpu N] [--dry-run]
#   --cpu N     the core the test thread is pinned to (default 1); IRQs are
#               steered away from it
#   --dry-run   print what would be done and change nothing
#
# Changes (each skipped, with a note, if the machine doesn't support it):
#   1. CPU frequency governor  -> performance
#   2. Deep C-states           -> disabled via /dev/cpu_dma_latency (a holder
#                                 process keeps the request alive)
#   3. irqbalance              -> stopped
#   4. Swap                    -> swapoff -a
#   5. IRQ affinity            -> moved off the test core
# Read-only checks (reported, never changed): RT throttling and isolcpus.
set -u

STATE=${RT_STATE_FILE:-/run/rt-kl-prepare.state}
CPU=1
DRY=0
while [ $# -gt 0 ]; do
    case $1 in
        --cpu) CPU=${2:-}; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        -h|--help) sed -n '2,19p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
case $CPU in ''|*[!0-9]*) echo "--cpu needs a non-negative integer" >&2; exit 2 ;; esac

[ "$DRY" = 1 ] || [ "$(id -u)" = 0 ] || { echo "must run as root (or use --dry-run)" >&2; exit 1; }
if [ -e "$STATE" ] && [ "$DRY" = 0 ]; then
    echo "$STATE exists: already prepared. Run rt_restore.sh first." >&2
    exit 1
fi

NCPU=$(nproc --all)
[ "$CPU" -lt "$NCPU" ] || { echo "--cpu $CPU out of range (0..$((NCPU-1)))" >&2; exit 2; }

say()  { echo "[prepare] $*"; }
save() { [ "$DRY" = 1 ] || echo "$*" >> "$STATE"; }
do_()  { if [ "$DRY" = 1 ]; then echo "  (dry-run) $*"; else eval "$@"; fi; }

[ "$DRY" = 1 ] || : > "$STATE"

# 1. CPU frequency governor
n=0
for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
    [ -w "$g" ] || continue
    save "GOV|$g|$(cat "$g")"
    do_ "echo performance > '$g'"
    n=$((n+1))
done
[ $n -gt 0 ] && say "governor set to performance on $n CPUs" || say "no writable cpufreq governor (VM or fixed frequency): skipped"

# 2. Deep C-states: a request of 0 us on /dev/cpu_dma_latency lasts only while
#    the file stays open, so a background process holds it.
if [ -w /dev/cpu_dma_latency ]; then
    if [ "$DRY" = 1 ]; then
        echo "  (dry-run) hold /dev/cpu_dma_latency=0"
    else
        ( exec 3> /dev/cpu_dma_latency; printf '\x00\x00\x00\x00' >&3; exec sleep infinity ) &
        pid=$!
        save "DMA|$pid|"
        say "C-states disabled (holder pid $pid)"
    fi
else
    say "/dev/cpu_dma_latency not writable: C-states left as is"
fi

# 3. irqbalance
if command -v systemctl >/dev/null && systemctl is-active --quiet irqbalance 2>/dev/null; then
    save "IRQBALANCE|active|"
    do_ "systemctl stop irqbalance"
    say "irqbalance stopped"
else
    say "irqbalance not running: skipped"
fi

# 4. Swap
swaps=$(swapon --noheadings --raw --show=NAME 2>/dev/null)
if [ -n "$swaps" ]; then
    while read -r s; do save "SWAP|$s|"; done <<< "$swaps"
    do_ "swapoff -a"
    say "swap off"
else
    say "no active swap: skipped"
fi

# 5. IRQ affinity: every CPU except the test core
others=$(seq -s, 0 $((NCPU-1)) | tr ',' '\n' | grep -vx "$CPU" | paste -sd,)
if [ "$NCPU" -gt 1 ]; then
    n=0
    for f in /proc/irq/[0-9]*/smp_affinity_list; do
        [ -w "$f" ] || continue
        old=$(cat "$f")
        if [ "$DRY" = 1 ]; then n=$((n+1)); continue; fi
        # Some IRQs (timers, per-CPU) refuse to move; that is normal.
        if echo "$others" > "$f" 2>/dev/null; then save "IRQ|$f|$old"; n=$((n+1)); fi
    done
    say "moved $n IRQs off CPU $CPU"
else
    say "single CPU: IRQ steering skipped"
fi

# Read-only checks
say "RT throttling: sched_rt_runtime_us=$(cat /proc/sys/kernel/sched_rt_runtime_us) (950000 = default; left unchanged)"
if grep -qE '(^| )isolcpus=' /proc/cmdline; then
    say "isolcpus present on kernel command line: $(grep -oE 'isolcpus=[^ ]+' /proc/cmdline)"
else
    say "isolcpus NOT set (needs a boot parameter; see PLAYBOOK section 2)"
fi

[ "$DRY" = 1 ] && say "dry run: nothing changed" || say "done. Undo with: sudo scripts/rt_restore.sh"
