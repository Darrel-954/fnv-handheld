#!/bin/sh
# Runs ON THE DEVICE. Travel route test for memory: loads a save, then teleports the player to 12 map markers in the
# Mojave worldspace 40 s apart (FNV_ROUTE, god mode on), and samples memory every 10 s while it runs.
# usage: [BIN=fnv_a64gfx] [SAVE=route] sh route.sh <tag> [ENV=value ...]
#   e.g. sh route.sh c36 "FNV_INI_EXTRA=uExterior Cell Buffer:General=36"
# Output: /tmp/mem_<tag>.txt, one line per sample: seconds, game RSS MB, game swap MB, Mali driver MB, full memory
# pressure (avg10); the game's own log /tmp/fnv_<tag>.log ([route] lines, [boot] rss/swap/fps every 5 s, [mem],
# [gfx] memory). Takes the device's bench lock through devgfx.sh; check that the user is not playing first.
# SAVE must be past character creation (a FNV_START=quick save gets the name menu on leaving Goodsprings and the run
# stalls there). The route avoids Quarry Junction (deathclaws) and other worldspaces (the Strip, Freeside).
TAG=$1; shift
B=${BIN:-fnv_a64gfx}
cd /storage/roms/ports/fnv
# Primm, Nipton, Novac, Boulder City, Sloan, Mojave Outpost, Goodsprings Source, Red Rock Canyon, Jacobstown,
# Bitter Springs, Black Mountain, Goodsprings (persistent map-marker REFRs in FalloutNV.esm)
R="30:player.moveto CDF46;70:player.moveto CDF13;110:player.moveto 9289B;150:player.moveto CDF06;190:player.moveto E62DF;230:player.moveto CDF4F;270:player.moveto E3938;310:player.moveto CDF53;350:player.moveto CDF57;390:player.moveto CDF0A;430:player.moveto CDEFB;470:player.moveto CDF51"
( sleep 20; T0=$(date +%s); while true; do P=$(pidof $B); [ -z "$P" ] && { sleep 5; P=$(pidof $B); [ -z "$P" ] && break; }
  echo "$(( $(date +%s)-T0+20 )) $(awk '/VmRSS|VmSwap/{printf "%d ", $2/1024}' /proc/$P/status) $(awk '/mali0 /{print int($2*4/1024)}' /sys/kernel/debug/mali0/gpu_memory) $(awk '/full/{print $2}' /proc/pressure/memory)"
  sleep 10; done ) > /tmp/mem_$TAG.txt 2>/dev/null &
sh devgfx.sh $TAG ./$B 560 FNV_START=load:${SAVE:-route} "FNV_ROUTE=$R" FNV_CONSOLE=tgm "$@" >/dev/null 2>&1
sleep 8
