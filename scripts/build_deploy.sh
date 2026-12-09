#!/bin/sh
# Build an armhf variant, upload it to the device as fnv_<name> (default build: fnv_linux), optionally bench it.
# usage: scripts/build_deploy.sh [name] [--bench]    (FNV_CFLAGS / FNV_LDFLAGS / FNV_LTO in the environment)
set -e
P=$(cd "$(dirname "$0")/.." && pwd)
DEV=${FNV_DEVICE:?set FNV_DEVICE=root@<device address>}
NAME=${1:-}; [ "$NAME" = "--bench" ] && NAME=
cd $P/recomp
if [ -n "$NAME" ] && [ "$NAME" != "--bench" ]; then export FNV_VARIANT=$NAME; D=out/recomp/linux_armhf_$NAME; T=fnv_$NAME
else D=out/recomp/linux_armhf; T=fnv_linux; fi
python3 -B tools/recomp_build_linux.py 2>&1 | grep -E "error|failed|linked"
llvm-size $D/fnv_linux | tail -1 | awk '{printf "text %.1f MB\n", $1/1048576}'
llvm-objcopy --strip-debug $D/fnv_linux $D/fnv_linux.stripped
rsync -t --no-perms $P/scripts/device/*.sh $DEV:/storage/roms/ports/fnv/   # temp file + rename: a running devbench.sh keeps its copy
rsync -t --no-perms $D/fnv_linux.stripped $DEV:/storage/roms/ports/fnv/$T
case " $* " in *" --bench "*) ssh -o BatchMode=yes $DEV "sh /storage/roms/ports/fnv/devbench.sh ${NAME:-default} ./$T";; esac
