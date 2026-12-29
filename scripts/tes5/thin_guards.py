#!/usr/bin/env python3
"""thin_guards.py [--keep 0.333] [--master] <game Data dir> <out.esp> [active plugin.esp or path ...]: a plugin that thins Skyrim's town guards.

Built only from the game's own records. In every town, for each civil-war side apart (the guards' shared enable parent), it
keeps all guards the game names (quest aliases, scripts, conversations, jails, commanders, gates) and fills up to the wanted
share with others, spread over the town and over day/night shifts. The rest become initially disabled (enable parent = the
player, opposite state); nothing is deleted, guard types and quests stay untouched. Soldiers placed for battles are not town
guards and stay. Active plugins (load order) are given so their cell records win over the game's. Guards the DLC's quests, scenes,
packages or scripts name are kept too. --master flags the output as a master (with ONAM, as merge_esps --master), so that
it loads between Merged_Performance.esp and Performance_DLC_Fix.esp: give forward_dlc.py both, and the DLC's changes to the
cells copied here come back."""
import collections, math, os, re, struct, sys, zlib
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from esplib import G, load, subs
from merge_esps import sub
MASTERS = ["Skyrim.esm", "Update.esm"]
SOLDIERS = re.compile(r"^(CW|MQ|dun|E3|Treas|Lvl(East|CW))|Fort|Siege|Dead|Corpse|Catapult", re.I)
KEEP = re.compile(r"Jail|Prison|Commander|Captain|Gate|Museum", re.I)
u32 = lambda v: struct.unpack_from("<I", v)[0]
def raw(r): return zlib.decompress(r.data[4:]) if r.flags & 0x40000 else r.data

def strings(data, plugin, lang="english"):
    """string id -> bytes, from Data/Strings or the Interface archive (Skyrim's masters are localized)"""
    stem = os.path.splitext(plugin)[0].lower(); name = f"{stem}_{lang}.strings"; b = None
    d = {f.lower(): f for f in os.listdir(data)}
    if "strings" in d:
        for f in os.listdir(os.path.join(data, d["strings"])):
            if f.lower() == name: b = open(os.path.join(data, d["strings"], f), "rb").read()
    if b is None:
        from patch_journal import bsa_file
        b = bsa_file(os.path.join(data, d["skyrim - interface.bsa"]), "strings\\" + name)
    n, _ = struct.unpack_from("<II", b); base = 8 + 8 * n; out = {}
    for i in range(n):
        k, o = struct.unpack_from("<II", b, 8 + 8 * i); out[k] = b[base + o:b.index(b"\0", base + o) + 1]
    return out

DLC = ["Dawnguard.esm", "HearthFires.esm", "Dragonborn.esm"]
NAMERS = (b"QUST", b"INFO", b"SCEN", b"PACK", b"FLST")

