#!/usr/bin/env bash
# Turns YOUR Steam copy of Fallout: New Vegas into the files for the handheld, on an x86-64 Linux PC
# (on Windows, build.bat runs this script in WSL). Steps:
#   0. asks which device and distribution the files are for (setup/targets/<device>-<distro>.sh)
#   1. downloads the tools (Arm GNU toolchain, Steamless, fnv_decomp, etcpak, capstone, Debian arm64 SDL2/GLES libraries)
#   2. removes the Steam DRM wrapper from a copy of FalloutNV.exe (Steamless, under Wine; natively on Windows/WSL)
#   3. recompiles the exe to C++ and builds the aarch64 binary for that device and distribution
#   4. makes the ETC2 texture pack and the shrunk texture/sound archives
#   5. writes output/: "Fallout New Vegas.sh" and fnv/, which you copy to the ports folder on the SD card yourself
#      (or --deploy copies them over ssh)
#
# usage: ./build.sh [options] ["<Fallout New Vegas folder>"] [<out folder, default ./output>]
#        Without a folder it looks in your Steam libraries, then asks.
#   --device NAME        device, e.g. rg35xxpro or r36s     (default: ask; env FNV_DEVICE)
#   --distro NAME        distribution, e.g. rocknix or arkos (default: ask; env FNV_DISTRO)
#   --list               list the supported devices and distributions, then exit
#   --deploy USER@HOST   copy the result to the device over ssh (into the first of the profile's ports folders that
#                        exists; --deploy-path DIR overrides it) instead of by hand
# env:   FNV_JOBS (compile jobs; default: cores, limited to one per ~1.5 GB of RAM), FNV_SKIP_DATA=1 (binary only), FNV_NO_PGO=1 (ignore profiles/a64gfx.proftext)
# The game data is the same for every device: building for another device or distribution later only rebuilds the
# binary and rewrites the launcher in the same output folder.
# Nothing from the game ever leaves your machine (except to your own device with --deploy); everything generated stays
# in git-ignored folders.
set -euo pipefail

R=$(cd "$(dirname "$0")" && pwd)

# ---- options --------------------------------------------------------------------------------------------------------
DEV=${FNV_DEVICE:-}; DISTRO=${FNV_DISTRO:-}; DEPLOY=; DEPLOY_PATH=; LIST=0; POS=()
while [ $# -gt 0 ]; do
  case "$1" in
    --device)      DEV=${2:?--device needs a name}; shift 2 ;;
    --distro)      DISTRO=${2:?--distro needs a name}; shift 2 ;;
    --deploy)      DEPLOY=${2:?--deploy needs USER@HOST}; shift 2 ;;
    --deploy-path) DEPLOY_PATH=${2:?--deploy-path needs a folder}; shift 2 ;;
    --list)        LIST=1; shift ;;
    -h|--help)     sed -n '2,28p' "$0"; exit 0 ;;
    --)            shift; POS+=("$@"); break ;;
    -*)            echo "error: unknown option $1 (see --help)" >&2; exit 1 ;;
    *)             POS+=("$1"); shift ;;
  esac
done
set -- "${POS[@]+"${POS[@]}"}"

