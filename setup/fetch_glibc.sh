#!/bin/sh
# Stages the aarch64 glibc 2.42 runtime (loader, libc family, libstdc++) into <dest>/glibc/ so an R36S-clone game
# folder carries its own runtime: the binary's dynamic linker and rpath point at $ORIGIN/glibc, which lets the game
# run on distributions without /opt/glibc-2.42 (dArkOSen-style debloats) with no device-side changes. Source is the
# Arm toolchain sysroot build.sh downloads (glibc 2.42); the files are copied unmodified and setup/glibc-NOTICE.md
# covers the LGPL-2.1 / GCC-runtime obligations, staged in as glibc/NOTICE.txt.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
TC=${1:-$ROOT/toolchains/arm-gnu-toolchain-15.2.rel1-x86_64-aarch64-none-linux-gnu/aarch64-none-linux-gnu}
DEST=${2:?usage: fetch_glibc.sh [toolchain-sysroot] <dest>}
LIB=$TC/libc
[ -f "$LIB/lib/ld-linux-aarch64.so.1" ] || { echo "fetch_glibc: no glibc under $TC (build the toolchain first, or pass the sysroot)" >&2; exit 1; }
rm -rf "$DEST/glibc"
mkdir -p "$DEST/glibc/lib" "$DEST/glibc/lib64"
cp -a "$LIB/lib/ld-linux-aarch64.so.1" "$DEST/glibc/lib/"
for f in libc.so.6 libm.so.6 libpthread.so.0 libdl.so.2 librt.so.1 libresolv.so.2; do
    cp -a "$LIB/lib64/$f" "$DEST/glibc/lib64/"
done
# no libstdc++ here: build.sh links it statically (its soname would need a symlink, and SD-card filesystems have none)
cp -a "$ROOT/setup/glibc-NOTICE.md" "$DEST/glibc/NOTICE.txt"
echo "fetch_glibc: staged the glibc runtime into $DEST/glibc ($(du -sh "$DEST/glibc" | cut -f1))"