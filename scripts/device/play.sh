#!/bin/sh
# Runs ON THE DEVICE (from "Fallout New Vegas.sh" in the ports menu, as its own systemd unit): stops EmulationStation
# (183 MB the game needs; Sway keeps running), plays the game with the controller from the main menu, then gives the
# screen back to EmulationStation. Quit: the game's own menu, or hold the guide (Menu) button for 2 s.
# Log: play.log next to this script
D=$(cd "$(dirname "$0")" && pwd)
cd "$D"
systemctl stop essway.service
# Mali blob page pools: the device pool kept 64 MB of free pages and each GL context up to 64 MB more (RAM the game then
# lacked: zram). 4 MB each (pages); not persistent, reset at boot. MALI_POOL=16384 restores the driver default.
M=/sys/class/misc/mali0/device/mempool; [ -w $M/max_size ] && { echo ${MALI_POOL:-1024} > $M/max_size; echo ${MALI_POOL:-1024} > $M/ctx_default_max_size; }
sleep 2
export XDG_RUNTIME_DIR=/var/run/0-runtime-dir WAYLAND_DISPLAY=wayland-1 SDL_VIDEODRIVER=wayland
chmod +x ./fnv_a64gfx 2>/dev/null   # in case the copy (network share) dropped the execute bit
./fnv_a64gfx --exe "$D/FalloutNV.exe" --docs "$D/docs" --log "$D/play.log" >"$D/play.out" 2>&1
systemctl start essway.service
