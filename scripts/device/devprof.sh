#!/bin/sh
# Runs ON THE DEVICE. Quick start, then perf stat (20 s) and perf record (40 s) of the game on the porch.
# usage: devprof.sh <tag> [binary] [ENV=value ...]; results in /tmp/perf_<tag>.data and /tmp/fnv_<tag>.log
# Takes the same lock as devbench.sh (never two games at once) and gives the screen back only after the last run.
TAG=$1; B=${2:-./fnv_linux}; shift; shift
[ -z "$DEVBENCH_LOCKED" ] && exec env DEVBENCH_LOCKED=1 flock /tmp/devbench.lock sh "$0" "$TAG" "$B" "$@"
cd /storage/roms/ports/fnv
systemctl stop essway.service
sleep 2
rm -rf /tmp/fnv_$TAG.log
env FNV_START=quick "$@" timeout 400 $B --exe /storage/roms/ports/fnv/FalloutNV.exe --docs /storage/roms/ports/fnv/docs --log /tmp/fnv_$TAG.log >/dev/null 2>&1 &
PID=$!
while ! grep -q "on the porch" /tmp/fnv_$TAG.log 2>/dev/null; do
  sleep 2
  kill -0 $PID 2>/dev/null || { echo "game exited early"; tail -5 /tmp/fnv_$TAG.log; break; }
done
sleep 20
G=$(pidof $(basename $B))
if [ -n "$G" ]; then
  perf stat -e cycles,instructions,L1-icache-load-misses,L1-dcache-load-misses,iTLB-load-misses,dTLB-load-misses,branch-misses -p $G -- sleep 20 2>&1 | grep -vE "^$|Performance"
  perf record -F 997 -p $G -o /tmp/perf_$TAG.data -- sleep 40 2>&1 | tail -1
fi
kill $PID 2>/dev/null; sleep 1
[ "$(pgrep -f 'flock /tmp/devbench.lock' | wc -l)" -le 1 ] && systemctl start essway.service
exit 0
