#!/usr/bin/env bash
# Installs Fallout: New Vegas on an R36S-class clone (ArkOS, Rockchip RK3326, Mali-G31 blob) -- SEPARATE from the
# RG35XX Pro / ROCKNIX flow (build.sh + scripts/device/play.sh), which this never touches.
#
# Why the clone needs its own path:
#   * its system glibc is 2.30 (Ubuntu 19.10 base) but the binary is built against the Arm toolchain's glibc 2.42, so
#     it is relinked to run against the device's /opt/glibc-2.42 runtime (--dynamic-linker + rpath), and launched with
#     LD_LIBRARY_PATH pointing there so the whole glibc family (libc/libm/libpthread/...) stays 2.42-consistent;
#   * the display is a DRM/KMS console (EmulationStation on tty1), not Wayland, so SDL uses the kmsdrm video driver;
#   * EmulationStation is emulationstation.service (not ROCKNIX's essway.service) and holds the DRM master, so it is
#     stopped around the run;
#   * the pad is a "GO-Super Gamepad" (odroidgo3, usb 484b:1100) whose mapping lives in ArkOS's PortMaster
#     gamecontrollerdb, not in the binary's built-in H700 fallback -- so SDL_GAMECONTROLLERCONFIG_FILE points at it.
#
# usage: scripts/install-r36s.sh [options]
#   -d, --device USER@HOST   clone ssh target (required to deploy; e.g. ark@<clone-ip>)
#   -p, --path DIR           install dir on the clone    (default: auto-detect -- /roms2/ports/fnv if /roms2 exists, else /roms/ports/fnv)
#   -s, --src DIR            assembled game-data folder  (default: auto-find an output/fnv with Data/ + textures.etc2pack)
#       --binary FILE        use this prebuilt aarch64 binary instead of building one
#       --build              force a rebuild of the a64r36s binary even if present
#       --no-build           never build; fail if no --binary and no built binary is found
#       --no-deploy          stage into output-r36s/ locally, do not touch the device
#       --no-es              do not stop/start EmulationStation around the run (launcher still written)
#   -h, --help
#
# env: FNV_JOBS (compile jobs), FNV_DECOMP (decomp folder; default <repo>/fnv_decomp), FNV_R36S_GLIBC (default
#      /opt/glibc-2.42/64/lib), FNV_R36S_ES_SERVICE (default emulationstation.service), FNV_R36S_PAD_DB (controller db)
#
# The game data is device-independent, so it is reused from an existing build.sh output (--src); only the binary and
# the launcher are clone-specific. Nothing here is ever copied to the RG35XX Pro tree.
set -euo pipefail

R=$(cd "$(dirname "$0")/.." && pwd)          # repo root (this script lives in <repo>/scripts/)
RECOMP="$R/recomp"

DEVICE=""   # required to deploy: pass -d USER@HOST (e.g. ark@<clone-ip>)
DEST=""   # auto-detect on deploy: /roms2/ports/fnv if /roms2 exists, else /roms/ports/fnv
SRC=""
BIN=""
FORCE_BUILD=0       # --build: rebuild even if the a64r36s binary already exists
NO_BUILD=0          # --no-build: never build; fail if no binary is available
DEPLOY=1
ES=1
GLIBC="${FNV_R36S_GLIBC:-/opt/glibc-2.42/64/lib}"
ESSVC="${FNV_R36S_ES_SERVICE:-emulationstation.service}"
PADDB="${FNV_R36S_PAD_DB:-}"
VARIANT=a64r36s

die() { printf 'error: %s\n' "$*" >&2; exit 1; }
step() { printf '\n==> %s\n' "$*"; }

while [ $# -gt 0 ]; do
  case "$1" in
    -d|--device)  DEVICE=${2:?}; shift 2 ;;
    -p|--path)   DEST=${2:?}; shift 2 ;;
    -s|--src)    SRC=${2:?}; shift 2 ;;
    --binary)    BIN=${2:?}; shift 2 ;;
    --build)     FORCE_BUILD=1; shift ;;
    --no-build)  NO_BUILD=1; shift ;;
    --no-deploy) DEPLOY=0; shift ;;
    --no-es)     ES=0; shift ;;
    -h|--help)   sed -n '2,30p' "$0"; exit 0 ;;
    *) die "unknown option: $1 (see --help)" ;;
  esac
done

LINKER="$GLIBC/ld-linux-aarch64.so.1"
STAGE="$R/output-r36s"
F="$STAGE/fnv"
BUILT="$RECOMP/out/recomp/linux_aarch64_$VARIANT/fnv_linux"

