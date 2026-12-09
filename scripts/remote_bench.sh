#!/bin/sh
# Build an i686 variant (static) here and benchmark it on the x86 bench PC (FNV_BENCH_HOST),
# which has the device's data set in ~/fnv-bench. Do not benchmark on the build PC: the user works on it.
# usage: scripts/remote_bench.sh [name] [runs]    (FNV_CFLAGS etc. in the environment; runs default 2)
set -e
P=$(cd "$(dirname "$0")/.." && pwd)
R=${FNV_BENCH_HOST:?set FNV_BENCH_HOST=user@host}
NAME=${1:-default}; RUNS=${2:-2}
cd $P/recomp
if [ "$NAME" != default ]; then export FNV_VARIANT=$NAME; D=out/recomp/linux_i686_$NAME; else D=out/recomp/linux_i686; fi
FNV_TARGET=i686 python3 -B tools/recomp_build_linux.py 2>&1 | grep -E "error|failed|linked"
llvm-objcopy --strip-debug $D/fnv_linux $D/fnv_linux.stripped
rsync -t $D/fnv_linux.stripped $R:fnv-bench/fnv_$NAME
for i in $(seq $RUNS); do
  ssh -o BatchMode=yes $R "cd ~/fnv-bench && FNV_START=quick FNV_BENCH=${BENCH:-60} timeout 300 ./fnv_$NAME --exe \$HOME/fnv-bench/FalloutNV.exe --docs \$HOME/fnv-bench/docs --log /tmp/fnv_$NAME.log >/dev/null 2>&1; echo \"$NAME run $i: \$(grep -E '\[bench\]|signal|stopping|pure virtual' /tmp/fnv_$NAME.log | head -2)\""
done
