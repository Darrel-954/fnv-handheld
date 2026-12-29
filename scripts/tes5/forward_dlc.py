#!/usr/bin/env python3
"""forward_dlc.py <Skyrim Data dir> <out.esp> <plugin.esp>...: a patch that puts back what the DLC changed in records
the given plugins (in load order) override from Skyrim.esm/Update.esm only.

The shipped performance plugins were made against Skyrim.esm and Update.esm. Where Dawnguard, HearthFires or Dragonborn
also change a record (a cell's location, a reference's script or linked references, water, lighting...), the plugin's
copy, loading later, puts back the old version. Hearthfire's house plots (BYOHHouse1-3Exterior cells) lost their
locations, so the house quests mixed up the plots (Windstad built at Lakeview), and Dawnguard/Dragonborn cells lost
theirs. For each such record the patch holds the last official master's version with the plugin's own edits (fields
it changed against its master's version) applied on top. Strings (FULL, RNAM, DESC) are never taken from the
masters: the plugins are not localized. Made from the user's files at build time (it copies master records): nothing
of it goes into the repo. Load it right after the plugins; it is a master-flagged file (with ONAM) when any of them is.
"""
import os, struct, sys, zlib
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from esplib import G, load, subs
from merge_esps import CHILD, TOP, Node, sub

OFFICIAL = ["Skyrim.esm", "Update.esm", "Dawnguard.esm", "HearthFires.esm", "Dragonborn.esm"]
TYPES = {b"CELL", b"REFR", b"ACHR", b"WRLD", b"STAT", b"TREE", b"ACTI"}   # record types the patch may forward into
STRINGS = {b"FULL", b"RNAM", b"DESC"}          # localized in the masters, plain in the plugins
FID_LABEL = (1, 6, 7, 8, 9, 10)                # group types whose label is a form ID

def body(r): return zlib.decompress(r.data[4:]) if r.flags & 0x40000 else r.data

def bysig(fields):
    d = {}
    for t, v in fields: d.setdefault(t, []).append(v)
    return d

def order(mod_seq, last_seq):
    """field order: the master's, with the plugin's extra field types placed before the next field they precede"""
    out = [t for t in dict.fromkeys(last_seq)]
    extra = [t for t in dict.fromkeys(mod_seq) if t not in out]
    for t in extra:
        after = mod_seq[mod_seq.index(t) + 1:]
        nxt = next((x for x in after if x in out), None)
        out.insert(out.index(nxt) if nxt else len(out), t)
    return out

