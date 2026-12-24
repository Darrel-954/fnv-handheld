#!/usr/bin/env bash
# Pull the latest changes from the public repo and rebuild.
#
#   git clone users:  git pull --ff-only, then ./build.sh with your saved settings.
#   "Download source as zip" users: there is no .git to pull from, so the latest
#     main-branch zipball is downloaded and its source files overlaid onto this
#     folder. Your downloads and build caches (dl/, venv/, toolchains/, sysroot-*/,
#     game/, work/, output/, fnv_decomp/) are preserved, so the rebuild reuses them.
#
# usage: ./setup/update.sh [--game fnv|fo3|tes5] [--device NAME] [--distro NAME] ["<game folder>"] [<out folder>]
#   The first run remembers your choices in .fnv-update.conf next to this repo; later runs
#   just use them (the last game built, and each game's folder). Pass arguments again to change them.
set -euo pipefail

R=$(cd "$(dirname "$0")/.." && pwd)
CONF="$R/.fnv-update.conf"
ZIP_URL="https://github.com/Darrel-954/fnv-handheld/archive/refs/heads/main.zip"

# ---- options (same shape as build.sh) ----------------------------------------------------------------------------
GID=; DEV=; DISTRO=; POS=()
while [ $# -gt 0 ]; do
  case "$1" in
    --game) GID=${2:?--game needs fnv, fo3 or tes5}; shift 2 ;;
    --device) DEV=${2:?--device needs a name}; shift 2 ;;
    --distro) DISTRO=${2:?--distro needs a name}; shift 2 ;;
    -h|--help) sed -n '2,14p' "$0"; exit 0 ;;
    --) shift; POS+=("$@"); break ;;
    -*) echo "error: unknown option $1 (see --help)" >&2; exit 1 ;;
    *) POS+=("$1"); shift ;;
  esac
done
set -- "${POS[@]+"${POS[@]}"}"

# saved choices from a previous run: plain KEY=value lines, read (not sourced) so paths with spaces work and nothing
# in the file runs. Order: arguments, then FNV_DEVICE/FNV_DISTRO, then the saved values.
# (GAME= is the New Vegas folder, from before Fallout 3 support; GAME_FO3= the Fallout 3 folder; GAME_TES5= the Skyrim
# folder; GAMEID= the last game)
S_GAME=; S_GAME_FO3=; S_GAME_TES5=; S_GID=; S_OUT=; S_DEVICE=; S_DISTRO=
if [ -f "$CONF" ]; then
  while IFS='=' read -r k v; do
    case $k in GAME) S_GAME=$v ;; GAME_FO3) S_GAME_FO3=$v ;; GAME_TES5) S_GAME_TES5=$v ;; GAMEID) S_GID=$v ;; OUT) S_OUT=$v ;; DEVICE) S_DEVICE=$v ;; DISTRO) S_DISTRO=$v ;; esac
  done < "$CONF"
fi
# the game: --game, FNV_BUILD_GAME, the folder given, the last one built, else New Vegas
GID=${GID:-${FNV_BUILD_GAME:-}}
if [ -z "$GID" ] && [ -n "${1:-}" ]; then
  [ -f "$1/Fallout3.exe" ] && GID=fo3
  [ -f "$1/FalloutNV.exe" ] && GID=fnv
  [ -f "$1/TESV.exe" ] && GID=tes5
fi
GID=${GID:-${S_GID:-fnv}}
case "$GID" in fnv|fo3|tes5) ;; skyrim) GID=tes5 ;; *) echo "error: unknown game '$GID' (fnv, fo3 or tes5)" >&2; exit 1 ;; esac
if [ $GID = fo3 ]; then GAME=${1:-$S_GAME_FO3}; EXE=Fallout3.exe; NAME="Fallout 3"
elif [ $GID = tes5 ]; then GAME=${1:-$S_GAME_TES5}; EXE=TESV.exe; NAME="Skyrim"
else GAME=${1:-$S_GAME}; EXE=FalloutNV.exe; NAME="Fallout New Vegas"; fi
OUT=${2:-${S_OUT:-$R/output}}
DEV=${DEV:-${FNV_DEVICE:-$S_DEVICE}}; DISTRO=${DISTRO:-${FNV_DISTRO:-$S_DISTRO}}
# a game folder is optional: without one, build.sh looks in the Steam libraries and asks
if [ -n "$GAME" ] && [ ! -f "$GAME/$EXE" ]; then
  echo "error: \"$GAME\" is not a $NAME folder (no $EXE)" >&2; exit 1
