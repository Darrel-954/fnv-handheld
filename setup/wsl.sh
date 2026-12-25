#!/usr/bin/env bash
# Windows helper: build.bat runs this inside WSL (Windows Subsystem for Linux). Paths may be Windows paths.
#   setup/wsl.sh deps                                  (as root) installs the build packages (Debian/Ubuntu)
#   setup/wsl.sh build <game folder> <out folder> [<Windows temp folder>]
#       copies the sources to ~/fnv-handheld-build (Linux's own filesystem: compiling on /mnt/c is several times
#       slower), runs build.sh there, and writes the result to <out folder>
# env: FNV_WSL_BUILD (build folder, default ~/fnv-handheld-build), plus build.sh's FNV_JOBS and FNV_SKIP_DATA
set -euo pipefail
# tells setup/wsl_run.bat that WSL started this script (a failure before this line is retried there)
if [ -n "${FNV_WSL_MARK:-}" ]; then : > "$FNV_WSL_MARK" 2>/dev/null || true; fi

R=$(cd "$(dirname "$0")/.." && pwd)
die() { printf 'error: %s\n' "$*" >&2; exit 1; }
linpath() { case "$1" in [A-Za-z]:*|\\\\*) wslpath -a "$1" ;; *) printf '%s\n' "$1" ;; esac; }

case "${1:-}" in
deps)
  PKGS="clang lld llvm python3 python3-venv git curl unzip xz-utils zlib1g-dev gcc-mingw-w64-i686"
  command -v apt-get >/dev/null ||
    die "this WSL distribution has no apt-get: install Ubuntu (wsl --install -d Ubuntu) or these packages: $PKGS"
  missing=
  for p in $PKGS; do dpkg -s "$p" >/dev/null 2>&1 || missing="$missing $p"; done
  [ -z "$missing" ] && exit 0
  echo "installing:$missing"
  apt-get update
  DEBIAN_FRONTEND=noninteractive apt-get install -y $missing
  ;;
build)
  [ $# -ge 3 ] || die "usage: setup/wsl.sh build <game folder> <out folder> [<Windows temp folder>]"
  GAME=$(linpath "$2")
  OUT=$(linpath "$3")
  [ -n "${4:-}" ] && export FNV_WINTMP="$4"
  B=${FNV_WSL_BUILD:-$HOME/fnv-handheld-build}
  mkdir -p "$B"
  # sources only: the build's downloads and outputs stay in $B between runs
  tar -C "$R" --exclude=./.git --exclude=./output --exclude=./dist --exclude=./dl --exclude=./game --exclude=./work \
      --exclude=./toolchains --exclude=./venv --exclude=./wineprefix --exclude=./fnv_decomp \
      --exclude='./sysroot-*' --exclude=./recomp/out -cf - . | tar -C "$B" -xf -
  # a Windows editor or PowerShell (Set-Content) may have rewritten scripts with CRLF endings, which bash cannot
  # run; .gitattributes keeps git checkouts clean, this also covers hand-patching on the Windows side
  find "$B" -name '*.sh' -exec sed -i 's/\r$//' {} +
  echo "building in $B (WSL); output: $OUT"
  exec bash "$B/build.sh" "$GAME" "$OUT"
  ;;
update)
  # like build, but the sources in ~/fnv-handheld-build are refreshed from the latest
  # main zipball by setup/update.sh (no .git is copied here), then rebuilt there
  [ $# -ge 3 ] || die "usage: setup/wsl.sh update <game folder> <out folder> [<Windows temp folder>]"
  GAME=$(linpath "$2")
  OUT=$(linpath "$3")
  [ -n "${4:-}" ] && export FNV_WINTMP="$4"
  B=${FNV_WSL_BUILD:-$HOME/fnv-handheld-build}
  mkdir -p "$B"
  tar -C "$R" --exclude=./.git --exclude=./output --exclude=./dist --exclude=./dl --exclude=./game --exclude=./work \
      --exclude=./toolchains --exclude=./venv --exclude=./wineprefix --exclude=./fnv_decomp \
      --exclude='./sysroot-*' --exclude=./recomp/out -cf - . | tar -C "$B" -xf -
  find "$B" -name '*.sh' -exec sed -i 's/\r$//' {} +
  echo "updating in $B (WSL); output: $OUT"
  exec bash "$B/setup/update.sh" "$GAME" "$OUT"
  ;;
*)
  die "usage: setup/wsl.sh deps | build <game folder> <out folder> [<Windows temp folder>] | update <game folder> <out folder> [<Windows temp folder>]"
  ;;
esac