def main(data, dst, plugins, keep, master=False):
    names = {f.lower(): f for f in os.listdir(data)}
    recs, tails, order = {}, {}, []
    def visit(kids, path, src, remap):
        for x in kids:
            if isinstance(x, G): visit(x.kids, path + ((x.gt, x.label, x.tail),), src, remap); continue
            f = remap(x.fid)
            if f is None: continue
            if x.sig in (b"CELL", b"WRLD") or src in MASTERS: recs[f] = (x, path, src)
    for m in MASTERS:
        hdr, mm, tree = load(os.path.join(data, names[m.lower()])); idx = [MASTERS.index(a) for a in mm] + [MASTERS.index(m)]
        visit(tree, (), m, lambda f: f & 0xffffff | idx[min(f >> 24, len(mm))] << 24)
    for p in plugins:
        hdr, mm, tree = load(p if os.sep in p else os.path.join(data, names[p.lower()]))   # a path, or a name in Data
        p = os.path.basename(p)
        if [a.lower() for a in mm] != [a.lower() for a in MASTERS[:len(mm)]]: sys.exit(f"{p}: masters {mm} not supported")
        visit(tree, (), p, lambda f: f if f >> 24 < len(mm) else None)
    S = {f: list(subs(raw(r))) for f, (r, _, _) in recs.items() if r.sig not in (b"LAND", b"NAVM", b"NAVI", b"REFR")}
    def get(f, k): return next((v for a, v in S.get(f, ()) if a == k), None)
    def ed(f): return (get(f, b"EDID") or b"").rstrip(b"\0").decode("cp1252")
    sig = lambda f: recs[f][0].sig if f in recs else None
    guard = next(f for f in recs if sig(f) == b"FACT" and ed(f) == "IsGuardFaction")
    memo = {}
    def is_guard(b, depth=0):
        if b in memo or depth > 12: return memo.get(b, False)
        memo[b] = False; r = False
        for a, v in S.get(b, ()):
            if sig(b) == b"NPC_" and (a == b"SNAM" and u32(v) == guard or a == b"TPLT" and is_guard(u32(v), depth + 1)): r = True
            if sig(b) == b"LVLN" and a == b"LVLO" and is_guard(struct.unpack_from("<HHI", v)[2], depth + 1): r = True
        memo[b] = r; return r
    template = {next(f for f in recs if sig(f) == b"CELL" and ed(f) == "CWGuardTemplates")}   # hidden room, civil-war templates
    base = {f: u32(get(f, b"NAME")) for f in recs if sig(f) == b"ACHR" and not any(k[0] == 6 and u32(k[1]) in template for k in recs[f][1])}
    guards = [f for f in base if is_guard(base[f]) and not SOLDIERS.search(ed(base[f])) and "Guard" in ed(base[f])]
    # who is named: the actor itself, or a base record placed at most a few times
    gset, bset, why = set(guards), {base[f] for f in guards}, collections.defaultdict(set)
    def scan(owner, sgn, a, v):
        if a in (b"EDID", b"FULL", b"OFST", b"MODT", b"NAM1", b"NAM2"): return
        loose = a in (b"VMAD", b"CTDA")
        for o in range(0, len(v) - 3, 1 if loose else 4):
            w = u32(v[o:o+4])
            if w in gset and w != owner or w in bset: why[w].add(f"{sgn.decode()}:{ed(owner) or '%08x' % owner}")
    for f, (r, _, _) in recs.items():
        if r.sig in (b"QUST", b"INFO", b"SCEN", b"PACK", b"FLST"):
            for a, v in S[f]: scan(f, r.sig, a, v)
        elif r.sig == b"REFR" and b"VMAD" in r.data[:4000] or r.sig == b"REFR" and r.flags & 0x40000:
            for a, v in subs(raw(r)):
                if a == b"VMAD": scan(f, r.sig, a, v)
    for m in DLC:                                   # the DLC's own users of base-game guards (Skyrim.esm IDs match)
        if m.lower() not in names: continue
        def dvisit(kids):
            for x in kids:
                if isinstance(x, G): dvisit(x.kids)
                elif x.sig in NAMERS or x.sig == b"REFR" and (b"VMAD" in x.data[:4000] or x.flags & 0x40000):
                    for a, v in subs(raw(x)):
                        if x.sig in NAMERS or a == b"VMAD": scan(x.fid, x.sig, a, v)
        dvisit(load(os.path.join(data, names[m.lower()]))[2])
    essential = {f for f in guards if f in why or base[f] in why or KEEP.search(ed(base[f])) or KEEP.search(ed(f))}
    groups = collections.defaultdict(list)
    for f in guards: groups[u32(get(f, b"XESP")) if get(f, b"XESP") else 0].append(f)
    def where(f):
        p = struct.unpack_from("<3f", get(f, b"DATA")); path = recs[f][1]
        return (path[0][1] if path[0][1] == b"CELL" else b"W", path[1][1] if path[0][1] == b"WRLD" else path[-1][1]), p
    def shift(f):
        n = ed(base[f]); return "night" if "Night" in n else "day" if "Day" in n else "any"
    def dist(a, b):
        (ca, pa), (cb, pb) = where(a), where(b); return math.dist(pa, pb) if ca == cb else 1e6
    kept, off, table = set(), [], []
    for g, m in sorted(groups.items()):
        m.sort(); e = [f for f in m if f in essential]
        if not g: kept.update(m); table.append((g, m, len(e), len(m))); continue
        want = max(len(e), math.ceil(len(m) * keep)); sel = list(e); left = [f for f in m if f not in essential]
        while len(sel) < want and left:
            c = collections.Counter(shift(f) for f in sel); tot = collections.Counter(shift(f) for f in m)
            s = min({shift(f) for f in left}, key=lambda s: ((c[s] + 1) / tot[s], s))
            f = max((f for f in left if shift(f) == s), key=lambda f: (min((dist(f, k) for k in sel), default=0), -f)); sel.append(f); left.remove(f)
        kept.update(sel); off += left; table.append((g, m, len(e), len(sel)))
    # output tree: the disabled actors inside copies of their cells / worldspaces
    text = {}
    def copy(f):
        r, path, src = recs[f]; out = b""
        for a, v in subs(raw(r)):
            if a in (b"XXXX", b"OFST"): continue
            if a == b"FULL" and src in MASTERS:
                if src not in text: text[src] = strings(data, src)
                v = text[src].get(u32(v), b"\0") if u32(v) else b"\0"
            out += sub(a, v)
        return r.sig + struct.pack("<III", len(out), r.flags & ~0x40000, f) + r.tail + out
    root = {}
    for f in sorted(off):
        node = root
        for gt, label, _ in recs[f][1]: node = node.setdefault((gt, label), {})
        r = recs[f][0]; out = b""
        for a, v in subs(raw(r)): out += sub(a, struct.pack("<II", 0x14, 1) if a == b"XESP" else v)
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
    hd = sub(b"HEDR", struct.pack("<fII", 1.7, count, 0x800)) + sub(b"CNAM", b"thin_guards.py\0")
    for m in MASTERS: hd += sub(b"MAST", m.encode() + b"\0") + sub(b"DATA", bytes(8))
    if master: hd += sub(b"ONAM", struct.pack(f"<{len(off)}I", *sorted(off)))   # the masters' placed actors overridden
    open(dst, "wb").write(b"TES4" + struct.pack("<III", len(hd), int(master), 0) + struct.pack("<IHH", 0, 43, 0) + hd + body)
    for g, m, e, k in table: print(f"{ed(g) or ('%08x' % g):42s} {ed(base[m[0]])[:34]:34s} guards {len(m):3d}  named {e:3d}  kept {k:3d}")
    print(f"town guards {len(guards)} (each civil-war side counted), named by the game {len(essential)}, kept {len(kept)}, disabled {len(off)} -> {dst} ({os.path.getsize(dst)} bytes)")
    return guards, essential, kept, off, why, base, ed

if __name__ == "__main__":
    a = sys.argv[1:]; keep = 1 / 3
    master = False
    while a[:1] in (["--keep"], ["--master"]):
        if a[0] == "--keep": keep = float(a[1]); a = a[2:]
        else: master = True; a = a[1:]
    if len(a) < 2: sys.exit(__doc__)
    main(a[0], a[1], a[2:], keep, master)
