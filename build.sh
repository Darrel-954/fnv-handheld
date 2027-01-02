#!/usr/bin/env bash
# Turns YOUR Steam copy of Fallout: New Vegas, Fallout 3 or Skyrim (the 2011 edition) into the files for the handheld, on an x86-64 Linux PC
# (on Windows, build.bat runs this script in WSL). Steps:
#   0. asks which game, then which device and distribution the files are for (setup/targets/<device>-<distro>.sh)
#   1. downloads the tools (Arm GNU toolchain, Steamless, fnv_decomp, etcpak, capstone, Debian arm64 SDL2/GLES libraries)
#   2. New Vegas and Skyrim: remove the Steam DRM wrapper from a copy of FalloutNV.exe / TESV.exe (Steamless, under
#      Wine; natively on Windows/WSL). Fallout 3 (Steam GOTY) has no wrapper: its exe is copied.
#   3. recompiles the exe to C++ and builds the aarch64 binary for that device and distribution
#   4. makes the ETC2 texture pack and the shrunk texture/sound archives; Fallout 3 and Skyrim: a mesh archive with
#      the static meshes simplified (meshoptimizer, about 1/4 of the triangles)
#   5. writes output/: "Fallout New Vegas.sh" and fnv/ (or "Fallout 3.sh" and fo3/, "Skyrim.sh" and skyrim/), which you copy to the ports
#      folder on the SD card yourself (or --deploy copies them over ssh)
#
# usage: ./build.sh [options] ["<game folder>"] [<out folder, default ./output>]
#        Without a folder it looks in your Steam libraries, then asks.
#   --game NAME          fnv (Fallout: New Vegas), fo3 (Fallout 3) or tes5 (Skyrim)   (default: ask; env FNV_BUILD_GAME)
#   --device NAME        device, e.g. rg35xxpro or r36s     (default: ask; env FNV_DEVICE)
#   --distro NAME        distribution, e.g. rocknix or arkos (default: ask; env FNV_DISTRO)
#   --list               list the supported devices and distributions, then exit
#   --deploy USER@HOST   copy the result to the device over ssh (into the first of the profile's ports folders that
#                        exists; --deploy-path DIR overrides it) instead of by hand
# env:   FNV_JOBS (compile jobs; default: cores, limited to one per ~1.5 GB of RAM), FNV_SKIP_DATA=1 (binary only), FNV_NO_PGO=1 (ignore profiles/<game>.proftext),
#        FNV_NO_DECIMATE=1 (Fallout 3 / Skyrim: keep the original mesh archive)
# The game data is the same for every device: building for another device or distribution later only rebuilds the
# binary and rewrites the launcher in the same output folder. All three games can share one output folder.
# Nothing from the game ever leaves your machine (except to your own device with --deploy); everything generated stays
# in git-ignored folders.
set -euo pipefail

R=$(cd "$(dirname "$0")" && pwd)

# ---- options --------------------------------------------------------------------------------------------------------
GID=${FNV_BUILD_GAME:-}; DEV=${FNV_DEVICE:-}; DISTRO=${FNV_DISTRO:-}; DEPLOY=; DEPLOY_PATH=; LIST=0; POS=()
while [ $# -gt 0 ]; do
  case "$1" in
    --game)        GID=${2:?--game needs fnv, fo3 or tes5}; shift 2 ;;
    --device)      DEV=${2:?--device needs a name}; shift 2 ;;
    --distro)      DISTRO=${2:?--distro needs a name}; shift 2 ;;
    --deploy)      DEPLOY=${2:?--deploy needs USER@HOST}; shift 2 ;;
    --deploy-path) DEPLOY_PATH=${2:?--deploy-path needs a folder}; shift 2 ;;
    --list)        LIST=1; shift ;;
    -h|--help)     sed -n '2,31p' "$0"; exit 0 ;;
    --)            shift; POS+=("$@"); break ;;
    -*)            echo "error: unknown option $1 (see --help)" >&2; exit 1 ;;
    *)             POS+=("$1"); shift ;;
  esac
done
set -- "${POS[@]+"${POS[@]}"}"

# ---- 0. game ----------------------------------------------------------------------------------------------------------
pick_game() {   # the first question: which game (unless --game, FNV_BUILD_GAME or the game folder given says it; a
                # non-interactive run without any of them builds New Vegas, as before)
  local a
  if [ -n "$GID" ]; then return; fi
  if [ -n "${1:-}" ] && [ -f "$1/Fallout3.exe" ]; then GID=fo3; return; fi
  if [ -n "${1:-}" ] && [ -f "$1/FalloutNV.exe" ]; then GID=fnv; return; fi
  if [ -n "${1:-}" ] && [ -f "$1/TESV.exe" ]; then GID=tes5; return; fi
  if [ $LIST = 1 ] || [ ! -t 0 ]; then GID=fnv; return; fi
  echo "Which game are you building?"
  echo "  1) Fallout: New Vegas"
  echo "  2) Fallout 3 (Game of the Year Edition)"
  echo "  3) The Elder Scrolls V: Skyrim (the 2011 edition with its three DLC, not Special Edition)"
  while :; do
    read -r -p "Game [1-3]: " a || exit 1
    case "$a" in 1) GID=fnv; return ;; 2) GID=fo3; return ;; 3) GID=tes5; return ;; esac
  done
}
pick_game "${1:-}"
case "$GID" in
  fnv|nv|newvegas|"new vegas") GID=fnv ;;
  fo3|fallout3|"fallout 3") GID=fo3 ;;
  tes5|skyrim|tesv) GID=tes5 ;;
  *) echo "error: unknown game '$GID' (fnv, fo3 or tes5)" >&2; exit 1 ;;
esac
# everything game-specific (the recompiler's FNV_GAME switch selects the hooks, the lifted output and the caches)
if [ $GID = fnv ]; then
  G_NAME="Fallout: New Vegas"; G_FOLDER_NAME="Fallout New Vegas"; G_EXE=FalloutNV.exe; G_ESM=FalloutNV.esm
  G_STEAM_DIRS=("Fallout New Vegas")
  G_DIR=fnv; G_LAUNCHER="Fallout New Vegas.sh"; G_BIN=fnv_a64gfx; G_SCRIPTS=scripts/device
  G_RECOMP=out/recomp; G_GAMEDIR=game; G_WORK=work; G_SETTINGS=settings
  G_DOCS="My Games/FalloutNV"; G_LOCAL=FalloutNV
  G_PLUGINS="FalloutNV DeadMoney HonestHearts OldWorldBlues LonesomeRoad GunRunnersArsenal CaravanPack ClassicPack MercenaryPack TribalPack"
  G_TEXBSAS=("Fallout - Textures.bsa" "Fallout - Textures2.bsa" "Update.bsa" "DeadMoney - Main.bsa" "HonestHearts - Main.bsa"
             "OldWorldBlues - Main.bsa" "LonesomeRoad - Main.bsa" "GunRunnersArsenal - Main.bsa" "CaravanPack - Main.bsa"
             "ClassicPack - Main.bsa" "MercenaryPack - Main.bsa" "TribalPack - Main.bsa")
  G_STREAMED="Fallout - Textures.bsa,Fallout - Textures2.bsa"; G_SOUND="Fallout - Sound.bsa"; G_INI=Fallout_default.ini
  G_MESHES=   # no decimated meshes: no gain on the R36S clone (main-thread bound; docs/levers.md)
