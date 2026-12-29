#!/usr/bin/env python3
"""thin_critters.py [--keep 0.333] [--master] <game Data dir> <out.esp> [active plugin.esp or path ...]: fewer critter spawners.

Built only from the game's own records. Skyrim's butterflies, moths, dragonflies, fireflies, bees and fish come from placed
spawners (activators with the critterSpawn script). Each spawner whose cell is loaded runs a Papyrus loop (wait, check the
player's distance and the hour) and, once the player is within its range, places up to iMaxCritterCount critters, each
with its own movement script. A disabled spawner loads no 3D, so its loop never starts and it places nothing.

Kept as they are: spawners that already have an enable parent (Hearthfire's ponds and gardens appear when built),
spawners with their own script properties (hand-tuned ones), spawners a quest, scene, package, form list, script or
linked reference names, and every spawner placed or changed by a DLC or by the active plugins. Of the rest, the wanted
share is kept per worldspace (or interior cell) and spawner type, spread out (farthest first); the others become
initially disabled (enable parent = the player, opposite state), nothing is deleted. Critters still appear everywhere,
fewer of them. --master and the load order as thin_guards.py: master-flagged with ONAM, after Merged_Performance.esp and
before Performance_DLC_Fix.esp, which is built with it so the DLC's changes to the cells copied here come back."""
import collections, math, os, struct, sys, zlib
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from esplib import G, load, subs
from merge_esps import sub
from thin_guards import strings
MASTERS = ["Skyrim.esm", "Update.esm"]
OTHERS = ["Dawnguard.esm", "HearthFires.esm", "Dragonborn.esm"]
NAMERS = (b"QUST", b"INFO", b"SCEN", b"PACK", b"FLST")
u32 = lambda v: struct.unpack_from("<I", v)[0]
def raw(r): return zlib.decompress(r.data[4:]) if r.flags & 0x40000 else r.data