# ---- 0. device and distribution -------------------------------------------------------------------------------------
# one profile per pair: setup/targets/<device>-<distro>.sh (setup/targets/README.md)
TD="$R/setup/targets"
tget() { ( . "$TD/$1.sh"; eval "printf '%s' \"\${$2}\"" ); }   # a variable of a profile
devices() { for f in "$TD"/*-*.sh; do b=$(basename "$f" .sh); echo "${b%%-*}"; done | sort -u; }
distros() { for f in "$TD/$1"-*.sh; do [ -f "$f" ] || continue; b=$(basename "$f" .sh); echo "${b#*-}"; done; }
if [ $LIST = 1 ]; then
  for d in $(devices); do
    echo "$d: $(tget "$d-$(distros "$d" | head -1)" T_DEVICE_NAME)"
    for o in $(distros "$d"); do echo "    --device $d --distro $o   ($(tget "$d-$o" T_DISTRO_NAME))"; done
  done
  exit 0
fi
pick() {   # pick <prompt> <names...>: a numbered menu on the terminal, prints the chosen name
  local prompt=$1; shift
  local names=("$@") i a
  [ ${#names[@]} = 1 ] && { echo "${names[0]}"; return; }
  for i in "${!names[@]}"; do printf '  %d) %s\n' $((i + 1)) "${labels[$i]}" >&2; done
  while :; do
    read -r -p "$prompt [1-${#names[@]}]: " a || exit 1
    [[ "$a" =~ ^[0-9]+$ ]] && [ "$a" -ge 1 ] && [ "$a" -le ${#names[@]} ] && { echo "${names[$((a - 1))]}"; return; }
  done
}
ALL_DEV=($(devices))
[ ${#ALL_DEV[@]} -gt 0 ] || { echo "error: no target profiles in $TD" >&2; exit 1; }
if [ -z "$DEV" ]; then
  if [ -t 0 ]; then
    labels=(); for d in "${ALL_DEV[@]}"; do labels+=("$(tget "$d-$(distros "$d" | head -1)" T_DEVICE_NAME)"); done
    echo "Which device are these files for?"
    DEV=$(pick "Device" "${ALL_DEV[@]}")
  else
    echo "error: no device chosen; pass --device and --distro (./build.sh --list shows them)" >&2; exit 1
  fi
fi
DIS=($(distros "$DEV"))
[ ${#DIS[@]} -gt 0 ] || { echo "error: unknown device '$DEV' (./build.sh --list shows the supported ones)" >&2; exit 1; }
if [ -z "$DISTRO" ]; then
  if [ -t 0 ]; then
    labels=(); for o in "${DIS[@]}"; do labels+=("$(tget "$DEV-$o" T_DISTRO_NAME)"); done
    [ ${#DIS[@]} -gt 1 ] && echo "Which distribution (operating system) runs on it?"
    DISTRO=$(pick "Distribution" "${DIS[@]}")
  else
    echo "error: no distribution chosen; pass --distro (./build.sh --list shows them)" >&2; exit 1
  fi
fi
TARGET="$DEV-$DISTRO"
[ -f "$TD/$TARGET.sh" ] || { echo "error: no profile for $DEV with $DISTRO (supported for $DEV: ${DIS[*]}); see setup/targets/README.md to add one" >&2; exit 1; }
T_GLIBC=; T_PORTS_DIRS=
. "$TD/$TARGET.sh"
echo "target: $T_DEVICE_NAME, $T_DISTRO_NAME"
# the binary: one build per glibc (the default links against the toolchain's 2.42; a target whose distribution may
# lack that runtime gets its own build folder and carries the runtime in the game folder under $ORIGIN/glibc, so it
# runs on distros without /opt/glibc-2.42 -- dArkOSen-style debloats included)
VARIANT=a64gfx; LDF=
if [ -n "$T_GLIBC" ]; then
  VARIANT=a64gfx_$(printf '%s' "$T_GLIBC" | cksum | cut -d' ' -f1)
  # libstdc++ static: its soname needs a versioned real name + symlink, and SD-card filesystems (exFAT/FAT32) have no symlinks
  LDF='-static-libstdc++ -Wl,--dynamic-linker=$ORIGIN/glibc/lib/ld-linux-aarch64.so.1 -Wl,-rpath,$ORIGIN/glibc/lib:$ORIGIN/glibc/lib64'
fi

find_game() {   # the game in any Steam library on this PC (native, ~/.steam or Flatpak Steam)
  local root lib
  for root in "$HOME/.local/share/Steam" "$HOME/.steam/steam" "$HOME/.var/app/com.valvesoftware.Steam/.local/share/Steam"; do
    [ -f "$root/steamapps/libraryfolders.vdf" ] || continue
    while IFS= read -r lib; do
      if [ -f "$lib/steamapps/common/Fallout New Vegas/FalloutNV.exe" ]; then
        echo "$lib/steamapps/common/Fallout New Vegas"; return 0
      fi
    done < <(echo "$root"; sed -n 's/^[[:space:]]*"path"[[:space:]]*"\(.*\)"[[:space:]]*$/\1/p' "$root/steamapps/libraryfolders.vdf")
  done
  return 0
}

GAME=${1:-}
if [ -z "$GAME" ]; then
  FOUND=$(find_game)
  [ -t 0 ] || GAME=$FOUND
  if [ -z "$GAME" ] && [ -t 0 ]; then
    echo "Where is Fallout: New Vegas installed? (Steam: right-click the game > Manage > Browse local files)"
    [ -n "$FOUND" ] && echo "Found: $FOUND  (press Enter to use it)"
    read -r -p "Fallout New Vegas folder: " GAME || true
    GAME=${GAME:-$FOUND}
    GAME=${GAME%\"}; GAME=${GAME#\"}; GAME=${GAME%\'}; GAME=${GAME#\'}   # pasted with quotes
  fi
fi
[ -n "$GAME" ] || { echo "usage: ./build.sh \"<Fallout New Vegas folder>\" [out folder]" >&2; exit 1; }
[ -d "$GAME" ] || { echo "error: no such folder: $GAME" >&2; exit 1; }
GAME=$(cd "$GAME" && pwd)
OUT=$(mkdir -p "${2:-$R/output}" && cd "${2:-$R/output}" && pwd)
echo "game:   $GAME"
echo "output: $OUT"
MEM_JOBS=$(awk '/^MemTotal:/ { j = int(($2 / 1024 - 2048) / 1536); print (j < 1 ? 1 : j) }' /proc/meminfo)
JOBS=${FNV_JOBS:-$(( $(nproc) < MEM_JOBS ? $(nproc) : MEM_JOBS ))}
IN_WSL=0
grep -qi microsoft /proc/sys/kernel/osrelease 2>/dev/null && IN_WSL=1   # Windows Subsystem for Linux

# ---- pinned inputs --------------------------------------------------------------------------------------------------
STEAM_EXE_SHA=3a87f92f011e5dc9179ddf733cf08be2b39ea6e5b7a8a9e3a9a72dafcc1b104d     # Steam FalloutNV.exe 1.4.0.525
UNPACKED_EXE_SHA=84503f801595d4413b7ea0770e9aa372afdb8b02538448bbba050914d889869f  # the same after Steamless
GOG_EXE_SHA=89e7020487e80f20ddc92ea641c4433b2c6839a82f45a076e414d167d11dd0fe  # GOG FalloutNV.exe 1.4.0.525 (already unpacked; .text identical to the Steamless output except 16 padding bytes)
TC_URL=https://developer.arm.com/-/media/Files/downloads/gnu/15.2.rel1/binrel/arm-gnu-toolchain-15.2.rel1-x86_64-aarch64-none-linux-gnu.tar.xz
TC_DIR=toolchains/arm-gnu-toolchain-15.2.rel1-x86_64-aarch64-none-linux-gnu
STEAMLESS_URL=https://github.com/atom0s/Steamless/releases/download/v3.1.0.5/Steamless.v3.1.0.5.-.by.atom0s.zip
DECOMP_URL=https://github.com/momusdigital/fnv_decomp
DECOMP_REV=2b07cb3
ETCPAK_URL=https://github.com/wolfpld/etcpak
ETCPAK_REV=3d716e1550023dc5ff8b602636af8b76584e0b66
CAPSTONE=capstone==5.0.9
VKHEADERS_URL=https://github.com/KhronosGroup/Vulkan-Headers
VKHEADERS_REV=v1.3.276

step() { printf '\n==> %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

# ---- 0. checks ------------------------------------------------------------------------------------------------------
missing=
TOOLS="clang clang++ ld.lld llvm-objcopy python3 git curl unzip xz tar sha256sum"
[ $IN_WSL = 1 ] || TOOLS="$TOOLS wine"                                  # WSL runs Steamless on Windows itself
for t in $TOOLS; do
  command -v $t >/dev/null || missing="$missing $t"
done
[ -z "$missing" ] || die "missing tools:$missing (see README.md, Requirements)"
echo '#include <zlib.h>' | clang -E -x c - >/dev/null 2>&1 || die "zlib headers missing (zlib1g-dev / zlib)"
python3 -c 'import venv' 2>/dev/null || die "python3 venv module missing (python3-venv)"
[ "$(uname -m)" = x86_64 ] || die "the build machine must be x86-64 Linux"
[ -f "$GAME/FalloutNV.exe" ] && [ -f "$GAME/Data/FalloutNV.esm" ] || die "$GAME is not a Fallout New Vegas folder"

cd "$R"
mkdir -p dl toolchains game work

# ---- 1. tools -------------------------------------------------------------------------------------------------------
step "tools"
if [ ! -x "$TC_DIR/bin/aarch64-none-linux-gnu-g++" ]; then
  echo "Arm GNU toolchain 15.2 (aarch64)"
  curl -fL --progress-bar -o dl/armtc-aarch64.tar.xz "$TC_URL"
  tar -xf dl/armtc-aarch64.tar.xz -C toolchains
fi
if [ ! -d fnv_decomp/.git ]; then echo "cloning fnv_decomp"; git clone "$DECOMP_URL" fnv_decomp; fi
git -C fnv_decomp checkout -q "$DECOMP_REV"
if [ ! -d dl/etcpak/.git ]; then echo "cloning etcpak"; git clone "$ETCPAK_URL" dl/etcpak; fi
git -C dl/etcpak checkout -q "$ETCPAK_REV"
if [ ! -f dl/steamless/Steamless.CLI.exe ]; then
  curl -fL --progress-bar -o dl/steamless.zip "$STEAMLESS_URL"
  rm -rf dl/steamless && mkdir -p dl/steamless && unzip -q dl/steamless.zip -d dl/steamless
fi
[ -x venv/bin/python ] || python3 -m venv venv
venv/bin/python -c 'import capstone' 2>/dev/null || { echo 'installing capstone'; venv/bin/pip install "$CAPSTONE"; }
[ -f sysroot-aarch64-panfrost/lib/libSDL2-2.0.so.0 ] || python3 -I setup/fetch_sysroot.py sysroot-aarch64-panfrost
# Vulkan renderer: Khronos headers, and glslang + SPIRV-Tools (static, Debian arm64) for its run-time shader compiler
if [ ! -d dl/Vulkan-Headers/.git ]; then echo "cloning Vulkan-Headers"; git clone "$VKHEADERS_URL" dl/Vulkan-Headers; fi
git -C dl/Vulkan-Headers checkout -q "$VKHEADERS_REV"
[ -f sysroot-aarch64-vk/lib/libglslang.a ] || python3 -I recomp/tools/fetch_vk_sysroot.py sysroot-aarch64-vk

# ---- 2. the exe without the Steam wrapper ---------------------------------------------------------------------------
step "FalloutNV.exe"
GEXE=game/FalloutNV.exe
GSHA=""; [ -f "$GEXE" ] && GSHA=$(sha256sum < "$GEXE" | cut -d' ' -f1)
SAVED=$(cat game/FalloutNV.exe.sha 2>/dev/null || true)
if [ ! -f "$GEXE" ] || { [ "$GSHA" != "$UNPACKED_EXE_SHA" ] && [ "$GSHA" != "$SAVED" ]; }; then
  if [ "$(sha256sum < "$GAME/FalloutNV.exe" | cut -d' ' -f1)" = $GOG_EXE_SHA ]; then
    # GOG ships the exe already unpacked (no SteamStub): use it as-is, no Steamless step
    echo "GOG FalloutNV.exe: using it directly (already unpacked)"
    cp "$GAME/FalloutNV.exe" "$GEXE"
  else
    # Unrecognized hash (a different Steamless build, a re-packed or modified exe): warn loudly, but do not die.
    # Try Steamless anyway; if that fails, the exe is used as-is below and its hash remembered.
    echo "WARNING: FalloutNV.exe hashes to $(sha256sum < "$GAME/FalloutNV.exe" | cut -d' ' -f1)" >&2
    echo "         This is not the pinned Steam ($STEAM_EXE_SHA) or GOG ($GOG_EXE_SHA) 1.4.0.525 exe." >&2
    echo "         Trying Steamless anyway; if it fails, the exe will be used as-is and may not work." >&2
  cp "$GAME/FalloutNV.exe" game/FalloutNV.steam.exe
  rm -f game/FalloutNV.steam.exe.unpacked.exe
  if [ $IN_WSL = 1 ]; then
    # Windows runs Steamless (.NET Framework 4, part of Windows) from its temp folder: .NET does not load plugins from
    # the \\wsl$ network path the Linux files would have
    WT=${FNV_WINTMP:-$(cd /mnt/c 2>/dev/null; cmd.exe /c 'echo %TEMP%' 2>/dev/null | tr -d '\r')}
    [ -n "$WT" ] || die "cannot find the Windows temp folder (is WSL interop enabled?)"
    SL="$(wslpath -a "$WT")/fnv-steamless"
    rm -rf "$SL" && mkdir -p "$SL" && cp -r dl/steamless/. "$SL/" && cp game/FalloutNV.steam.exe "$SL/" && chmod +x "$SL/Steamless.CLI.exe"
    ( cd "$SL" && cp -f Plugins/Steamless.API.dll Plugins/SharpDisasm.dll . 2>/dev/null || true
      echo "running Steamless on Windows"
      ./Steamless.CLI.exe "$(wslpath -w "$SL/FalloutNV.steam.exe")" ) || true
    [ -f "$SL/FalloutNV.steam.exe.unpacked.exe" ] && mv "$SL/FalloutNV.steam.exe.unpacked.exe" game/FalloutNV.steam.exe.unpacked.exe
    rm -rf "$SL"
  else
    ( cd dl/steamless && cp -f Plugins/Steamless.API.dll Plugins/SharpDisasm.dll . 2>/dev/null || true
      export WINEPREFIX="$R/wineprefix" WINEDEBUG=-all
      echo "running Steamless under Wine (a first run creates the Wine prefix; accept the Wine Mono install if asked)"
      wine Steamless.CLI.exe "$(winepath -w "$R/game/FalloutNV.steam.exe" 2>/dev/null)" ) || true   # a failed unpack must reach the as-is fallback below, not set -e
  fi
  if [ -f game/FalloutNV.steam.exe.unpacked.exe ]; then
    mv game/FalloutNV.steam.exe.unpacked.exe game/FalloutNV.exe
  else
    echo "WARNING: Steamless produced no output; using FalloutNV.exe as-is (it may already be unpacked, or it may not work)" >&2
    cp "$GAME/FalloutNV.exe" game/FalloutNV.exe
  fi
  fi
  GSHA=$(sha256sum < "$GEXE" | cut -d' ' -f1)
  if [ "$GSHA" != "$UNPACKED_EXE_SHA" ]; then
    # a different Steamless build can produce valid but byte-different output: warn and accept it, remembering the
    # hash so later builds do not re-run Steamless for it. The decomp probes still gate correctness when the game boots.
    echo "warning: the unpacked exe hashes to $GSHA, not the pinned $UNPACKED_EXE_SHA" >&2
    echo "         continuing; if the game misbehaves, verify the game files and re-run the build from a clean checkout" >&2
    echo "$GSHA" > game/FalloutNV.exe.sha
  else
    rm -f game/FalloutNV.exe.sha
  fi
fi
echo "ok: game/FalloutNV.exe"

# ---- 3. recompile and build -----------------------------------------------------------------------------------------
step "recompiling FalloutNV.exe to C++ (1-5 min)"
cd "$R/recomp"
export FNV_DECOMP="$R/fnv_decomp"
mkdir -p out/recomp
# lift again when the exe, the lifter or its hook/fix-up lists changed (a new hook renames the lifted body: stale
# sources then fail to link with a duplicate symbol)
if [ ! -f out/recomp/recomp_63.cpp ] || [ out/recomp/recomp_63.cpp -ot "$R/game/FalloutNV.exe" ] ||
   [ -n "$(find tools/recomp.py tools/lift_stubs.py port/recomp -maxdepth 1 -name '*.py' -o -maxdepth 1 -name '*.txt' 2>/dev/null | while read f; do [ "$f" -nt out/recomp/recomp_63.cpp ] && echo "$f"; done)" ]; then
  FNV_LIFT_JOBS=$JOBS "$R/venv/bin/python" -B tools/recomp.py --exe "$R/game/FalloutNV.exe" --shards 64
fi
"$R/venv/bin/python" -B tools/gen_import_table.py --exe "$R/game/FalloutNV.exe"
cp -f port/pregen/com_tables.inc port/pregen/d3d9_caps.inc out/recomp/

step "building the aarch64 binary ($JOBS jobs)"
# PGO: profiles/a64gfx.proftext holds execution counts from device play (Strip, casino, porch, a teleport route,
# combat): +2-4% on the Strip and casino over the older porch-only profile, which gave ~8% over no PGO. It is LLVM's
# text format, so any clang/llvm-profdata reads it; file-local functions are keyed by source path, written as @ROOT@.
# If the conversion or clang's check fails, the build goes on without PGO (FNV_NO_PGO=1 forces that).
PGO_ENV=
if [ "${FNV_NO_PGO:-0}" != 1 ] && [ -f "$R/profiles/a64gfx.proftext" ]; then
  PROF="$R/work/a64gfx.profdata"
  mkdir -p "$R/work"
  if sed "s|^@ROOT@/|$(cd "$R" && pwd -P)/|" "$R/profiles/a64gfx.proftext" > "$PROF.txt" &&
     llvm-profdata merge -o "$PROF" "$PROF.txt" &&
     echo 'int main(void){return 0;}' | clang -x c - -c -o /dev/null -fprofile-use="$PROF" 2>/dev/null; then
    PGO_ENV="FNV_PGO=use=$PROF"
    echo "PGO: using profiles/a64gfx.proftext"
  else
    echo "note: could not convert profiles/a64gfx.proftext with this llvm-profdata/clang; building without PGO" >&2
  fi
  rm -f "$PROF.txt"
fi
# -O3: +3.7% in a busy interior, same elsewhere (device A/B, 2026-12-10)
env FNV_JOBS=$JOBS FNV_OPT=-O3 FNV_TARGET=aarch64 FNV_GFX=1 FNV_VARIANT=$VARIANT ${LDF:+FNV_LDFLAGS="$LDF"} $PGO_ENV python3 -B tools/recomp_build_linux.py
cd "$R"
BIN="recomp/out/recomp/linux_aarch64_$VARIANT/fnv_linux"

[ "${FNV_SKIP_DATA:-0}" = 1 ] && { echo "binary: $BIN"; exit 0; }

# ---- 4. texture pack and shrunk archives ----------------------------------------------------------------------------
BSAS=()
for b in "Fallout - Textures.bsa" "Fallout - Textures2.bsa" "Update.bsa" \
         "DeadMoney - Main.bsa" "HonestHearts - Main.bsa" "OldWorldBlues - Main.bsa" "LonesomeRoad - Main.bsa" \
         "GunRunnersArsenal - Main.bsa" "CaravanPack - Main.bsa" "ClassicPack - Main.bsa" "MercenaryPack - Main.bsa" \
         "TribalPack - Main.bsa"; do
  [ -f "$GAME/Data/$b" ] && BSAS+=("$GAME/Data/$b")
done
# Texture streaming: the pack keeps every level up to 1024 px as mip chains (version 2), and the base game's texture
# archives keep only the small levels of the textures the renderer can find a chain for (stream list); the renderer
# streams the rest from the pack into a pool the size of Settings > Display > Texture Size (Small 32 MB by default).
# (work/textures.etc2pack, from builds before 2026-12-17, is the old version-1 pack and is no longer used.)
if [ ! -f work/textures2.etc2pack ] || [ ! -f work/stream-list.txt ]; then
  step "ETC2 texture pack with mip chains (1-10 min, mostly disk reads and writes)"
  OUT="$R/work/texpack-tool" sh recomp/tools/texpack/build.sh
  work/texpack-tool/texpack --out work/textures2.etc2pack.part --skip 0 --max 1024 --keymax 64 \
    --stream-list work/stream-list.txt.part --jobs "$JOBS" "${BSAS[@]}"
  mv work/stream-list.txt.part work/stream-list.txt
  mv work/textures2.etc2pack.part work/textures2.etc2pack
  rm -rf work/mobile_s
fi
if [ ! -f "work/mobile/Fallout - Sound.bsa" ]; then
  step "shrunk sound archive"
  venv/bin/python -B recomp/tools/mobile_archives.py --game "$GAME" --cap 256 --only "Fallout - Sound.bsa" --out work/mobile.part
  rm -rf work/mobile && mv work/mobile.part work/mobile
fi
if [ ! -f "work/mobile_s/Fallout - Textures2.bsa" ]; then
  step "streamed texture archives"
  venv/bin/python -B recomp/tools/mobile_archives.py --game "$GAME" --cap 256 \
    --only "Fallout - Textures.bsa,Fallout - Textures2.bsa" --stream-list work/stream-list.txt --stream-cap 64 \
    --out work/mobile_s.part
  rm -rf work/mobile_s && mv work/mobile_s.part work/mobile_s
fi

# ---- 5. the ports folder --------------------------------------------------------------------------------------------
step "assembling $OUT"
F="$OUT/fnv"
mkdir -p "$F/Data" "$F/docs/My Games/FalloutNV" "$F/docs/FalloutNV"
llvm-objcopy --strip-debug "$BIN" "$F/fnv_a64gfx"
cp -f game/FalloutNV.exe "$GAME/Fallout_default.ini" "$F/"
cp -f scripts/device/play.sh "$F/play.sh"
cp -f "$TD/$TARGET.sh" "$F/target.conf"   # read by play.sh and the ports entry on the device
cp -f "scripts/device/Fallout New Vegas.sh" "$OUT/Fallout New Vegas.sh"
chmod +x "$F/fnv_a64gfx" "$F/play.sh" "$OUT/Fallout New Vegas.sh"
if [ -n "$T_GLIBC" ]; then
  sh "$R/setup/fetch_glibc.sh" "$TC_DIR/aarch64-none-linux-gnu" "$F"
else
  # a target without the bundle must not inherit one from an earlier run's output folder: play.sh would otherwise
  # start the game through it even though the distribution has its own runtime
  rm -rf "$F/glibc"
fi
copy() { cp -f --reflink=auto "$1" "$2"; }
for f in "$GAME"/Data/*; do
  n=$(basename "$f")
  case "$n" in
    Video|*.txt|*.base) ;;                                    # Bink videos unsupported; .base = installer RAR artifacts (GOG)
    "Fallout - Textures.bsa"|"Fallout - Textures2.bsa") copy "work/mobile_s/$n" "$F/Data/$n" ;;
    "Fallout - Sound.bsa") copy "work/mobile/$n" "$F/Data/$n" ;;
    *) if [ -d "$f" ]; then cp -rf --reflink=auto "$f" "$F/Data/"; else copy "$f" "$F/Data/$n"; fi ;;
  esac
done
copy work/textures2.etc2pack "$F/textures.etc2pack"
# the target's starting settings (the game's saved settings and the port's options, as on the tested device): a new
# install starts with them; an installed game keeps its own (--deploy never overwrites docs/, a manual update
# restores the backed-up docs/)
if [ -d "$TD/$TARGET.settings" ]; then
  cp -f "$TD/$TARGET.settings/FalloutPrefs.ini.port" "$TD/$TARGET.settings/port.ini" "$F/docs/My Games/FalloutNV/"
fi
P="$F/docs/FalloutNV/plugins.txt"
if [ ! -f "$P" ]; then
  : > "$P"
  for e in FalloutNV DeadMoney HonestHearts OldWorldBlues LonesomeRoad GunRunnersArsenal \
           CaravanPack ClassicPack MercenaryPack TribalPack; do
    [ -f "$F/Data/$e.esm" ] && printf '%s.esm\r\n' "$e" >> "$P"
  done
fi
step "done"
du -sh --apparent-size "$F" | sed 's/\t.*//; s/^/size: /'
PD=${T_PORTS_DIRS%% *}
if [ -n "$DEPLOY" ]; then
  step "copying to $DEPLOY"
  SSH="ssh -o ConnectTimeout=10"
  if [ -z "$DEPLOY_PATH" ]; then
    DEPLOY_PATH=$($SSH "$DEPLOY" "for d in $T_PORTS_DIRS; do [ -d \"\$d\" ] && { echo \"\$d\"; break; }; done" 2>/dev/null) ||
      die "cannot reach $DEPLOY (is it on, on the same network, with ssh enabled?)"
    [ -n "$DEPLOY_PATH" ] || die "none of the ports folders ($T_PORTS_DIRS) exists on $DEPLOY; pass --deploy-path"
  fi
  echo "into $DEPLOY:$DEPLOY_PATH"
  $SSH "$DEPLOY" "mkdir -p '$DEPLOY_PATH/fnv'" || die "cannot create $DEPLOY_PATH/fnv on $DEPLOY"
  RS="rsync -rt --no-perms --no-o --no-g --partial -e"
  # binary and launcher first (small), then the bulk data; --partial so an interrupted copy resumes
  GLIB=; [ -d "$F/glibc" ] && GLIB="$F/glibc/"
  $RS "$SSH" "$F/fnv_a64gfx" "$F/play.sh" "$F/target.conf" $GLIB "$DEPLOY:$DEPLOY_PATH/fnv/"
  $RS "$SSH" "$OUT/Fallout New Vegas.sh" "$DEPLOY:$DEPLOY_PATH/"
  $RS "$SSH" --ignore-existing "$F/docs" "$DEPLOY:$DEPLOY_PATH/fnv/"   # never overwrites saves or settings
  $RS "$SSH" "$F/Data" "$F/textures.etc2pack" "$F/FalloutNV.exe" "$F/Fallout_default.ini" "$DEPLOY:$DEPLOY_PATH/fnv/"
  $SSH "$DEPLOY" "chmod +x '$DEPLOY_PATH/fnv/fnv_a64gfx' '$DEPLOY_PATH/fnv/play.sh' '$DEPLOY_PATH/Fallout New Vegas.sh' 2>/dev/null; true"
  echo
  echo "Done. On the device, refresh the game list (or restart it) and start \"Fallout New Vegas\" from Ports."
  exit 0
fi
cat <<EOF

Finished ($T_DEVICE_NAME, $T_DISTRO_NAME). Now copy these two items to the SD card yourself, into the ports folder of
the games partition ($PD on the device; the same place as other PortMaster-style ports):

  $OUT/Fallout New Vegas.sh   ->  ports/Fallout New Vegas.sh
  $OUT/fnv/                   ->  ports/fnv/

(or run build.sh again with --deploy USER@HOST to copy them over ssh). Then put the card back in the device, refresh
the game list (or restart it) and start "Fallout New Vegas" from Ports. README.md, "Copy to the SD card", has the
details. Do not share these files: they are made from your copy of the game.
EOF