elif [ $GID = tes5 ]; then
  # Skyrim: the 2011 edition (TESV.exe 1.9.32.0.8, the final patch) with Dawnguard, Hearthfire and Dragonborn
  G_NAME="The Elder Scrolls V: Skyrim"; G_FOLDER_NAME="Skyrim"; G_EXE=TESV.exe; G_ESM=Skyrim.esm
  G_STEAM_DIRS=("Skyrim")
  G_DIR=skyrim; G_LAUNCHER="Skyrim.sh"; G_BIN=tes5_a64gfx; G_SCRIPTS=scripts/device/tes5
  G_RECOMP=out/recomp_tes5; G_GAMEDIR=game/tes5; G_WORK=work/tes5; G_SETTINGS=tes5.settings
  G_DOCS="My Games/Skyrim"; G_LOCAL=Skyrim
  G_PLUGINS="Skyrim Update Dawnguard HearthFires Dragonborn"
  # the pack takes the textures of these archives; Skyrim - Textures and the DLC archives are cut to their small levels
  # (installed as "Skyrim - Textures_s.bsa", named in the archive list by play.sh; the DLC archives keep their names:
  # the game loads them by plugin name)
  G_TEXBSAS=("Skyrim - Textures.bsa" "Skyrim - Interface.bsa" "Skyrim - Misc.bsa" "Update.bsa" "Dawnguard.bsa"
             "HearthFires.bsa" "Dragonborn.bsa")
  G_STREAMED="Skyrim - Textures.bsa,Dawnguard.bsa,HearthFires.bsa,Dragonborn.bsa"; G_SOUND=; G_INI=Skyrim_default.ini
  G_MESHES="Skyrim - Meshes.bsa"   # decimated: H700 +11.9% (Save 47, Vulkan)
else
  G_NAME="Fallout 3"; G_FOLDER_NAME="Fallout 3"; G_EXE=Fallout3.exe; G_ESM=Fallout3.esm
  G_STEAM_DIRS=("Fallout 3 goty" "Fallout 3")
  G_DIR=fo3; G_LAUNCHER="Fallout 3.sh"; G_BIN=fo3_a64gfx; G_SCRIPTS=scripts/device/fo3
  G_RECOMP=out/recomp_fo3; G_GAMEDIR=game/fo3; G_WORK=work/fo3; G_SETTINGS=fo3.settings
  G_DOCS="My Games/Fallout3"; G_LOCAL=Fallout3
  G_PLUGINS="Fallout3 Anchorage ThePitt BrokenSteel PointLookout Zeta"   # the official load order
  G_TEXBSAS=("Fallout - Textures.bsa" "Anchorage - Main.bsa" "ThePitt - Main.bsa" "BrokenSteel - Main.bsa"
             "PointLookout - Main.bsa" "Zeta - Main.bsa")
  G_STREAMED="Fallout - Textures.bsa"; G_SOUND=; G_INI=Fallout_default.ini   # the sound archive is copied unchanged (as tested)
  G_MESHES="Fallout - Meshes.bsa"   # decimated: R36S clone +3.3..4.7%
fi
[ $LIST = 1 ] || echo "game: $G_NAME"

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
  local root lib d
  for root in "$HOME/.local/share/Steam" "$HOME/.steam/steam" "$HOME/.var/app/com.valvesoftware.Steam/.local/share/Steam"; do
    [ -f "$root/steamapps/libraryfolders.vdf" ] || continue
    while IFS= read -r lib; do
      for d in "${G_STEAM_DIRS[@]}"; do
        if [ -f "$lib/steamapps/common/$d/$G_EXE" ]; then
          echo "$lib/steamapps/common/$d"; return 0
        fi
      done
    done < <(echo "$root"; sed -n 's/^[[:space:]]*"path"[[:space:]]*"\(.*\)"[[:space:]]*$/\1/p' "$root/steamapps/libraryfolders.vdf")
  done
  return 0
}