# ---- locate the game data (device-independent; reused from a build.sh output) --------------------------------------
if [ -z "$SRC" ]; then
  for c in "$R/output/fnv" "$R/dist/fnv"; do
    if [ -d "$c/Data" ] && [ -f "$c/textures.etc2pack" ]; then SRC="$c"; break; fi
  done
fi
[ -n "$SRC" ] || die "no game-data folder found; pass --src <folder with Data/ + textures.etc2pack> (run build.sh first)"
[ -d "$SRC/Data" ] && [ -f "$SRC/textures.etc2pack" ] || die "--src $SRC is not an assembled fnv folder (needs Data/ + textures.etc2pack)"
SRC=$(cd "$SRC" && pwd)
step "game data: $SRC"

# ---- build the clone binary (glibc-2.42 dynamic linker + rpath) -----------------------------------------------------
if [ -z "$BIN" ]; then
  if [ ! -f "$BUILT" ] || [ "$FORCE_BUILD" = 1 ]; then
    [ "$NO_BUILD" = 1 ] && die "--no-build given but no binary at $BUILT; pass --binary or drop --no-build"
    [ -d "$RECOMP/out/recomp" ] || die "no lifted sources in recomp/out; run build.sh (or the lift) first"
    command -v python3 >/dev/null || die "python3 missing"
    step "building $VARIANT (aarch64 + graphics, linked against $GLIBC)"
    ( cd "$RECOMP"
      export FNV_DECOMP="${FNV_DECOMP:-$R/fnv_decomp}"
      env FNV_JOBS="${FNV_JOBS:-8}" FNV_TARGET=aarch64 FNV_GFX=1 FNV_OPT=-O3 FNV_VARIANT="$VARIANT" \
          FNV_LDFLAGS="-Wl,--dynamic-linker=$LINKER -Wl,-rpath,$GLIBC" \
          python3 -B tools/recomp_build_linux.py )
  fi
  [ -f "$BUILT" ] || die "the build did not produce $BUILT"
  BIN="$BUILT"
fi
[ -f "$BIN" ] || die "--binary $BIN not found"
step "binary: $BIN"

# ---- pick a controller database that knows the GO-Super pad (ArkOS keeps them under PortMaster) ----------------------
if [ -z "$PADDB" ]; then
  for c in /opt/system/Tools/PortMaster/gamecontrollerdb.txt \
           /opt/system/Tools/PortMaster/knulli/gamecontrollerdb.txt \
           /opt/system/Tools/PortMaster/batocera/gamecontrollerdb.txt; do
    PADDB="$c"; break   # resolved on-device at launch; this is the preferred default
  done
fi

# ---- stage the clone install folder ----------------------------------------------------------------------------------
step "staging $STAGE/fnv"
rm -rf "$F"; mkdir -p "$F/docs/My Games/FalloutNV" "$F/docs/FalloutNV"
# ship the binary stripped, like build.sh does (the built fnv_linux is ~175 MB unstripped, ~70 MB after)
if command -v llvm-objcopy >/dev/null 2>&1; then llvm-objcopy --strip-debug "$BIN" "$F/fnv_a64gfx"; else cp -f "$BIN" "$F/fnv_a64gfx"; fi
# data: reuse the assembled folders from the source. -a preserves mtimes so a re-deploy rsyncs only what changed.
cp -a --reflink=auto "$SRC/Data" "$F/" 2>/dev/null || cp -a "$SRC/Data" "$F/"
[ -f "$SRC/textures.etc2pack" ] && cp -a --reflink=auto "$SRC/textures.etc2pack" "$F/"
for f in FalloutNV.exe Fallout_default.ini; do [ -f "$SRC/$f" ] && cp -a --reflink=auto "$SRC/$f" "$F/"; done
if [ -d "$SRC/docs" ]; then cp -a --reflink=auto "$SRC/docs/." "$F/docs/" 2>/dev/null || true; fi

