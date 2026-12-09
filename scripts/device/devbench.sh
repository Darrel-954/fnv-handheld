#!/bin/sh
# Runs ON THE DEVICE (copied to /storage/roms/ports/fnv). Headless benchmark: quick start to Doc Mitchell's porch,
# wait 10 s, measure BENCH seconds (default 60), print the [bench] line. Stops EmulationStation for the run.
# usage: devbench.sh <tag> [binary] [ENV=value ...]
TAG=$1; B=${2:-./fnv_linux}; shift; shift
# one run at a time: a second caller waits here for the first to finish (two games at once swap and skew both)
[ -z "$DEVBENCH_LOCKED" ] && exec env DEVBENCH_LOCKED=1 flock /tmp/devbench.lock sh "$0" "$TAG" "$B" "$@"
cd /storage/roms/ports/fnv
systemctl stop essway.service; sleep 2; sync; echo 3 > /proc/sys/vm/drop_caches
env FNV_START=quick FNV_BENCH=${BENCH:-60} "$@" timeout 400 $B --exe /storage/roms/ports/fnv/FalloutNV.exe --docs /storage/roms/ports/fnv/docs --log /tmp/fnv_$TAG.log >/dev/null 2>&1
echo "$TAG: $(grep -E '\[bench\]|signal|stopping|pure virtual' /tmp/fnv_$TAG.log | head -2)"
# give the screen back only when no other run waits for the lock (each waiting run has a flock process; one is ours)
[ "$(pgrep -f 'flock /tmp/devbench.lock' | wc -l)" -le 1 ] && systemctl start essway.service

exit 0
