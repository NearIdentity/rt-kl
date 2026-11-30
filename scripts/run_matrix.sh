#!/bin/bash
# Runs the 4-config matrix. Usage: run_matrix.sh [duration_s=600]
set -u
D=${1:-600}
cd "$(dirname "$0")/.."
mkdir -p results
{ uname -a; grep -m1 'model name' /proc/cpuinfo; nproc; } > results/env.txt
for load in unloaded loaded; do
  for pol in other fifo; do
    name="${pol}_${load}"
    if [ "$load" = loaded ]; then scripts/load.sh $((D+10)) & lp=$!; sleep 2; fi
    ./periodic --policy "$pol" --prio 80 --cpu 1 --duration "$D" --out "results/$name.csv" | tee "results/$name.txt"
    if [ "$load" = loaded ]; then kill $lp 2>/dev/null; pkill stress-ng 2>/dev/null; wait $lp 2>/dev/null; fi
  done
done