# ArkOS launcher: stops emulationstation.service (it holds the DRM master + RAM), runs under the /opt glibc, DRM/KMS
# console video, GLES, and the PortMaster pad mapping; restores ES afterwards. Quit: the game menu or guide held 2 s.
cat > "$F/play.sh" <<EOF
#!/bin/sh
# R36S clone (ArkOS / RK3326 / Mali-G31): runs FNV from the ports menu as its own systemd unit. Generated by
# scripts/install-r36s.sh; the RG35XX Pro / ROCKNIX launcher is a different file and is not touched by this.
D=\$(cd "\$(dirname "\$0")" && pwd)
cd "\$D"
[ "$ES" = 1 ] && sudo systemctl stop $ESSVC 2>/dev/null
# Mali blob page pools: cap the driver's free-page caches so the game has the RAM (zram otherwise absorbs it).
M=/sys/class/misc/mali0/device/mempool; [ -w \$M/max_size ] && { echo \${MALI_POOL:-1024} > \$M/max_size; echo \${MALI_POOL:-1024} > \$M/ctx_default_max_size; }
sleep 2
[ -f play.log ] && mv -f play.log play.log.1; [ -f play.out ] && mv -f play.out play.out.1
# system glibc is 2.30 but the binary is linked against 2.42: run the whole glibc family from /opt, DRM/KMS console
# video (no Wayland on ArkOS), GLES (the blob's Vulkan ICD is not reachable under the /opt loader), GO-Super pad map.
export LD_LIBRARY_PATH=$GLIBC
export XDG_RUNTIME_DIR=/run/user/\$(id -u)
export SDL_VIDEODRIVER=kmsdrm
export FNV_GFX_API=gles
for db in $PADDB /opt/system/Tools/PortMaster/knulli/gamecontrollerdb.txt /opt/system/Tools/PortMaster/batocera/gamecontrollerdb.txt; do [ -f "\$db" ] && export SDL_GAMECONTROLLERCONFIG_FILE="\$db" && break; done
./fnv_a64gfx --exe "\$D/FalloutNV.exe" --docs "\$D/docs" --log "\$D/play.log" >"\$D/play.out" 2>&1
[ "$ES" = 1 ] && sudo systemctl start $ESSVC 2>/dev/null
exit 0
EOF

# ports-menu entry: hands off to play.sh in its own unit so stopping EmulationStation does not take this down too.
cat > "$STAGE/Fallout New Vegas.sh" <<EOF
#!/bin/sh
# EmulationStation ports entry for the R36S clone: runs play.sh in its own systemd unit (it stops ES, which would
# otherwise take this script down with it), so this returns at once. Generated by scripts/install-r36s.sh.
systemctl --user reset-failed fnv-play.service 2>/dev/null
D=\$(dirname "\$(readlink -f "\$0")")/fnv
systemd-run --user --unit=fnv-play --collect sh "\$D/play.sh"
EOF

chmod +x "$F/fnv_a64gfx" "$F/play.sh" "$STAGE/Fallout New Vegas.sh"
step "staged:"; du -sh --apparent-size "$F" 2>/dev/null | sed 's/\t.*//; s/^/  /'

# ---- deploy to the clone ----------------------------------------------------------------------------------------------
if [ "$DEPLOY" = 1 ]; then
  [ -n "$DEVICE" ] || die "no deploy target; pass -d USER@HOST (e.g. ark@<clone-ip>) or use --no-deploy"
  if [ -z "$DEST" ]; then
    base=$(ssh -o ConnectTimeout=10 "$DEVICE" '[ -d /roms2 ] && echo /roms2 || echo /roms' 2>/dev/null || echo /roms)
    DEST="$base/ports/fnv"
  fi
  step "deploying to $DEVICE:$DEST"
  ssh -o ConnectTimeout=10 "$DEVICE" "mkdir -p '$DEST'" || die "cannot reach $DEVICE (is it on? same network? key auth?)"
  # binary + launcher first (small), then the bulk data; --partial so an interrupted run resumes
  rsync -rt --no-perms --no-o --no-g -e "ssh -o ConnectTimeout=10" "$F/fnv_a64gfx" "$DEVICE:$DEST/fnv_a64gfx"
  rsync -rt --no-perms --no-o --no-g -e "ssh -o ConnectTimeout=10" "$F/play.sh" "$DEVICE:$DEST/play.sh"
  rsync -rt --no-perms --no-o --no-g --partial -e "ssh -o ConnectTimeout=10" \
        "$F/Data" "$F/textures.etc2pack" "$F/docs" "$DEVICE:$DEST/" 2>/dev/null || true
  for f in FalloutNV.exe Fallout_default.ini; do
    [ -f "$F/$f" ] && rsync -rt --no-perms --no-o --no-g -e "ssh -o ConnectTimeout=10" "$F/$f" "$DEVICE:$DEST/" || true
  done
  # ports-menu entry beside the fnv folder (where ArkOS/ES scans for ports)
  ports_dir=$(dirname "$DEST")
  rsync -rt --no-perms --no-o --no-g -e "ssh -o ConnectTimeout=10" "$STAGE/Fallout New Vegas.sh" "$DEVICE:$ports_dir/" 2>/dev/null || \
    echo "note: could not place 'Fallout New Vegas.sh' in $ports_dir; copy it manually"
  ssh "$DEVICE" "chmod +x '$DEST/fnv_a64gfx' '$DEST/play.sh' '$ports_dir/Fallout New Vegas.sh' 2>/dev/null; true"
  step "deployed. On the clone, refresh the game list (or restart EmulationStation) and launch 'Fallout New Vegas' from Ports."
else
  step "staged only (--no-deploy): $STAGE"
fi

step "done"