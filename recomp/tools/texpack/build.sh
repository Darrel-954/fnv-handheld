#!/bin/sh
# Build the texture packer for the build machine (x86-64). etcpak (BSD-3) is expected in ../../../dl/etcpak
# (git clone https://github.com/wolfpld/etcpak, tested at 3d716e1550023dc5ff8b602636af8b76584e0b66).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ETCPAK=${ETCPAK:-$HERE/../../../dl/etcpak}
OUT=${OUT:-$HERE/../../out/texpack}
mkdir -p "$OUT"
clang++ -std=c++17 -O2 -march=native -DNDEBUG -I"$ETCPAK" "$HERE/texpack.cpp" "$ETCPAK/ProcessRGB.cpp" "$ETCPAK/Tables.cpp" \
    "$ETCPAK/Dither.cpp" "$ETCPAK/Decode.cpp" "$ETCPAK/bcdec.c" -lz -pthread -o "$OUT/texpack"
echo "built $OUT/texpack"
