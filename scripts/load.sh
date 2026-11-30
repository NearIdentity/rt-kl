#!/bin/sh
# Background load: CPU + VM + IO + syscall stressors on every core. Usage: load.sh <seconds>
exec stress-ng --cpu 0 --vm 2 --vm-bytes 128M --io 2 --switch 2 --timeout "${1:-600}s" --quiet
