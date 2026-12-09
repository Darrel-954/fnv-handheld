#!/bin/sh
# usage (device): sky.sh <tag> <end_s> [ENV..]: loads Saves/sky.fos (any save of yours with the camera looking at the sky, copied to that name), then
# (unless NOPERF=1) perf-records the whole game for 20 s from 25 s after arrival: /tmp/perf_<tag>.data, /tmp/perf_<tag>.txt.
# end_s must be >= arrival (~65 s) + 45.
TAG=$1; SHOT=$2; shift; shift
cd /storage/roms/ports/fnv
S="docs/My Games/FalloutNV/Saves"
[ -f "$S/sky.fos" ] || { echo "copy a save to $S/sky.fos first"; exit 1; }
rm -f /tmp/fnv_$TAG.log /tmp/perf_$TAG.data
sh devgfx.sh $TAG ./fnv_a64gfx "$SHOT" FNV_START=load:sky "$@" >/tmp/dev_$TAG.out 2>&1 &
i=0; while ! grep -q "on the porch" /tmp/fnv_$TAG.log 2>/dev/null; do sleep 2; i=$((i+2)); [ $i -gt 150 ] && { echo no arrival; exit 1; }; done
echo "arrived after ~$i s"
[ -n "$NOPERF" ] && { wait; exit 0; }
sleep 25
G=$(pidof fnv_a64gfx)
ls /proc/$G/task | while read t; do echo "$t $(cat /proc/$G/task/$t/comm)"; done > /tmp/thr_$TAG.txt
perf record -F 997 -p $G -o /tmp/perf_$TAG.data -- sleep 20 2>&1 | tail -1
perf script -i /tmp/perf_$TAG.data -F comm,tid,ip,sym,dso 2>/dev/null > /tmp/perf_$TAG.txt
wait
