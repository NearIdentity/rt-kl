#!/bin/bash
# rt_isolate_install.sh - install a reboot-persistent core-isolation setup.
#
# Usage: sudo scripts/rt_isolate_install.sh [--cpu N] [--also-sibling]
#                  [--nohz-full] [--dry-run] [--destdir DIR]
#        sudo scripts/rt_isolate_install.sh --uninstall [--destdir DIR]
#
#   --cpu N          core to isolate (default 3)
#   --also-sibling   also isolate N's SMT sibling (recommended on Hyper-Threaded CPUs)
#   --nohz-full      add nohz_full= and rcu_nocbs= (separate tuning step)
#   --dry-run        show what would be written, change nothing
#   --destdir DIR    write under DIR instead of / and skip update-grub and
#                    systemctl (for testing)
#   --uninstall      remove everything this script installed
#
# Installs (GRUB systems, e.g. Ubuntu):
#   /etc/default/grub.d/99-rt-kl.cfg   boot parameters: isolcpus=domain,managed_irq,L
#                                      irqaffinity=<other CPUs> [nohz_full= rcu_nocbs=]
#   /etc/rt-kl/rt-kl.conf              ISOL_CPUS=L
#   /usr/local/sbin/rt-kl-apply        copy of scripts/rt_apply.sh
#   /etc/systemd/system/rt-kl-tune.service   runs rt-kl-apply at every boot
# Then runs update-grub. It NEVER reboots: reboot yourself to activate.
set -u
CPU=3; SIB=0; NOHZ=0; DRY=0; UNINST=0; DEST=""
while [ $# -gt 0 ]; do
    case $1 in
        --cpu) CPU=${2:-}; shift 2 ;;
        --also-sibling) SIB=1; shift ;;
        --nohz-full) NOHZ=1; shift ;;
        --dry-run) DRY=1; shift ;;
        --uninstall) UNINST=1; shift ;;
        --destdir) DEST=${2:-}; shift 2 ;;
        -h|--help) sed -n '2,22p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
case $CPU in ''|*[!0-9]*) echo "--cpu needs a non-negative integer" >&2; exit 2 ;; esac
[ "$DRY" = 1 ] || [ -n "$DEST" ] || [ "$(id -u)" = 0 ] || { echo "must run as root (or --dry-run / --destdir)" >&2; exit 1; }

HERE=$(cd "$(dirname "$0")" && pwd)
GRUBCFG=$DEST/etc/default/grub.d/99-rt-kl.cfg
CONFDIR=$DEST/etc/rt-kl
CONF=$CONFDIR/rt-kl.conf
BIN=$DEST/usr/local/sbin/rt-kl-apply
UNIT=$DEST/etc/systemd/system/rt-kl-tune.service
say() { echo "[isolate] $*"; }
run() { if [ "$DRY" = 1 ]; then echo "  (dry-run) $*"; else "$@"; fi; }

if [ $UNINST = 1 ]; then
    if [ -z "$DEST" ] && command -v systemctl >/dev/null; then
        run systemctl disable --now rt-kl-tune.service 2>/dev/null
    fi
    run rm -f "$GRUBCFG" "$CONF" "$BIN" "$UNIT"
    run rmdir "$CONFDIR" 2>/dev/null
    [ -z "$DEST" ] && command -v update-grub >/dev/null && run update-grub
    [ -z "$DEST" ] && command -v systemctl >/dev/null && run systemctl daemon-reload
    say "uninstalled. Reboot to drop the boot parameters."
    exit 0
fi

expand() { tr ',' '\n' <<<"$1" | awk -F- 'NF==2{for(i=$1;i<=$2;i++)print i; next} NF==1&&$1!=""{print $1}'; }
compress() { awk 'NR==1{s=p=$1;next} $1==p+1{p=$1;next} {printf "%s%s",(o++?",":""),(s==p?s:s"-"p); s=p=$1} END{if(NR)printf "%s%s\n",(o?",":""),(s==p?s:s"-"p)}'; }

NCPU=$(nproc --all)
[ "$CPU" -lt "$NCPU" ] || { echo "cpu $CPU does not exist (0..$((NCPU-1)))" >&2; exit 2; }
SIBS=$(cat /sys/devices/system/cpu/cpu$CPU/topology/thread_siblings_list 2>/dev/null || echo "$CPU")
ISOL_SET=$CPU
if [ $SIB = 1 ]; then ISOL_SET=$(expand "$SIBS" | sort -n | uniq | paste -sd,); fi
ISOL=$(expand "$ISOL_SET" | sort -n | uniq | compress)
OTHERS=$(seq 0 $((NCPU-1)) | grep -vxFf <(expand "$ISOL") | compress)
[ -n "$OTHERS" ] || { echo "nothing left for housekeeping" >&2; exit 2; }

if [ $SIB = 0 ] && [ "$(expand "$SIBS" | wc -l)" -gt 1 ]; then
    say "NOTE: cpu$CPU has SMT sibling(s) $SIBS that will keep running other work on the same physical core."
    say "      Consider --also-sibling (isolates $SIBS together)."
fi

PARAMS="isolcpus=domain,managed_irq,$ISOL irqaffinity=$OTHERS"
[ $NOHZ = 1 ] && PARAMS="$PARAMS nohz_full=$ISOL rcu_nocbs=$ISOL"
say "boot parameters: $PARAMS"

if [ "$DRY" = 1 ]; then
    echo "  (dry-run) would write $GRUBCFG, $CONF, $BIN, $UNIT and run update-grub + systemctl enable"
    exit 0
fi

mkdir -p "$(dirname "$GRUBCFG")" "$CONFDIR" "$(dirname "$BIN")" "$(dirname "$UNIT")"
for f in "$GRUBCFG" "$CONF" "$BIN" "$UNIT"; do
    [ -e "$f" ] && cp -a "$f" "$f.bak.$(date +%s)"
done
cat > "$GRUBCFG" <<CFG
# Installed by rt-kl rt_isolate_install.sh. Remove with --uninstall.
GRUB_CMDLINE_LINUX_DEFAULT="\$GRUB_CMDLINE_LINUX_DEFAULT $PARAMS"
CFG
echo "ISOL_CPUS=$ISOL" > "$CONF"
install -m 0755 "$HERE/rt_apply.sh" "$BIN"
cat > "$UNIT" <<UNITF
[Unit]
Description=rt-kl: governor and IRQ steering for the isolated core
After=sysinit.target
[Service]
Type=oneshot
ExecStart=/usr/local/sbin/rt-kl-apply
RemainAfterExit=yes
[Install]
WantedBy=multi-user.target
UNITF

if [ -z "$DEST" ]; then
    command -v update-grub >/dev/null && update-grub || say "WARNING: update-grub not found; regenerate your bootloader config manually"
    command -v systemctl >/dev/null && { systemctl daemon-reload; systemctl enable rt-kl-tune.service; }
fi
say "installed. Reboot to activate, then verify with:"
say "  cat /proc/cmdline; sudo rt-kl-apply --dry-run; systemctl status rt-kl-tune"
