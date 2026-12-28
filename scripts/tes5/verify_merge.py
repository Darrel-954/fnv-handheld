#!/usr/bin/env python3
"""verify_merge.py <plugin dir> <Plugins.txt> <merged.esp>: resolve both load orders independently and compare every
record: type, flags, version bytes, decompressed subrecords, group path. Also structure (child groups follow their record)."""
import os, struct, sys, zlib
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from esplib import G, load, subs
def state(paths, M):
    st = {}
    for p in paths:
        _, m, tree = load(p)
        def go(k, path):
            prev = None
            for x in k:
                if isinstance(x, G):
                    if x.gt in (1, 6, 7, 10): assert prev is not None and struct.pack("<I", prev.fid) == x.label, (p, path, x.gt)
                    go(x.kids, path + ((x.gt, x.label),)); continue
                prev = x
                d = zlib.decompress(x.data[4:]) if x.flags & 0x40000 else x.data
                own = x.fid >> 24 >= len(m)
                s = []
                for t, v in subs(d):
                    if t == b"XXXX" or (x.sig == b"WRLD" and t == b"OFST"): continue
                    if len(v) == 4 and v[3] == len(m) < M and v[:3] == b"\xf6\x5f\x00": v = v[:3] + bytes([M])   # the one new STAT
                    s.append((t, v))
                st[x.fid & 0xffffff | M << 24 if own else x.fid] = (x.sig, x.flags, x.tail, s, path)
        go(tree, ())
    return st
d, order, merged = sys.argv[1:4]
master = load(merged, tree=False)[0].flags & 1
files = {f.lower(): f for f in os.listdir(d)}
names = [l.strip().lower() for l in open(order) if l.strip().lower().endswith(".esp") and l.strip().lower() != os.path.basename(merged).lower()]
a = state([os.path.join(d, files[n]) for n in names], 2); b = state([merged], 2)
if master:   # merge_esps.py --master: deleted placed objects must be disabled ones, everything else identical
    n = 0
    for k, (sig, fl, tail, s, path) in a.items():
        if sig not in (b"REFR", b"ACHR") or not fl & 0x20: continue
        m = b.get(k); f = dict(m[3]) if m else {}
        ok = m and m[0] == sig and m[1] == fl & ~0x40020 | 0x800 and m[4] == path and f.get(b"NAME") == dict(s)[b"NAME"] \
            and f.get(b"XESP") == struct.pack("<II", 0x14, 1) and struct.unpack_from("<f", f.get(b"DATA", bytes(24)), 8)[0] == -30000
        if ok: a[k] = b[k]; n += 1
    print(f"master file: {n} deleted placed objects are disabled ones")
bad = [k for k in a.keys() | b.keys() if a.get(k) != b.get(k)]
print(f"separate {len(a)} records, merged {len(b)}, differing {len(bad)}", [hex(k) for k in bad[:10]])
sys.exit(bool(bad))
