#!/bin/sh
# The Elder Scrolls V: Skyrim (the 2011 edition). Runs ON THE DEVICE (from "Skyrim.sh" in the ports menu). The device and distribution specifics come from
# target.conf next to this script (a copy of setup/targets/<device>-<distro>.sh, written by build.sh): stops the
# frontend (RAM the game needs), plays the game with the controller from the main menu, then starts the frontend again.
# Quit: the game's own menu, or hold the guide (Menu) button for 2 s.
# Log: play.log next to this script (the previous session's: play.log.1)
D=$(cd "$(dirname "$0")" && pwd)
cd "$D"
[ -f "$D/target.conf" ] || { echo "play.sh: $D/target.conf missing (copy the whole skyrim folder from build.sh's output)" >&2; exit 1; }
. "$D/target.conf"
[ -n "$T_FRONTEND_STOP" ] && eval "$T_FRONTEND_STOP" 2>/dev/null
# Mali blob page pools: the device pool kept 64 MB of free pages and each GL context up to 64 MB more (RAM the game then
# lacked: zram). 4 MB each (pages); not persistent, reset at boot. MALI_POOL=16384 restores the driver default.
M=/sys/class/misc/mali0/device/mempool; [ -w $M/max_size ] && { echo ${MALI_POOL:-1024} > $M/max_size; echo ${MALI_POOL:-1024} > $M/ctx_default_max_size; }
sleep 2
# keep the previous session's log (a crash's evidence would otherwise be overwritten by the next start)
[ -f play.log ] && mv -f play.log play.log.1; [ -f play.out ] && mv -f play.out play.out.1
eval "export $T_VIDEO_ENV"
# started as a system unit with no login session, the user's runtime folder may not exist
[ -n "$XDG_RUNTIME_DIR" ] && [ ! -d "$XDG_RUNTIME_DIR" ] && { XDG_RUNTIME_DIR=/tmp/fnv-xdg-$(id -u); mkdir -p -m 700 "$XDG_RUNTIME_DIR"; }
# the renderer: target.conf's T_GFX_API_TES5 when the device runs Skyrim differently from the Fallouts (the RG35XX Pro:
# GLES: Vulkan is slower there), else T_GFX_API: the default, unless the Display menu's Renderer (port.ini renderer=)
# picks one. FNV_GFX_API=gles|vulkan set by the user overrides both.
export FNV_GFX_API_DEFAULT=${T_GFX_API_TES5:-${T_GFX_API:-gles}}
# ETC2 texture pack + the streamed texture archive (Skyrim - Textures cut to its <= 64 px levels, the rest streamed from
# the pack; the DLC archives in Data are cut the same way): Skyrim's archive list with Textures_s in place of Textures.
# Streaming defaults: a 32 MB pool (this release's Skyrim has no Texture Size option yet: without the pin the binary's
# 64 MB default applied, issue #5; FNV_TEX_BUDGET_MB=<MB> before starting overrides it), 512 px cap, priority ask
# ordering + aggressive eviction (stale textures drop to their tail every frame); proactive pageout of stale arena
# segments.
export FNV_TEXPACK=${FNV_TEXPACK-textures.etc2pack} FNV_TEX_BUDGET_MB=${FNV_TEX_BUDGET_MB:-32} \
  FNV_TEX_MAX=${FNV_TEX_MAX:-512} FNV_TEX_PRIORITY=${FNV_TEX_PRIORITY:-1} \
  FNV_TEX_EVICT_ALL=${FNV_TEX_EVICT_ALL:-1} FNV_TEX_MIN_AGE=${FNV_TEX_MIN_AGE:-20} \
  FNV_PAGEOUT=${FNV_PAGEOUT:-0} FNV_PAGEOUT_AGE=${FNV_PAGEOUT_AGE:-20} FNV_MLOCK=${FNV_MLOCK:-0}