GAME=${1:-}
if [ -z "$GAME" ]; then
  FOUND=$(find_game)
  [ -t 0 ] || GAME=$FOUND
  if [ -z "$GAME" ] && [ -t 0 ]; then
    echo "Where is $G_NAME installed? (Steam: right-click the game > Manage > Browse local files)"
    [ -n "$FOUND" ] && echo "Found: $FOUND  (press Enter to use it)"
    read -r -p "$G_FOLDER_NAME folder: " GAME || true
    GAME=${GAME:-$FOUND}
    GAME=${GAME%\"}; GAME=${GAME#\"}; GAME=${GAME%\'}; GAME=${GAME#\'}   # pasted with quotes
  fi
fi
[ -n "$GAME" ] || { echo "usage: ./build.sh [--game fnv|fo3|tes5] \"<game folder>\" [out folder]" >&2; exit 1; }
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
FO3_EXE_SHA=c3f97c2255fa041a851c17cf372d69aaadd8694e2dc4230ba556001bbfbd2f3e    # Steam Fallout3.exe (GOTY, the 2021 build; no DRM wrapper)
STEAM_EXE_SHA=3a87f92f011e5dc9179ddf733cf08be2b39ea6e5b7a8a9e3a9a72dafcc1b104d     # Steam FalloutNV.exe 1.4.0.525
UNPACKED_EXE_SHA=84503f801595d4413b7ea0770e9aa372afdb8b02538448bbba050914d889869f  # the same after Steamless
GOG_EXE_SHA=89e7020487e80f20ddc92ea641c4433b2c6839a82f45a076e414d167d11dd0fe  # GOG FalloutNV.exe 1.4.0.525 (already unpacked; .text identical to the Steamless output except 16 padding bytes)
TES5_STEAM_SHA=69362f77bc56bf17570a33106d020b6c67fd8f32a294b82f8b687b9cf71efc72      # Steam TESV.exe 1.9.32.0.8 (SteamStub 2.1)
TES5_UNPACKED_SHA=124306c7ea4aa8c655e8d9b7b093ea30afa579e40ac0c56dee579a978f87899f   # the same after Steamless
TC_URL=https://developer.arm.com/-/media/Files/downloads/gnu/15.2.rel1/binrel/arm-gnu-toolchain-15.2.rel1-x86_64-aarch64-none-linux-gnu.tar.xz
TC_DIR=toolchains/arm-gnu-toolchain-15.2.rel1-x86_64-aarch64-none-linux-gnu
STEAMLESS_URL=https://github.com/atom0s/Steamless/releases/download/v3.1.0.5/Steamless.v3.1.0.5.-.by.atom0s.zip
DECOMP_URL=https://github.com/momusdigital/fnv_decomp
DECOMP_REV=2b07cb3
ETCPAK_URL=https://github.com/wolfpld/etcpak
ETCPAK_REV=3d716e1550023dc5ff8b602636af8b76584e0b66
MESHOPT_URL=https://github.com/zeux/meshoptimizer   # MIT; the mesh decimator (and the renderer's opt-in FNV_DECIMATE)
MESHOPT_REV=67a14bf4845963b35b67f857234ab3baf62260d9
CAPSTONE=capstone==5.0.9
VKHEADERS_URL=https://github.com/KhronosGroup/Vulkan-Headers
VKHEADERS_REV=v1.3.276

STEP_N=0
STEP_TOTAL=6; [ -n "$G_MESHES" ] && [ "${FNV_NO_DECIMATE:-0}" != 1 ] && STEP_TOTAL=7   # + the simplified mesh archive
step() { STEP_N=$((STEP_N + 1)); printf '\n==> [%d/%d] %s\n' "$STEP_N" "$STEP_TOTAL" "$*"; }
# run_heartbeat <label> <cmd...>: run a command that may print nothing for minutes, reporting elapsed time
# every 30 s so a first build does not look hung. Fails if the command fails.
run_heartbeat() { local label=$1; shift; "$@" & local pid=$! t=0; while kill -0 $pid 2>/dev/null; do sleep 15; kill -0 $pid 2>/dev/null || break; t=$((t + 15)); [ $((t % 30)) -eq 0 ] && printf '    ... still working on %s (%ds)\n' "$label" "$t"; done; wait $pid; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

# ---- 0. checks ------------------------------------------------------------------------------------------------------
missing=
TOOLS="clang clang++ ld.lld llvm-objcopy llvm-nm python3 git curl unzip xz tar sha256sum"
[ $IN_WSL = 1 ] || TOOLS="$TOOLS wine"                                  # WSL runs Steamless on Windows itself
for t in $TOOLS; do
  command -v $t >/dev/null || missing="$missing $t"
done
[ -z "$missing" ] || die "missing tools:$missing (see README.md, Requirements)"
echo '#include <zlib.h>' | clang -E -x c - >/dev/null 2>&1 || die "zlib headers missing (zlib1g-dev / zlib)"
python3 -c 'import venv' 2>/dev/null || die "python3 venv module missing (python3-venv)"
# the Windows import libraries (mingw-w64, 32-bit): step 3 reads every imported function's argument size from them
# (recomp/tools/gen_import_table.py; issue #6: without them it stops with "no argument size for: ..."). Fedora keeps
# them under sys-root/mingw/lib.
if [ -z "${FNV_MINGW_LIB:-}" ]; then
  for d in /usr/i686-w64-mingw32/lib /usr/i686-w64-mingw32/sys-root/mingw/lib; do
    [ -f "$d/libkernel32.a" ] && { export FNV_MINGW_LIB=$d; break; }
  done
fi
[ -f "${FNV_MINGW_LIB:-/usr/i686-w64-mingw32/lib}/libkernel32.a" ] ||
  die "the 32-bit mingw-w64 import libraries are missing (libkernel32.a): install mingw-w64-crt (Arch), gcc-mingw-w64-i686 (Debian/Ubuntu) or mingw32-crt (Fedora)"
[ "$(uname -m)" = x86_64 ] || die "the build machine must be x86-64 Linux"
[ -f "$GAME/$G_EXE" ] && [ -f "$GAME/Data/$G_ESM" ] || die "$GAME is not a $G_NAME folder (no $G_EXE and Data/$G_ESM)"

cd "$R"
mkdir -p dl toolchains "$G_GAMEDIR" "$G_WORK"

# ---- 1. tools -------------------------------------------------------------------------------------------------------
step "tools"
if [ ! -x "$TC_DIR/bin/aarch64-none-linux-gnu-g++" ]; then
  echo "Arm GNU toolchain 15.2 (aarch64)"
  curl -fL --progress-bar -o dl/armtc-aarch64.tar.xz "$TC_URL"
  run_heartbeat "extracting the Arm toolchain" tar -xf dl/armtc-aarch64.tar.xz -C toolchains
fi
if [ ! -d fnv_decomp/.git ]; then echo "cloning fnv_decomp"; git clone "$DECOMP_URL" fnv_decomp; fi
git -C fnv_decomp checkout -q "$DECOMP_REV"
if [ ! -d dl/etcpak/.git ]; then echo "cloning etcpak"; git clone "$ETCPAK_URL" dl/etcpak; fi
git -C dl/etcpak checkout -q "$ETCPAK_REV"
if [ ! -d dl/meshoptimizer/.git ]; then echo "cloning meshoptimizer"; git clone -q "$MESHOPT_URL" dl/meshoptimizer; fi
git -C dl/meshoptimizer checkout -q "$MESHOPT_REV"
if [ ! -f dl/steamless/Steamless.CLI.exe ]; then
  curl -fL --progress-bar -o dl/steamless.zip "$STEAMLESS_URL"
  rm -rf dl/steamless && mkdir -p dl/steamless && unzip -q dl/steamless.zip -d dl/steamless
fi
[ -x venv/bin/python ] || python3 -m venv venv
venv/bin/python -c 'import capstone' 2>/dev/null || { echo 'installing capstone'; venv/bin/pip install "$CAPSTONE"; }
[ -f sysroot-aarch64-panfrost/lib/libSDL2-2.0.so.0 ] || run_heartbeat "fetching the Panfrost sysroot" python3 -I setup/fetch_sysroot.py sysroot-aarch64-panfrost
# Vulkan renderer: Khronos headers, and glslang + SPIRV-Tools (static, Debian arm64) for its run-time shader compiler
if [ ! -d dl/Vulkan-Headers/.git ]; then echo "cloning Vulkan-Headers"; git clone "$VKHEADERS_URL" dl/Vulkan-Headers; fi
git -C dl/Vulkan-Headers checkout -q "$VKHEADERS_REV"
[ -f sysroot-aarch64-vk/lib/libglslang.a ] || run_heartbeat "fetching the Vulkan sysroot" python3 -I recomp/tools/fetch_vk_sysroot.py sysroot-aarch64-vk

# ---- 2. the exe without the Steam wrapper ---------------------------------------------------------------------------
step "$G_EXE"
run_steamless() {   # run_steamless <exe under $R>: Steamless writes <exe>.unpacked.exe next to it (or nothing on failure)
  local in=$1 base
  base=$(basename "$in")
  if [ $IN_WSL = 1 ]; then
    # Windows runs Steamless (.NET Framework 4, part of Windows) from its temp folder: .NET does not load plugins from
    # the \\wsl$ network path the Linux files would have
    local WT SL
    WT=${FNV_WINTMP:-$(cd /mnt/c 2>/dev/null; cmd.exe /c 'echo %TEMP%' 2>/dev/null | tr -d '\r')}
    [ -n "$WT" ] || die "cannot find the Windows temp folder (is WSL interop enabled?)"
    SL="$(wslpath -a "$WT")/fnv-steamless"
    rm -rf "$SL" && mkdir -p "$SL" && cp -r dl/steamless/. "$SL/" && cp "$in" "$SL/" && chmod +x "$SL/Steamless.CLI.exe"
    ( cd "$SL" && cp -f Plugins/Steamless.API.dll Plugins/SharpDisasm.dll . 2>/dev/null || true
      echo "running Steamless on Windows"
      ./Steamless.CLI.exe "$(wslpath -w "$SL/$base")" ) || true
    [ -f "$SL/$base.unpacked.exe" ] && mv "$SL/$base.unpacked.exe" "$in.unpacked.exe"
    rm -rf "$SL"
  else
    ( cd dl/steamless && cp -f Plugins/Steamless.API.dll Plugins/SharpDisasm.dll . 2>/dev/null || true
      export WINEPREFIX="$R/wineprefix" WINEDEBUG=-all
      echo "running Steamless under Wine (a first run creates the Wine prefix; accept the Wine Mono install if asked)"
      wine Steamless.CLI.exe "$(winepath -w "$R/$in" 2>/dev/null)" ) || true
  fi
}
if [ $GID = tes5 ]; then
  # Skyrim: the Steam TESV.exe 1.9.32.0.8 (the final patch of the 2011 edition) carries SteamStub; the port's hooks are
  # at that build's addresses, so another exe (Special Edition, an older patch, a modified exe) would not work
  TEXE=$G_GAMEDIR/TESV.exe
  if [ ! -f "$TEXE" ] || [ "$(sha256sum < "$TEXE" | cut -d' ' -f1)" != $TES5_UNPACKED_SHA ]; then
    SSHA=$(sha256sum < "$GAME/TESV.exe" | cut -d' ' -f1)
    if [ "$SSHA" != $TES5_STEAM_SHA ]; then
      echo "error: $GAME/TESV.exe hashes to $SSHA," >&2
      echo "       not the supported Steam Skyrim 1.9.32.0.8 exe ($TES5_STEAM_SHA)." >&2
      echo "       In Steam: right-click Skyrim > Properties > Installed Files > Verify integrity, then build again." >&2
      [ "${FNV_ANY_EXE:-0}" = 1 ] || exit 1
      echo "       FNV_ANY_EXE=1: continuing anyway (expect crashes)" >&2
    fi
    cp -f "$GAME/TESV.exe" "$G_GAMEDIR/TESV.steam.exe"
    rm -f "$G_GAMEDIR/TESV.steam.exe.unpacked.exe"
    run_steamless "$G_GAMEDIR/TESV.steam.exe"
    [ -f "$G_GAMEDIR/TESV.steam.exe.unpacked.exe" ] || die "Steamless could not unpack TESV.exe"
    mv -f "$G_GAMEDIR/TESV.steam.exe.unpacked.exe" "$TEXE"
    TSHA=$(sha256sum < "$TEXE" | cut -d' ' -f1)
    [ "$TSHA" = $TES5_UNPACKED_SHA ] ||
      echo "warning: the unpacked TESV.exe hashes to $TSHA, not the pinned $TES5_UNPACKED_SHA (a different Steamless build?); continuing" >&2
  fi
elif [ $GID = fo3 ]; then
  # Fallout 3 (Steam GOTY, the 2021 build) has no Steam DRM wrapper: the exe is used as it is. The port's hooks are at
  # that build's addresses, so another Fallout3.exe (an older patch, a modified or cracked exe) would not work.
  FSHA=$(sha256sum < "$GAME/Fallout3.exe" | cut -d' ' -f1)
  if [ "$FSHA" != $FO3_EXE_SHA ]; then
    echo "error: $GAME/Fallout3.exe hashes to $FSHA," >&2
    echo "       not the supported Steam Game of the Year Edition exe ($FO3_EXE_SHA)." >&2
    echo "       In Steam: right-click Fallout 3 > Properties > Installed Files > Verify integrity, then build again." >&2
    [ "${FNV_ANY_EXE:-0}" = 1 ] || exit 1
    echo "       FNV_ANY_EXE=1: continuing anyway (expect crashes)" >&2
  fi
  cmp -s "$GAME/Fallout3.exe" "$G_GAMEDIR/Fallout3.exe" 2>/dev/null || cp -f "$GAME/Fallout3.exe" "$G_GAMEDIR/Fallout3.exe"
else
GEXE=game/FalloutNV.exe
GSHA=""; [ -f "$GEXE" ] && GSHA=$(sha256sum < "$GEXE" | cut -d' ' -f1)
OLDGSHA=$GSHA   # if the exe is replaced below, the lift cache (keyed by address only) must go with it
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
# Entry-point gate, unconditional (a cached game/FalloutNV.exe whose hash was remembered in .sha must not skip it):
# Steamless may have produced nothing, or a byte-shifted unpack, and lifting that disassembles garbage and fails
# much later with hundreds of undefined f_<addr> symbols at link time. Every unpacked 1.4.0.525 exe (Steamless or
# GOG) enters at 0xecc4db; a SteamStub-packed or shifted exe enters elsewhere.
ENTRY=$(python3 - "$GEXE" <<'PY'
import struct, sys
d = open(sys.argv[1], 'rb').read()
pe = struct.unpack_from('<I', d, 0x3c)[0]
rva = struct.unpack_from('<I', d, pe + 24 + 0x10)[0]
base = struct.unpack_from('<I', d, pe + 24 + 0x1c)[0]
print(hex(base + rva))
PY
)
[ "$ENTRY" = "0xecc4db" ] || die "game/FalloutNV.exe entry point is $ENTRY, not 0xecc4db: the exe is still SteamStub-packed or byte-shifted (Steamless produced no usable output). Delete the game/ folder and re-run; verify the game files in Steam first."
# The lift cache is keyed by address only: a poisoned lift of a bad exe survives an exe fix until it is cleared.
[ -n "$OLDGSHA" ] && [ "$GSHA" != "$OLDGSHA" ] && rm -rf recomp/out/cache
fi
echo "ok: $G_GAMEDIR/$G_EXE"

# ---- 3. recompile and build -----------------------------------------------------------------------------------------
step "recompiling $G_EXE to C++ (1-5 min)"
cd "$R/recomp"
export FNV_DECOMP="$R/fnv_decomp"
export FNV_GAME=$GID   # the recompiler's game switch (hooks, lifted output folder, caches)
EXE="$R/$G_GAMEDIR/$G_EXE"
mkdir -p "$G_RECOMP"
# lift again when the exe, the lifter or its hook/fix-up lists changed (a new hook renames the lifted body: stale
# sources then fail to link with a duplicate symbol)
LAST="$G_RECOMP/recomp_63.cpp"
if [ ! -f "$LAST" ] || [ "$LAST" -ot "$EXE" ] ||
   [ -n "$(find tools/recomp.py tools/lift_stubs.py tools/x87_static.py tools/game.py port/recomp -maxdepth 1 -name '*.py' -o -maxdepth 1 -name '*.txt' 2>/dev/null | while read f; do [ "$f" -nt "$LAST" ] && echo "$f"; done)" ]; then
  FNV_LIFT_JOBS=$JOBS "$R/venv/bin/python" -B tools/recomp.py --exe "$EXE" --shards 64
fi
"$R/venv/bin/python" -B tools/gen_import_table.py --exe "$EXE"
cp -f port/pregen/com_tables.inc port/pregen/d3d9_caps.inc "$G_RECOMP/"
# pal_com.cpp / pal_d3d9.cpp include them from out/recomp/ (New Vegas's folder), so a clean Fallout 3 or Skyrim build
# needs them there too (issue #5, item 7); they are the same for every game
mkdir -p out/recomp && cp -f port/pregen/com_tables.inc port/pregen/d3d9_caps.inc out/recomp/

step "building the aarch64 binary ($JOBS jobs)"
# PGO: profiles/a64gfx.proftext holds execution counts from device play (Strip, casino, porch, a teleport route,
# combat): +2-4% on the Strip and casino over the older porch-only profile, which gave ~8% over no PGO. It is LLVM's
# text format, so any clang/llvm-profdata reads it; file-local functions are keyed by source path, written as @ROOT@.
# If the conversion or clang's check fails, the build goes on without PGO (FNV_NO_PGO=1 forces that).
# Skyrim: profiles/tes5.proftext, from Skyrim play on the RG35XX Pro (+7.6% outdoors, +10% in an inn, 2026-12-23).
# Fallout 3: profiles/fo3.proftext, from teleport-route play (base game + DLC) on the RG35XX Pro (GLES) and an R36S
# (Vulkan): +6.5% on the RG35XX Pro, +12% on the R36S (CPU-bound save, 2026-12-30).
PGO_ENV=; OPT=-O3
# (Fallout 3 and Skyrim at -O2, as tested on the devices)
[ $GID != fnv ] && OPT=-O2
PNAME=; [ $GID = fnv ] && PNAME=a64gfx; [ $GID = fo3 ] && PNAME=fo3; [ $GID = tes5 ] && PNAME=tes5
if [ -n "$PNAME" ] && [ "${FNV_NO_PGO:-0}" != 1 ] && [ -f "$R/profiles/$PNAME.proftext" ]; then
  PROF="$R/work/$PNAME.profdata"
  mkdir -p "$R/work"
  if sed "s|^@ROOT@/|$(cd "$R" && pwd -P)/|" "$R/profiles/$PNAME.proftext" > "$PROF.txt" &&
     llvm-profdata merge -o "$PROF" "$PROF.txt" &&
     echo 'int main(void){return 0;}' | clang -x c - -c -o /dev/null -fprofile-use="$PROF" 2>/dev/null; then
    PGO_ENV="FNV_PGO=use=$PROF"
    echo "PGO: using profiles/$PNAME.proftext"
  else
    echo "note: could not convert profiles/$PNAME.proftext with this llvm-profdata/clang; building without PGO" >&2
  fi
  rm -f "$PROF.txt"
fi
# New Vegas -O3: +3.7% in a busy interior, same elsewhere (device A/B, 2026-12-10)
# (PGO_ENV quoted: the repo path may contain spaces, issue #5)
env FNV_JOBS=$JOBS FNV_OPT=$OPT FNV_TARGET=aarch64 FNV_GFX=1 FNV_VARIANT=$VARIANT ${LDF:+FNV_LDFLAGS="$LDF"} ${PGO_ENV:+"$PGO_ENV"} python3 -B tools/recomp_build_linux.py
cd "$R"
BIN="recomp/$G_RECOMP/linux_aarch64_$VARIANT/fnv_linux"

[ "${FNV_SKIP_DATA:-0}" = 1 ] && { echo "binary: $BIN"; exit 0; }

# ---- 4. texture pack and shrunk archives ----------------------------------------------------------------------------
BSAS=()
for b in "${G_TEXBSAS[@]}"; do
  [ -f "$GAME/Data/$b" ] && BSAS+=("$GAME/Data/$b")
done
W=$G_WORK   # this game's generated data (work/ for New Vegas, work/fo3/ for Fallout 3)
# Texture streaming: the pack keeps every level up to 1024 px as mip chains (version 2), and the base game's texture
# archives keep only the small levels of the textures the renderer can find a chain for (stream list); the renderer
# streams the rest from the pack into a pool the size of Settings > Display > Texture Size (Small 32 MB by default).
# (work/textures.etc2pack, from builds before 2026-12-17, is the old version-1 pack and is no longer used.)
if [ ! -f "$W/textures2.etc2pack" ] || [ ! -f "$W/stream-list.txt" ]; then
  step "ETC2 texture pack with mip chains (1-10 min, mostly disk reads and writes)"
  OUT="$R/work/texpack-tool" sh recomp/tools/texpack/build.sh
  work/texpack-tool/texpack --out "$W/textures2.etc2pack.part" --skip 0 --max 1024 --keymax 64 \
    --stream-list "$W/stream-list.txt.part" --jobs "$JOBS" "${BSAS[@]}"
  mv "$W/stream-list.txt.part" "$W/stream-list.txt"
  mv "$W/textures2.etc2pack.part" "$W/textures2.etc2pack"
  rm -rf "$W/mobile_s"
fi
if [ -n "$G_SOUND" ] && [ ! -f "$W/mobile/$G_SOUND" ]; then
  step "shrunk sound archive"
  venv/bin/python -B recomp/tools/mobile_archives.py --game "$GAME" --cap 256 --only "$G_SOUND" --out "$W/mobile.part"
  rm -rf "$W/mobile" && mv "$W/mobile.part" "$W/mobile"
fi
# Skyrim's made before 2027-01-02 streamed the book/note textures (every book's text a smudge): remade once (marker .books)
if [ ! -f "$W/mobile_s/${G_STREAMED##*,}" ] || { [ "$GID" = tes5 ] && [ ! -f "$W/mobile_s/.books" ]; }; then
  step "streamed texture archives"
  venv/bin/python -B recomp/tools/mobile_archives.py --game "$GAME" --cap 256 \
    --only "$G_STREAMED" --stream-list "$W/stream-list.txt" --stream-cap 64 \
    --out "$W/mobile_s.part"
  [ "$GID" = tes5 ] && : > "$W/mobile_s.part/.books"
  rm -rf "$W/mobile_s" && mv "$W/mobile_s.part" "$W/mobile_s"
fi

# Fallout 3 / Skyrim: the mesh archive with its static meshes simplified (recomp/tools/nifdec: every unskinned
# NiTriShape to ~1/4 of its triangles within 1% of the mesh size, open edges kept; skinned, morphed and particle meshes
# unchanged). Installed under the original name. Made once (work/.../meshes_d/); FNV_NO_DECIMATE=1 keeps the original.
MESHES_D=
if [ -n "$G_MESHES" ] && [ "${FNV_NO_DECIMATE:-0}" != 1 ] && [ -f "$GAME/Data/$G_MESHES" ]; then
  MESHES_D="$W/meshes_d/$G_MESHES"
  if [ ! -f "$MESHES_D" ] || [ ! -f "$W/meshes_d/.v2" ]; then
    step "simplified mesh archive (1-10 min)"
    mkdir -p "$W/meshes_d" work/meshopt
    [ -f work/meshopt/libmeshopt.so ] || clang++ -O2 -shared -fPIC -o work/meshopt/libmeshopt.so dl/meshoptimizer/src/*.cpp
    rm -f "$W/meshes_d/.v1" "$W/meshes_d/.v2"
    KS=0; [ $GID = tes5 ] && KS=1   # Skyrim: its few old-format strip meshes stay as they are (as tested)
    if FNV_MESHOPT_LIB="$R/work/meshopt/libmeshopt.so" FNV_JOBS=$JOBS FNV_NIFDEC_KEEP_STRIPS=$KS \
         python3 -I recomp/tools/nifdec/nifdec_bsa.py "$GAME/Data/$G_MESHES" "$MESHES_D"; then
      : > "$W/meshes_d/.v2"
    else
      echo "warning: the simplified mesh archive was not made; the original is used" >&2
      rm -f "$MESHES_D"; MESHES_D=
    fi
  fi
fi

# ---- 5. the ports folder --------------------------------------------------------------------------------------------
step "assembling $OUT"
F="$OUT/$G_DIR"
mkdir -p "$F/Data" "$F/docs/$G_DOCS" "$F/docs/$G_LOCAL"
llvm-objcopy --strip-debug "$BIN" "$F/$G_BIN"
cp -f "$G_GAMEDIR/$G_EXE" "$GAME/$G_INI" "$F/"
cp -f "$G_SCRIPTS/play.sh" "$F/play.sh"
# shader warm-up lists (the game's shader hashes and pipeline states found by a tour of every cell plus every item;
# no game data): the GLES renderer links glprograms.txt's programs and the Vulkan renderer builds vkpipelines.txt's
# pipelines ahead of time instead of mid-play
for L in glprograms vkpipelines; do
  rm -f "$F/$L.txt"; [ -f "$R/profiles/$GID.$L.txt" ] && cp -f "$R/profiles/$GID.$L.txt" "$F/$L.txt"
done
cp -f "$TD/$TARGET.sh" "$F/target.conf"   # read by play.sh and the ports entry on the device
cp -f "$G_SCRIPTS/$G_LAUNCHER" "$OUT/$G_LAUNCHER"
chmod +x "$F/$G_BIN" "$F/play.sh" "$OUT/$G_LAUNCHER"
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
  if [ $GID = tes5 ] && [ "$n" = "Skyrim - Textures.bsa" ]; then
    copy "$W/mobile_s/$n" "$F/Data/Skyrim - Textures_s.bsa"              # named in the archive list by play.sh
    rm -f "$F/Data/$n"
  elif [ -f "$W/mobile_s/$n" ]; then copy "$W/mobile_s/$n" "$F/Data/$n"       # streamed texture archives (same names)
  elif [ -n "$MESHES_D" ] && [ "$n" = "$G_MESHES" ]; then copy "$MESHES_D" "$F/Data/$n"   # simplified meshes (same name)
  elif [ -n "$G_SOUND" ] && [ "$n" = "$G_SOUND" ]; then copy "$W/mobile/$n" "$F/Data/$n"
  else
    case "$n" in
      Video|*.txt|*.base) ;;                                  # Bink videos unsupported; .base = installer RAR artifacts (GOG)
      *) if [ -d "$f" ]; then cp -rf --reflink=auto "$f" "$F/Data/"; else copy "$f" "$F/Data/$n"; fi ;;
    esac
  fi
done
copy "$W/textures2.etc2pack" "$F/textures.etc2pack"
if [ $GID = tes5 ]; then
  # the port's Display options (Resolution, Interface Size, FPS Limit, FPS Counter, Draw Distance, Renderer, Extra Worker
  # Thread) added to the Journal movie from your Interface archive: Data/Interface/quest_journal.swf, loaded ahead of the
  # archived one; made again on every build (setup/update.sh included), so an update brings new entries
  mkdir -p "$F/Data/Interface"
  python3 -I scripts/tes5/patch_journal.py "$GAME/Data/Skyrim - Interface.bsa" "$F/Data/Interface/quest_journal.swf"
  # performance ESPs shipped with the port (mods/tes5: reference-only plugins -- form-ID records and texture path
  # strings, no embedded game assets): declutter/performance overrides measured on the R36S clone (~13.6 -> ~19 fps
  # in Dragonsreach). Installed into Data/ and enabled in plugins.txt below, in the tested load order.
  for e in mods/tes5/*.esp; do [ -f "$e" ] && cp -f --reflink=auto "$e" "$F/Data/"; done
  # skips the cart ride to Helgen on a new game (issue #4: the carts no longer drive through the town, where they
  # overturned): Data/Skip_Intro_Ride.esp + Data/Scripts/FNVSkipRideScript.pex, made from your Skyrim.esm on every
  # build (scripts/tes5/skip_ride.py: the repo holds only code and form IDs). Enabled in plugins.txt below, before
  # the performance ESPs. A failure only skips the plugin (the full ride stays).
  # the performance plugins were made against Skyrim.esm only: where a DLC also changes a record (Hearthfire's house plot
  # locations, Dawnguard/Dragonborn cell locations, water, regions), the merged plugin put back the old version (with
  # Live Another Life, Windstad Manor got built at Lakeview). Performance_DLC_Fix.esp, made from your masters on every
  # build (scripts/tes5/forward_dlc.py), holds those records with the DLC's changes back and the plugins' edits kept;
  # enabled right after Merged_Performance.esp below. A failure only skips it.
  # fewer town guards: Fewer_Guards.esp, made from your masters on every build (scripts/tes5/thin_guards.py), keeps a
  # third of the guards in each town and every guard a quest, scene, script or jail needs; the rest start disabled
  # (nothing deleted). Master-flagged, enabled between Merged_Performance.esp and Performance_DLC_Fix.esp, which is
  # made with it so the DLC's changes to the town cells it copies come back. A failure only skips it.
  rm -f "$F/Data/Fewer_Guards.esp"
  python3 -I scripts/tes5/thin_guards.py --master "$GAME/Data" "$F/Data/Fewer_Guards.esp" mods/tes5/Merged_Performance.esp \
    > /dev/null || { echo "warning: Fewer_Guards.esp not made; all guards stay" >&2; rm -f "$F/Data/Fewer_Guards.esp"; }
  # fewer critter spawners: Fewer_Critters.esp (scripts/tes5/thin_critters.py, from your masters on every build) keeps a
  # third of the butterfly / moth / dragonfly / firefly / bee / fish spawners in each area, spread out, and every one
  # Hearthfire, a quest or a script uses; the rest start disabled (each loaded spawner runs a script loop; RG35XX Pro
  # +10-12% fps at spots with many). Loaded like Fewer_Guards.esp, after it. A failure only skips it.
  rm -f "$F/Data/Fewer_Critters.esp"
  python3 -I scripts/tes5/thin_critters.py --master "$GAME/Data" "$F/Data/Fewer_Critters.esp" mods/tes5/Merged_Performance.esp \
    > /dev/null || { echo "warning: Fewer_Critters.esp not made; all critters stay" >&2; rm -f "$F/Data/Fewer_Critters.esp"; }
  FWD=(mods/tes5/Merged_Performance.esp); [ -f "$F/Data/Fewer_Guards.esp" ] && FWD+=("$F/Data/Fewer_Guards.esp")
  [ -f "$F/Data/Fewer_Critters.esp" ] && FWD+=("$F/Data/Fewer_Critters.esp")
  python3 -I scripts/tes5/forward_dlc.py "$GAME/Data" "$F/Data/Performance_DLC_Fix.esp" "${FWD[@]}" ||
    { echo "warning: Performance_DLC_Fix.esp not made" >&2; rm -f "$F/Data/Performance_DLC_Fix.esp"; }
  python3 -I scripts/tes5/skip_ride.py "$GAME/Data" "$F/Data" ||
    { echo "warning: Skip_Intro_Ride.esp not made; a new game keeps the full cart ride" >&2
      rm -f "$F/Data/Skip_Intro_Ride.esp" "$F/Data/Scripts/FNVSkipRideScript.pex"; }
fi
# the target's starting settings (the game's saved settings and the port's options, as on the tested device): a new
# install starts with them; an installed game keeps its own (--deploy never overwrites docs/, a manual update
# restores the backed-up docs/)
# (New Vegas: setup/targets/<target>.settings/; Fallout 3: <target>.fo3.settings/, Skyrim: <target>.tes5.settings/,
# port.ini only so far; Skyrim's INI files come from Skyrim_default.ini and the port's low preset on the first start)
if [ -d "$TD/$TARGET.$G_SETTINGS" ]; then
  for s in FalloutPrefs.ini.port port.ini; do
    [ -f "$TD/$TARGET.$G_SETTINGS/$s" ] && cp -f "$TD/$TARGET.$G_SETTINGS/$s" "$F/docs/$G_DOCS/"
  done
fi
P="$F/docs/$G_LOCAL/plugins.txt"
# the shipped performance ESPs, merged into one (mods/tes5/README.md; the 24 separate ones are copied but not enabled)
TES5_ESPS=("Merged_Performance")
# Alternate Start - Live Another Life (Arthmoor; not part of this repository: its license forbids redistributing it): when
# you have installed it into your own Skyrim's Data folder, it is copied with the rest and enabled last. Its vanilla
# start then still gets Skip_Intro_Ride's skip. It needs all three DLC listed before it (they are, as above).
LAL="Alternate Start - Live Another Life"
if [ ! -f "$P" ]; then
  : > "$P"
  for e in $G_PLUGINS; do
    [ -f "$F/Data/$e.esm" ] && printf '%s.esm\r\n' "$e" >> "$P"
  done
  if [ $GID = tes5 ]; then
    if [ -f "$F/Data/Skip_Intro_Ride.esp" ]; then
      printf 'Skip_Intro_Ride.esp\r\n' >> "$P"; : > "$F/docs/$G_LOCAL/.skip-ride-v1"
    fi
    for e in "${TES5_ESPS[@]}"; do
      [ -f "$F/Data/$e.esp" ] && printf '%s.esp\r\n' "$e" >> "$P"
    done
    if [ -f "$F/Data/Fewer_Guards.esp" ] && [ -f "$F/Data/Merged_Performance.esp" ]; then
      printf 'Fewer_Guards.esp\r\n' >> "$P"; : > "$F/docs/$G_LOCAL/.guards-v1"
    fi
    if [ -f "$F/Data/Fewer_Critters.esp" ] && [ -f "$F/Data/Merged_Performance.esp" ]; then
      printf 'Fewer_Critters.esp\r\n' >> "$P"; : > "$F/docs/$G_LOCAL/.critters-v1"
    fi
    if [ -f "$F/Data/Performance_DLC_Fix.esp" ] && [ -f "$F/Data/Merged_Performance.esp" ]; then
      printf 'Performance_DLC_Fix.esp\r\n' >> "$P"; : > "$F/docs/$G_LOCAL/.dlc-fix-v1"
    fi
    : > "$F/docs/$G_LOCAL/.perf-esps-v1"   # shipped ESPs enabled (see below); keeps later builds from re-adding removed ones
    if [ -f "$F/Data/$LAL.esp" ]; then printf '%s.esp\r\n' "$LAL" >> "$P"; : > "$F/docs/$G_LOCAL/.lal-v1"; fi
  fi
elif [ $GID = tes5 ] && [ ! -f "$F/docs/$G_LOCAL/.perf-esps-v1" ]; then
  # existing install from before the ESPs shipped: enable the merged one once (unless separate ones are enabled);
  # the marker keeps a later build from resurrecting an ESP the user removed by hand.
  for e in "${TES5_ESPS[@]}"; do
    [ -f "$F/Data/$e.esp" ] || continue
    tr -d '\r' < "$P" | grep -qiE "^(declutter_|performance (decal|rocks|tree)|poor man)" && continue
    grep -qi "^$e\.esp$" <(tr -d '\r' < "$P") || printf '%s.esp\r\n' "$e" >> "$P"
  done
  : > "$F/docs/$G_LOCAL/.perf-esps-v1"
fi
if [ $GID = tes5 ] && [ -f "$P" ] && [ -f "$F/Data/Skip_Intro_Ride.esp" ] && [ ! -f "$F/docs/$G_LOCAL/.skip-ride-v1" ]; then
  # existing install from before the skip plugin: enable it once, right after the last .esm (Merged_Performance.esp is
  # master-flagged and loads before every .esp anyway; the skip plugin's world and cells come from the last official
  # master); the marker keeps a later build from re-adding it if removed by hand.
  if ! grep -qi '^Skip_Intro_Ride\.esp$' <(tr -d '\r' < "$P"); then
    last=$(tr -d '\r' < "$P" | grep -ni '\.esm$' | tail -1 | cut -d: -f1 || true)
    awk -v n="${last:-0}" 'NR == 1 && n == 0 { printf "Skip_Intro_Ride.esp\r\n" } { print } NR == n { printf "Skip_Intro_Ride.esp\r\n" }' \
      "$P" > "$P.new" && mv -f "$P.new" "$P"
  fi
  : > "$F/docs/$G_LOCAL/.skip-ride-v1"
fi
if [ $GID = tes5 ] && [ -f "$P" ] && [ -f "$F/Data/Performance_DLC_Fix.esp" ] && [ ! -f "$F/docs/$G_LOCAL/.dlc-fix-v1" ] &&
   grep -qi '^Merged_Performance\.esp$' <(tr -d '\r' < "$P"); then
  # existing install with the merged plugin enabled: add the fix once, right after it (it is master-flagged like the merge,
  # so it loads right after it whatever comes between); not with the 24 separate plugins (the fix is made for the merge)
  if ! grep -qi '^Performance_DLC_Fix\.esp$' <(tr -d '\r' < "$P"); then
    awk '{ print } /^Merged_Performance\.esp\r?$/ { printf "Performance_DLC_Fix.esp\r\n" }' "$P" > "$P.new" && mv -f "$P.new" "$P"
  fi
  : > "$F/docs/$G_LOCAL/.dlc-fix-v1"
fi
if [ $GID = tes5 ] && [ -f "$P" ] && [ -f "$F/Data/Fewer_Guards.esp" ] && [ ! -f "$F/docs/$G_LOCAL/.guards-v1" ] &&
   grep -qi '^Merged_Performance\.esp$' <(tr -d '\r' < "$P"); then
  # existing install with the merged plugin enabled: add the guard plugin once, right after it (before the DLC fix:
  # all three are master-flagged and load in this order); the marker keeps a later build from re-adding it if removed
  if ! grep -qi '^Fewer_Guards\.esp$' <(tr -d '\r' < "$P"); then
    awk '{ print } /^Merged_Performance\.esp\r?$/ { printf "Fewer_Guards.esp\r\n" }' "$P" > "$P.new" && mv -f "$P.new" "$P"
  fi
  : > "$F/docs/$G_LOCAL/.guards-v1"
fi
if [ $GID = tes5 ] && [ -f "$P" ] && [ -f "$F/Data/Fewer_Critters.esp" ] && [ ! -f "$F/docs/$G_LOCAL/.critters-v1" ] &&
   grep -qi '^Merged_Performance\.esp$' <(tr -d '\r' < "$P"); then
  # existing install with the merged plugin enabled: add the critter plugin once, after Fewer_Guards.esp if listed, else
  # after the merge (before the DLC fix either way); the marker keeps a later build from re-adding it if removed
  if ! grep -qi '^Fewer_Critters\.esp$' <(tr -d '\r' < "$P"); then
    if grep -qi '^Fewer_Guards\.esp$' <(tr -d '\r' < "$P"); then pat='^Fewer_Guards[.]esp\r?$'; else pat='^Merged_Performance[.]esp\r?$'; fi
    awk -v pat="$pat" '{ print } $0 ~ pat { printf "Fewer_Critters.esp\r\n" }' "$P" > "$P.new" && mv -f "$P.new" "$P"
  fi
  : > "$F/docs/$G_LOCAL/.critters-v1"
fi
if [ $GID = tes5 ] && [ -f "$P" ] && [ -f "$F/Data/$LAL.esp" ] && [ ! -f "$F/docs/$G_LOCAL/.lal-v1" ]; then
  # LAL added to an existing install: enable it once, last; the marker keeps a later build from re-adding it if removed
  grep -qi "^$LAL\.esp$" <(tr -d '\r' < "$P") || printf '%s.esp\r\n' "$LAL" >> "$P"
  : > "$F/docs/$G_LOCAL/.lal-v1"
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
  $SSH "$DEPLOY" "mkdir -p '$DEPLOY_PATH/$G_DIR'" || die "cannot create $DEPLOY_PATH/$G_DIR on $DEPLOY"
  RS="rsync -rt --no-perms --no-o --no-g --partial -e"
  # binary and launcher first (small), then the bulk data; --partial so an interrupted copy resumes
  GLIB=; [ -d "$F/glibc" ] && GLIB="$F/glibc"   # no trailing slash: rsync copies the folder itself, not its contents
  GLP=; for L in glprograms vkpipelines; do [ -f "$F/$L.txt" ] && GLP="$GLP $F/$L.txt"; done
  $RS "$SSH" "$F/$G_BIN" "$F/play.sh" "$F/target.conf" $GLIB $GLP "$DEPLOY:$DEPLOY_PATH/$G_DIR/"
  $RS "$SSH" "$OUT/$G_LAUNCHER" "$DEPLOY:$DEPLOY_PATH/"
  $RS "$SSH" --ignore-existing "$F/docs" "$DEPLOY:$DEPLOY_PATH/$G_DIR/"   # never overwrites saves or settings
  $RS "$SSH" "$F/Data" "$F/textures.etc2pack" "$F/$G_EXE" "$F/$G_INI" "$DEPLOY:$DEPLOY_PATH/$G_DIR/"
  $SSH "$DEPLOY" "chmod +x '$DEPLOY_PATH/$G_DIR/$G_BIN' '$DEPLOY_PATH/$G_DIR/play.sh' '$DEPLOY_PATH/$G_LAUNCHER' 2>/dev/null; true"
  echo
  echo "Done. On the device, refresh the game list (or restart it) and start \"${G_LAUNCHER%.sh}\" from Ports."
  exit 0
fi
cat <<EOF

Finished ($T_DEVICE_NAME, $T_DISTRO_NAME). Now copy these two items to the SD card yourself, into the ports folder of
the games partition ($PD on the device; the same place as other PortMaster-style ports):

  $OUT/$G_LAUNCHER   ->  ports/$G_LAUNCHER
  $OUT/$G_DIR/   ->  ports/$G_DIR/

(or run build.sh again with --deploy USER@HOST to copy them over ssh). Then put the card back in the device, refresh
the game list (or restart it) and start "${G_LAUNCHER%.sh}" from Ports. README.md, "Copy to the SD card", has the
details. Do not share these files: they are made from your copy of the game.
EOF