def main(data, dst, plugins):
    files = {f.lower(): f for f in os.listdir(data)}
    off = [m for m in OFFICIAL if m.lower() in files]
    src = [(os.path.basename(p), p) for p in plugins]
    pm = off + [n for n, _ in src]                         # the patch's possible masters, in load order
    loaded = {}
    for n, p in [(m, os.path.join(data, files[m.lower()])) for m in off] + src:
        h, m, tree = load(p)
        if [x.lower() for x in m] != [x.lower() for x in pm[:len(m)]]: sys.exit(f"{n}: masters {m} are no prefix of {pm}")
        loaded[n] = (h, m, tree)
    # global form ID: index in pm. A file's own new forms carry index len(its masters) -> its own place in pm.
    def glob(n, fid):
        m = loaded[n][1]; i = fid >> 24
        return fid & 0xffffff | (pm.index(n) if i >= len(m) else i) << 24
    own = {}                                              # file -> its own new forms (local IDs)
    recs = {}                                             # global ID -> [(file, record)] in load order
    for n, (h, m, tree) in loaded.items():
        o = own.setdefault(n, set())
        def walk(k):
            for x in k:
                if isinstance(x, G): walk(x.kids)
                else:
                    if x.fid >> 24 >= len(m): o.add(x.fid)
                    recs.setdefault(glob(n, x.fid), []).append((n, x))
        walk(tree)
    used = set()                                          # pm indexes the output references
    def remap(n, d):
        """local form IDs inside a field -> the patch's indexes: only the file's own new forms move"""
        m = loaded[n][1]; idx = len(m); new = pm.index(n); o = own[n]
        if new == idx: return d
        b = bytearray(d); p = 0
        while p + 4 <= len(b):
            v = struct.unpack_from("<I", b, p)[0]
            if v >> 24 == idx and v in o:
                struct.pack_into("<I", b, p, v & 0xffffff | new << 24); used.add(new); p += 4
            else: p += 1
        return bytes(b)

    patched, stats = {}, {}
    plug_names = [n for n, _ in src]
    for gf, vers in recs.items():
        wins = [(n, r) for n, r in vers if n in plug_names]
        if not wins: continue
        wn, wr = wins[-1]
        offv = [(n, r) for n, r in vers if n in off]
        if not offv or wr.sig not in TYPES: continue
        mine = set(x.lower() for x in loaded[wn][1])
        base = [(n, r) for n, r in offv if n.lower() in mine]
        ln, lr = offv[-1]
        if not base or ln.lower() in mine: continue      # no official master newer than the plugin's own
        bn, br = base[-1]
        mod_f, base_f, last_f = list(subs(body(wr))), list(subs(body(br))), list(subs(body(lr)))
        mod_f = [(t, v) for t, v in mod_f if t != b"XXXX"]; base_f = [(t, v) for t, v in base_f if t != b"XXXX"]
        last_f = [(t, v) for t, v in last_f if t != b"XXXX"]
        M, B, L = bysig(mod_f), bysig(base_f), bysig(last_f)
        fwd = [t for t in dict.fromkeys([t for t, _ in last_f] + [t for t, _ in base_f])
               if t not in STRINGS and M.get(t) == B.get(t) and L.get(t) != M.get(t)]
        if not fwd: continue
        out = b""
        for t in order([t for t, _ in mod_f], [t for t, _ in last_f]):
            vals = [remap(ln, v) for v in L.get(t, [])] if t in fwd else [remap(wn, v) for v in M.get(t, [])]
            for v in vals: out += sub(t, v)
        r = type(wr)(wr.sig, wr.flags & ~0x40000, gf, wr.tail, out)
        patched[gf] = (wn, r)
        for t in fwd: stats[(wr.sig.decode(), t.decode(), ln)] = stats.get((wr.sig.decode(), t.decode(), ln), 0) + 1

    # the patch's tree: each patched record where its winning plugin has it, with the parent records (world, cell)
    # its group needs; a parent that is not patched itself goes in as the winning plugin's copy
    root = Node(); parents = {}
    for wn in plug_names:
        def walk(node_path, k, n=wn):
            for x in k:
                if isinstance(x, G):
                    lab = x.label
                    if x.gt in FID_LABEL: lab = struct.pack("<I", glob(n, struct.unpack("<I", lab)[0]))
                    walk(node_path + [(x.gt, lab, x.tail)], x.kids)
                else:
                    gf = glob(n, x.fid)
                    if gf in patched and patched[gf][0] == n: place(node_path, gf, n)
        def place(path, gf, n):
            node = root
            for i, (gt, lab, tail) in enumerate(path):
                if gt in CHILD:                          # the record this group belongs to, one level up
                    pf = struct.unpack("<I", lab)[0]
                    up = root
                    for g2, l2, t2 in path[:i]: up = up.groups.setdefault((g2, l2), (t2, Node()))[1]
                    if pf not in up.recs:
                        if pf in patched: up.recs[pf] = patched[pf][1]
                        else:
                            pv = [(m, r) for m, r in recs[pf] if m in plug_names]
                            pn, pr = pv[-1]
                            fields = [(t, remap(pn, v)) for t, v in subs(body(pr)) if t != b"XXXX" and not (pr.sig == b"WRLD" and t == b"OFST")]
                            up.recs[pf] = type(pr)(pr.sig, pr.flags & ~0x40000, pf, pr.tail, b"".join(sub(t, v) for t, v in fields))
                node = node.groups.setdefault((gt, lab), (tail, Node()))[1]
            r = patched[gf][1]
            if r.sig == b"WRLD":
                r.data = b"".join(sub(t, v) for t, v in subs(r.data) if t != b"OFST")
            node.recs[gf] = r
        walk([], loaded[wn][2])

    count = 0
    def grp(key, tail, node):
        nonlocal count
        count += 1; b = emit(node)
        return b"GRUP" + struct.pack("<I", len(b) + 24) + key[1] + struct.pack("<I", key[0]) + tail + b
    def emit(node):
        nonlocal count
        out, left = [], dict(node.groups)
        for r in node.recs.values():
            count += 1
            out.append(r.sig + struct.pack("<III", len(r.data), r.flags, r.fid) + r.tail + r.data)
            for t in CHILD:
                g = left.pop((t, struct.pack("<I", r.fid)), None)
                if g: out.append(grp((t, struct.pack("<I", r.fid)), *g))
        def key(k): return (k[0], TOP.index(k[1].decode()) if k[0] == 0 else 0)
        for k in sorted(left, key=key): out.append(grp(k, *left[k]))
        return b"".join(out)
    b = emit(root)
    # masters: the official ones up to the last referenced, and a plugin only if one of its own forms is referenced
    def refs_of(gid): return gid >> 24
    for gf in patched: used.add(gf >> 24)
    placed = []
    def collect(node):
        for f, r in node.recs.items():
            used.add(f >> 24)
            if r.sig in (b"REFR", b"ACHR", b"PGRE", b"PHZD"): placed.append(f)
        for _, c in node.groups.values(): collect(c)
    collect(root)
    need = max([i for i in used if i < len(off)] + [len(off) - 1])
    masters = off[:need + 1] + [n for i, n in enumerate(pm) if i >= len(off) and i in used]
    if masters != pm[:len(masters)]:
        sys.exit(f"patch would need masters {masters}, not a prefix of {pm} (a plugin's own form referenced: not handled)")
    esm = any(loaded[n][0].flags & 1 for n in plug_names)
    hd = sub(b"HEDR", struct.pack("<fII", 1.7, count, 0x800)) + sub(b"CNAM", b"forward_dlc.py\0")
    for m in masters: hd += sub(b"MAST", m.encode("cp1252") + b"\0") + sub(b"DATA", bytes(8))
    if esm:                                         # ONAM: the masters' placed objects this file overrides
        onam = sorted(f for f in placed if f >> 24 < len(off))
        if onam: hd += sub(b"ONAM", struct.pack(f"<{len(onam)}I", *onam))
    hd += sub(b"INTV", struct.pack("<I", 1))
    with open(dst, "wb") as f: f.write(b"TES4" + struct.pack("<III", len(hd), int(esm), 0) + bytes(8) + hd + b)
    print(f"{dst}: {len(patched)} records with DLC changes put back ({os.path.getsize(dst) // 1024} KB, masters "
          f"{', '.join(masters)}{', master-flagged' if esm else ''})")
    for k in sorted(stats): print(f"  {stats[k]:4d} {k[0]} {k[1]} from {k[2]}")

if __name__ == "__main__":
    if len(sys.argv) < 4: sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2], sys.argv[3:])
