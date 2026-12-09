# Symbolize perf samples against an unstripped build: python3 symprof.py <perf script -F tid,ip output> <binary> [tid] [top N]
import sys, subprocess, collections
perf, binary, tid = sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else None
rows = [l.split() for l in open(perf) if l.strip()]
ips = [int(r[1], 16) for r in rows if len(r) == 2 and (tid is None or r[0] == tid)]
uniq = sorted(set(ips))
inbin = [a for a in uniq if 0x20000000 <= a < 0x25000000]
out = subprocess.run(['llvm-symbolizer', '--obj=' + binary, '--functions=linkage', '--no-inlines', '--output-style=GNU'],
                     input='\n'.join(hex(a) for a in inbin), capture_output=True, text=True).stdout.splitlines()
sym = {a: out[2 * i] for i, a in enumerate(inbin)}
c = collections.Counter(sym.get(a, '[outside binary %s]' % ('libs' if a >= 0x25000000 else 'low')) for a in ips)
total = sum(c.values())
print('samples', total)
for k, v in c.most_common(int(sys.argv[4]) if len(sys.argv) > 4 else 40):
    print('%6.2f%%  %s' % (100.0 * v / total, k[:110]))
