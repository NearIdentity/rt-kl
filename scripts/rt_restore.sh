#!/bin/bash
# rt_restore.sh - undo rt_prepare.sh using the state file it wrote.
#
# Usage: sudo scripts/rt_restore.sh [--dry-run]
#   --dry-run   print what would be done and change nothing
#
# Restores: CPU governors, C-state setting (kills the holder process),
# irqbalance, swap, IRQ affinities. Safe to run when nothing was prepared
# (it says so and exits 0). Items that fail to restore are reported and the
# script exits 1, leaving the state file in place so it can be re-run.
set -u

STATE=${RT_STATE_FILE:-/run/rt-kl-prepare.state}
DRY=0
case ${1:-} in
    --dry-run) DRY=1 ;;
    -h|--help) sed -n '2,10p' "$0"; exit 0 ;;
    '') ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
esac

[ "$DRY" = 1 ] || [ "$(id -u)" = 0 ] || { echo "must run as root (or use --dry-run)" >&2; exit 1; }
[ -e "$STATE" ] || { echo "[restore] no state file ($STATE): nothing to restore"; exit 0; }

say() { echo "[restore] $*"; }
fail=0
try() {   # try <description> <command...>
    local d=$1; shift
    if [ "$DRY" = 1 ]; then echo "  (dry-run) $d"; return; fi
    "$@" 2>/dev/null || { say "FAILED: $d"; fail=1; }
}

while IFS='|' read -r kind key val; do
    case $kind in
        GOV)        try "governor $val -> $key"  bash -c "echo '$val' > '$key'" ;;
        DMA)        try "release C-state holder pid $key" kill "$key" ;;
        IRQBALANCE) try "start irqbalance" systemctl start irqbalance ;;
        SWAP)       try "swapon $key" swapon "$key" ;;
        IRQ)        try "IRQ affinity $key -> $val" bash -c "echo '$val' > '$key'" ;;
    esac
done < "$STATE"

if [ "$DRY" = 1 ]; then
    say "dry run: nothing changed"
elif [ $fail = 0 ]; then
    rm -f "$STATE"
    say "done; state file removed"
else
    say "some items failed; state file kept for a retry"
    exit 1
fi