# fUpdateBudgetMS:Papyrus 4.0 (default 1.2 ms of script time per frame): handheld CPUs left scripts far behind (a new game's
# start-up quests ran 70-90 s late); no fps change on the RG35XX Pro (2026-12-29: 20.0 -> 20.6 fps, inn 16.0 -> 16.1)
# iShaderPackageMemoryCap:Display 81920 (the PS3's value): 10-20 MB less memory on a teleport route, same fps (RG35XX Pro)
[ -f "Data/Skyrim - Textures_s.bsa" ] && export FNV_INI_EXTRA="${FNV_INI_EXTRA-sResourceArchiveList:Archive=Skyrim - Misc.bsa, Skyrim - Shaders.bsa, Skyrim - Textures_s.bsa, Skyrim - Interface.bsa, Skyrim - Animations.bsa, Skyrim - Meshes.bsa, Skyrim - Sounds.bsa;fUpdateBudgetMS:Papyrus=4.0;iShaderPackageMemoryCap:Display=81920}"
for db in $T_PAD_DBS; do [ -f "$db" ] && export SDL_GAMECONTROLLERCONFIG_FILE="$db" && break; done
chmod +x ./tes5_a64gfx 2>/dev/null   # in case the copy (network share, exFAT) dropped the execute bit
# an older system glibc: the whole glibc family (libc, libm, libpthread, ...) from the newer runtime the binary is
# linked against; Vulkan also needs the folders of the system's Vulkan driver. For the game only: the system's own
# programs (systemctl, sudo, ...) cannot run with that glibc.
LP=$T_GLIBC
# both renderers: the system folders hold the GPU driver (Vulkan ICD, or the blob's libEGL/libGLESv2 for GLES)
[ -n "$T_VK_LIBPATH" ] && LP=${LP:+$LP:}$T_VK_LIBPATH
if [ -d "$D/glibc/lib64" ]; then
  # the bundled 2.42 runtime goes first: system libraries (SDL/EGL) pull in libpthread and friends from the system
  # glibc, and a 2.30 libpthread against a 2.42 libc dies on GLIBC_PRIVATE symbols
  LP="$D/glibc/lib64:$D/glibc/lib${LP:+:$LP}"
fi
[ -n "$LP" ] && LP=$LP${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH} || LP=${LD_LIBRARY_PATH:-}
# Command ring 32 -> 16 MB: the ring is zero-filled at startup, so all of it is resident; 16 MB saves ~15-16 MB of
# rss+swap with no measured cost (porch pairs, a full travel route, and a Strip A/B -- fps identical, 2026-12-18).
# FNV_RING_MB=32 reverts.
export FNV_RING_MB=${FNV_RING_MB:-16}
# malloc_trim under memory pressure
export FNV_MALLOC_TRIM=${FNV_MALLOC_TRIM:-1}
# vm.swappiness while the game runs (zram swap: 0 stops the kernel from swapping and it drops the game's own code
# instead), put back when this launcher ends (also after a crash or a kill by the menu); FNV_SWAPPINESS=<n> picks the
# value, FNV_SWAPPINESS=off leaves it alone. 60 measured on the R36S clone: 25/60/100 all fine, 0 crawled at 0.2 fps
SW=${FNV_SWAPPINESS:-60}
setsw() { { echo "$1" > /proc/sys/vm/swappiness; } 2>/dev/null || echo "$1" | sudo -n tee /proc/sys/vm/swappiness >/dev/null 2>&1; }
SWAP_OLD=$(cat /proc/sys/vm/swappiness 2>/dev/null)
if [ "$SW" != off ] && [ -n "$SWAP_OLD" ] && [ "$SWAP_OLD" != "$SW" ]; then
  if setsw "$SW"; then trap 'setsw "$SWAP_OLD"' EXIT; trap 'exit 1' INT TERM HUP
  else echo "[play] warning: could not set vm.swappiness" >&2; fi
fi
# the kernel does not expand $ORIGIN in PT_INTERP, so on distros without /opt/glibc-2.42 the binary cannot be
# exec'd directly: go through the bundled loader (its RUNPATH still resolves libc from glibc/). The bundled and
# /opt runtimes are the same 2.42, so using the bundle everywhere keeps one source of truth.
if [ -x ./glibc/lib/ld-linux-aarch64.so.1 ]; then
  # no exec here: the frontend restart below must survive the game exiting (or crashing)
  LD_LIBRARY_PATH=$LP ./glibc/lib/ld-linux-aarch64.so.1 ./tes5_a64gfx --exe "$D/TESV.exe" --docs "$D/docs" --log "$D/play.log" >"$D/play.out" 2>&1
else
  # no bundle (the system glibc is new enough): run the binary directly
  LD_LIBRARY_PATH=$LP ./tes5_a64gfx --exe "$D/TESV.exe" --docs "$D/docs" --log "$D/play.log" >"$D/play.out" 2>&1
fi
[ -n "$T_FRONTEND_START" ] && eval "$T_FRONTEND_START" 2>/dev/null
exit 0
