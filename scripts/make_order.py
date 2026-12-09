#!/usr/bin/env python3
"""Turn perf samples into an lld --symbol-ordering-file: the sampled functions of the binary, hottest first, so the hot
code sits together (instruction cache, iTLB, and fewer long-branch thunks in a 60+ MB ARM text). The binary is the
unstripped build the samples came from; the output lists mangled names (the build uses -ffunction-sections).

usage: make_order.py <perf script -F tid,ip output> [more ...] --binary <unstripped fnv_linux> --out <order.txt>
"""
import argparse
import bisect
import collections
import subprocess


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('perf', nargs='+')
    ap.add_argument('--binary', required=True)
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    ips = collections.Counter()
    for p in a.perf:
        for line in open(p):
            parts = line.split()
            if len(parts) == 2:
                ip = int(parts[1], 16)
                if 0x20000000 <= ip < 0x30000000:
                    ips[ip] += 1
    # containing symbol from the symbol table (debug info would name inlined helpers instead)
    syms = []
    for line in subprocess.run(['llvm-nm', '--defined-only', '-S', a.binary], capture_output=True, text=True).stdout.splitlines():
        parts = line.split()
        if len(parts) == 4 and parts[2] in 'tTwW':
            syms.append((int(parts[0], 16), int(parts[1], 16), parts[3]))
    syms.sort()
    starts = [s[0] for s in syms]
    counts = collections.Counter()
    for ip, n in ips.items():
        i = bisect.bisect_right(starts, ip) - 1
        if i >= 0 and ip < syms[i][0] + max(syms[i][1], 1):
            counts[syms[i][2]] += n
    names = [n for n, _ in counts.most_common()]
    with open(a.out, 'w') as f:
        f.write('\n'.join(names) + '\n')
    total = sum(counts.values())
    print('%d functions, %d samples; top 100 cover %.0f%%, top 1000 %.0f%%' % (
        len(names), total, 100.0 * sum(c for _, c in counts.most_common(100)) / total,
        100.0 * sum(c for _, c in counts.most_common(1000)) / total))


if __name__ == '__main__':
    main()