def main(data, dst, plugins, keep, master=False):
    names = {f.lower(): f for f in os.listdir(data)}
    recs = {}
    def visit(kids, path, src, remap):
        for x in kids:
            if isinstance(x, G): visit(x.kids, path + ((x.gt, x.label, x.tail),), src, remap); continue
            f = remap(x.fid)
            if f is None: continue
            if x.sig in (b"CELL", b"WRLD") or src in MASTERS: recs[f] = (x, path, src)
    for m in MASTERS:
        hdr, mm, tree = load(os.path.join(data, names[m.lower()])); idx = [MASTERS.index(a) for a in mm] + [MASTERS.index(m)]
        visit(tree, (), m, lambda f: f & 0xffffff | idx[min(f >> 24, len(mm))] << 24)
    touched = set()                                 # placed objects a DLC or an active plugin changes: left alone
    others = [os.path.join(data, names[m.lower()]) for m in OTHERS if m.lower() in names]
    loaded = []
    for p in others + [p if os.sep in p else os.path.join(data, names[p.lower()]) for p in plugins]:
        hdr, mm, tree = load(p); loaded.append((p, mm, tree))
    for p, mm, tree in loaded[len(others):]:
        if [a.lower() for a in mm] != [a.lower() for a in MASTERS[:len(mm)]]: sys.exit(f"{p}: masters {mm} not supported")
        visit(tree, (), os.path.basename(p), lambda f: f if f >> 24 < len(mm) else None)
    for p, mm, tree in loaded:
        own = len(mm)
        def mark(kids):
            for x in kids:
                if isinstance(x, G): mark(x.kids)
                elif x.sig == b"REFR" and x.fid >> 24 < own and mm[x.fid >> 24] in MASTERS: touched.add(x.fid)
        mark(tree)
    S = {f: list(subs(raw(r))) for f, (r, _, _) in recs.items() if r.sig not in (b"LAND", b"NAVM", b"NAVI")}
    def get(f, k): return next((v for a, v in S.get(f, ()) if a == k), None)
    def ed(f): return (get(f, b"EDID") or b"").rstrip(b"\0").decode("cp1252")
    sig = lambda f: recs[f][0].sig if f in recs else None
    spawner = {f for f in recs if sig(f) == b"ACTI" and b"critterspawn" in (get(f, b"VMAD") or b"").lower()}
    refs = [f for f in recs if sig(f) == b"REFR" and get(f, b"NAME") and u32(get(f, b"NAME")) in spawner]
    # named anywhere: quests, scenes, packages, form lists, scripts on placed objects, linked references (all masters)
    rset, named = set(refs), collections.defaultdict(set)
    def scan(owner, a, v, step):
        for o in range(0, len(v) - 3, step):
            w = u32(v[o:o+4])
            if w in rset and w != owner: named[w].add(owner)
    for f, (r, _, _) in recs.items():
        if r.sig in NAMERS:
            for a, v in S[f]:
                if a not in (b"EDID", b"FULL"): scan(f, a, v, 1 if a in (b"VMAD", b"CTDA") else 4)
        elif r.sig in (b"REFR", b"ACHR"):
            for a, v in S[f]:
                if a in (b"VMAD", b"XLKR", b"XAPR", b"XLRT", b"XTEL", b"XNDP", b"XPOD", b"XESP"): scan(f, a, v, 1 if a == b"VMAD" else 4)
    for p, mm, tree in loaded:                      # the DLC's and plugins' users (Skyrim.esm IDs are the same there)
        def dvisit(kids):
            for x in kids:
                if isinstance(x, G): dvisit(x.kids)
                elif x.sig in NAMERS or x.sig in (b"REFR", b"ACHR"):
                    for a, v in subs(raw(x)):
                        if x.sig in NAMERS or a in (b"VMAD", b"XLKR", b"XESP"): scan(x.fid, a, v, 1 if a in (b"VMAD", b"CTDA") else 4)
        dvisit(tree)
    def where(f):
        path = recs[f][1]
        return path[1][1] if path[0][1] == b"WRLD" else path[-1][1]
    fixed = {f for f in refs if get(f, b"XESP") or get(f, b"VMAD") or f in named or f in touched}
    groups = collections.defaultdict(list)
    for f in refs:
        if f not in fixed: groups[(where(f), u32(get(f, b"NAME")))].append(f)
    pos = lambda f: struct.unpack_from("<3f", get(f, b"DATA"))
    off = []
    for g, m in sorted(groups.items()):
        m.sort(); want = math.ceil(len(m) * keep); sel = [m[0]] if want else []; left = m[1:] if want else list(m)
        best = {f: math.dist(pos(f), pos(m[0])) for f in left}
        while len(sel) < want and left:
            f = max(left, key=lambda f: (best[f], -f)); sel.append(f); left.remove(f)
            for x in left: best[x] = min(best[x], math.dist(pos(x), pos(f)))
        off += left
    # output tree: the disabled spawners inside copies of their cells / worldspaces (as thin_guards.py)
    def copy(f):
        r, path, src = recs[f]; out = b""
        for a, v in subs(raw(r)):
            if a in (b"XXXX", b"OFST"): continue
            if a == b"FULL" and src in MASTERS:             # localized string ID -> the text (the plugin is not localized)
                if src not in text: text[src] = strings(data, src)
                v = text[src].get(u32(v), b"\0") if u32(v) else b"\0"
            out += sub(a, v)
        return r.sig + struct.pack("<III", len(out), r.flags & ~0x40000, f) + r.tail + out
    text = {}; root = {}
    for f in sorted(off):
        node = root
        for gt, label, _ in recs[f][1]: node = node.setdefault((gt, label), {})
        r = recs[f][0]; out = b""
        for a, v in subs(raw(r)): out += sub(a, v)
        out += sub(b"XESP", struct.pack("<II", 0x14, 1))
        node[f] = r.sig + struct.pack("<III", len(out), r.flags & ~0x40000 | 0x800, f) + r.tail + out
    count = 0
    def emit(n):
        nonlocal count
        out = b""
        for k in sorted((k for k in n if isinstance(k, int))): out += n[k]; count += 1
        for k in sorted((k for k in n if not isinstance(k, int)), key=lambda k: (k[0], k[1])):
            gt, label = k; owner = u32(label) if gt in (1, 6) else None
            if owner is not None: out += copy(owner); count += 1
            b = emit(n[k]); count += 1; out += b"GRUP" + struct.pack("<I", len(b) + 24) + label + struct.pack("<I", gt) + bytes(8) + b
        return out
    body = emit(root)
    hd = sub(b"HEDR", struct.pack("<fII", 1.7, count, 0x800)) + sub(b"CNAM", b"thin_critters.py\0")
    for m in MASTERS: hd += sub(b"MAST", m.encode() + b"\0") + sub(b"DATA", bytes(8))
    if master: hd += sub(b"ONAM", struct.pack(f"<{len(off)}I", *sorted(off)))
    open(dst, "wb").write(b"TES4" + struct.pack("<III", len(hd), int(master), 0) + struct.pack("<IHH", 0, 43, 0) + hd + body)
    bt = collections.Counter(ed(u32(get(f, b"NAME"))) for f in refs); bo = collections.Counter(ed(u32(get(f, b"NAME"))) for f in off)
    for k in sorted(bt, key=lambda k: -bt[k]): print(f"{k:42s} placed {bt[k]:4d}  disabled {bo[k]:4d}")
    why = collections.Counter("enable parent" if get(f, b"XESP") else "own script values" if get(f, b"VMAD") else
                              "named" if f in named else "changed by a DLC/plugin" for f in fixed)
    print(f"critter spawners {len(refs)} (Skyrim.esm/Update.esm), left alone {len(fixed)} ({dict(why)}), "
          f"kept {len(refs) - len(fixed) - len(off)} of the rest, disabled {len(off)} -> {dst} ({os.path.getsize(dst)} bytes)")
    return refs, fixed, off

if __name__ == "__main__":
    a = sys.argv[1:]; keep = 1 / 3; master = False
    while a[:1] in (["--keep"], ["--master"]):
        if a[0] == "--keep": keep = float(a[1]); a = a[2:]
        else: master = True; a = a[1:]
    if len(a) < 2: sys.exit(__doc__)
    main(a[0], a[1], a[2:], keep, master)