fi
case $GID in fo3) S_GAME_FO3=$GAME ;; tes5) S_GAME_TES5=$GAME ;; *) S_GAME=$GAME ;; esac
# remember for next time (only what is known; build.sh asks for the rest)
{ echo "GAMEID=$GID"; [ -n "$S_GAME" ] && echo "GAME=$S_GAME"; [ -n "$S_GAME_FO3" ] && echo "GAME_FO3=$S_GAME_FO3"
  [ -n "$S_GAME_TES5" ] && echo "GAME_TES5=$S_GAME_TES5"
  echo "OUT=$OUT"; [ -n "$DEV" ] && echo "DEVICE=$DEV"; [ -n "$DISTRO" ] && echo "DISTRO=$DISTRO"; true; } > "$CONF"

# a build in progress: bash running build.sh, or its compile step (not any process that merely mentions build.sh,
# such as an editor or a shell command line)
command -v pgrep >/dev/null && pgrep -f '^([^ ]*/)?bash ([^ ]*/)?build\.sh|recomp_build_linux\.py' >/dev/null 2>&1 &&
  { echo "error: a build is already running" >&2; exit 1; }

# ---- fetch the latest sources ------------------------------------------------------------------------------------
# git clones pull; anything else (zip download, or git missing from PATH) takes the zipball overlay.
if [ -d "$R/.git" ] && command -v git >/dev/null; then
  echo "==> git pull"
  git -C "$R" pull --ff-only || { echo "error: git pull failed (local changes or a diverged history? commit/stash first)" >&2; exit 1; }
else
  [ -d "$R/.git" ] && echo "warning: .git is present but git is not on PATH; using the zipball update instead"
  command -v git >/dev/null || echo "note: build.sh also uses git to fetch fnv_decomp/etcpak/Vulkan-Headers; install git if the rebuild stops there"
  echo "==> downloading the latest source zip"
  command -v curl >/dev/null || { echo "error: curl is needed to download the update" >&2; exit 1; }
  command -v unzip >/dev/null || { echo "error: unzip is needed to unpack the update" >&2; exit 1; }
  STAGE=$(mktemp -d); trap 'rm -rf "$STAGE"' EXIT
  curl -fL --progress-bar -o "$STAGE/main.zip" "$ZIP_URL"
  mkdir -p "$STAGE/src" && unzip -q -o "$STAGE/main.zip" -d "$STAGE/src"
  TOP=$(find "$STAGE/src" -mindepth 1 -maxdepth 1 -type d | head -1)
  [ -n "$TOP" ] || { echo "error: unexpected zipball layout" >&2; exit 1; }
  # overlay source files only; keep every download/cache/output folder as it is
  tar -C "$TOP" --exclude=./.git --exclude=./output --exclude=./dl --exclude=./game --exclude=./work \
      --exclude=./toolchains --exclude=./venv --exclude=./wineprefix --exclude=./fnv_decomp \
      --exclude='./sysroot-*' --exclude=./recomp/out --exclude=./.fnv-update.conf -cf - . | tar -C "$R" -xf -
  echo "updated source files from the latest main (build caches preserved)"
fi

# ---- rebuild -----------------------------------------------------------------------------------------------------
ARGS=(--game "$GID")
[ -n "$DEV" ] && ARGS+=(--device "$DEV")
[ -n "$DISTRO" ] && ARGS+=(--distro "$DISTRO")
[ -z "$DEV" ] && echo "note: build.sh will ask for the device; ./setup/update.sh --device NAME --distro NAME saves the answer (./build.sh --list)"
echo "==> rebuilding $NAME (${DEV:-device: ask} / ${DISTRO:-distribution: ask}, game folder: ${GAME:-find}, out: $OUT)"
exec bash "$R/build.sh" "${ARGS[@]+"${ARGS[@]}"}" "$GAME" "$OUT"   # an empty game folder: build.sh finds or asks
