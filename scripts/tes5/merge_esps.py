#!/usr/bin/env python3
"""merge_esps.py [--master <game Data dir>] <plugin dir> <Plugins.txt> <out.esp>: merge the .esp files of a load order into one (last one wins,
as the game resolves overrides). Sources are only read. Limits, checked: the ESPs' masters must be prefixes of one
common list, IDs of new records must not collide, no strings files. verify_merge.py checks the result.
--master flags the output as a master, so the engine keeps placed objects in memory only while their cell is loaded. There
the engine revives deleted placed objects at 0,0,0 (docs/skyrim.md), so each becomes "initially disabled" instead: original
position from the masters at z -30000, enable parent = the player, opposite state (what xEdit calls undelete and disable)."""
import os, struct, sys, zlib
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from esplib import G, load, subs
CHILD = (1, 6, 7, 10)                      # group types that follow the record named by their label
# top-level groups in the Creation Kit's order (base objects before the cells that place them)
TOP = ("GMST KYWD LCRT AACT TXST GLOB CLAS FACT HDPT HAIR EYES RACE SOUN ASPC MGEF SCPT LTEX ENCH SPEL SCRL ACTI TACT "
       "ARMO BOOK CONT DOOR INGR LIGH MISC APPA STAT SCOL MSTT PWAT GRAS TREE CLDC FLOR FURN WEAP AMMO NPC_ LVLN KEYM ALCH "
       "IDLM COBJ PROJ HAZD SLGM LVLI WTHR CLMT SPGD RFCT REGN NAVI CELL WRLD DIAL QUST IDLE PACK CSTY LSCR LVSP ANIO WATR "
       "EFSH EXPL DEBR IMGS IMAD FLST PERK BPTD ADDN AVIF CAMS CPTH VTYP MATT IPCT IPDS ARMA ECZN LCTN MESG RGDL DOBJ LGTM "
       "MUSC FSTP FSTS SMBN SMQN SMEN DLBR MUST DLVW WOOP SHOU EQUP RELA SCEN ASTP OTFT ARTO MATO MOVT SNDR DUAL SNCT SOPM "
       "COLL CLFM REVB").split()

class Node:
    def __init__(s): s.recs = {}; s.groups = {}     # fid -> R; (type, label) -> (tail, Node)

def sub(t, d):
    if len(d) > 0xffff: return b"XXXX" + struct.pack("<HI", 4, len(d)) + t + b"\0\0" + d
    return t + struct.pack("<H", len(d)) + d

def fix(r, nm, own, shift, final):
    """payload edits: new-record IDs when the ESP has fewer masters than the merge; WRLD OFST (file offsets) dropped"""
    drop = r.sig == b"WRLD"
    if not drop and not shift: return
    z = r.flags & 0x40000
    raw = zlib.decompress(r.data[4:]) if z else r.data
    if not drop and not any(struct.pack("<I", f) in raw for f in own): return
    out = b""
    for t, d in subs(raw):
        if t == b"XXXX" or (drop and t == b"OFST"): continue
        if shift:
            if len(d) == 4 and struct.unpack("<I", d)[0] in own:
                d = struct.pack("<I", struct.unpack("<I", d)[0] & 0xffffff | final << 24)
            elif any(struct.pack("<I", f) in d for f in own):
                sys.exit(f"{nm}: {r.sig} {r.fid:08x} {t}: possible ID inside a struct, not handled")
        out += sub(t, d)
    if out != raw: r.data = struct.pack("<I", len(out)) + zlib.compress(out) if z else out

PLACED = (b"REFR", b"ACHR")
def disable_deleted(node, masters, data):
    """deleted placed objects -> initially disabled, far below the map; positions come from the masters"""
    dele = {}
    def go(n):
        for r in n.recs.values():
            if r.sig in PLACED and r.flags & 0x20: dele[r.fid] = r
        for _, c in n.groups.values(): go(c)
    go(node)
    names, pos = {f.lower(): f for f in os.listdir(data)}, {}
    for idx, m in enumerate(masters):
        path = os.path.join(data, names[m.lower()]); b = open(path, "rb").read(); hdr, mm, _ = load(path, tree=False)
        # this master's own file index -> index in the merge's master list
        remap = [[x.lower() for x in masters].index(x.lower()) if x.lower() in [y.lower() for y in masters] else None for x in mm] + [idx]
        def scan(p, e):
            while p < e:
                n, f, fid = struct.unpack_from("<III", b, p + 4)
                if b[p:p+4] == b"GRUP": scan(p + 24, p + n); p += n; continue
                if b[p:p+4] in PLACED:
                    i = remap[min(fid >> 24, len(mm))]
                    k = None if i is None else fid & 0xffffff | i << 24
                    if k in dele:
                        d = b[p+24:p+24+n]
                        for t, v in subs(zlib.decompress(d[4:]) if f & 0x40000 else d):
                            if t == b"DATA": pos[k] = v
                p += 24 + n
        scan(24 + struct.unpack_from("<I", b, 4)[0], len(b))
    lost = [f"{f:08x}" for f in dele if f not in pos]
    if lost: sys.exit(f"no original position for {len(lost)} deleted objects: {lost[:5]}")
    for f, r in dele.items():
        raw = zlib.decompress(r.data[4:]) if r.flags & 0x40000 else r.data
        name = next(v for t, v in subs(raw) if t == b"NAME"); p = bytearray(pos[f]); struct.pack_into("<f", p, 8, -30000.0)
        r.flags = r.flags & ~0x40020 | 0x800
        r.data = sub(b"NAME", name) + sub(b"XESP", struct.pack("<II", 0x14, 1)) + sub(b"DATA", bytes(p))
    print(f"{len(dele)} deleted placed objects -> initially disabled")

def main(d, order, dst, data=None):
    files = {f.lower(): f for f in os.listdir(d)}
    names = [l.strip().lstrip("*") for l in open(order)]
    names = [n for n in names if n.lower().endswith(".esp") and n.lower() != os.path.basename(dst).lower()]
    plug = [(n, *load(os.path.join(d, files[n.lower()]))) for n in names]
    masters = max((p[2] for p in plug), key=len)
    root, used = Node(), {}
    for n, h, m, tree in plug:
        if [x.lower() for x in m] != [x.lower() for x in masters[:len(m)]]: sys.exit(f"{n}: masters {m} are no prefix of {masters}")
        if h.flags & 0x80: sys.exit(f"{n}: localized")
        own = set()
        def collect(k):
            for x in k:
                if isinstance(x, G): collect(x.kids)
                elif x.fid >> 24 >= len(m): own.add(x.fid)
        collect(tree)
        for f in own:
            if used.setdefault(f & 0xffffff, n) != n: sys.exit(f"new ID {f:08x} in {n} and {used[f & 0xffffff]}")
        shift = len(m) != len(masters)
        def add(node, k):
            for x in k:
                if isinstance(x, G): add(node.groups.setdefault((x.gt, x.label), (x.tail, Node()))[1], x.kids)
                else:
                    fix(x, n, own, shift, len(masters))
                    if x.fid in own: x.fid = x.fid & 0xffffff | len(masters) << 24
                    node.recs[x.fid] = x
        add(root, tree)
    if data: disable_deleted(root, masters, data)
    count, onam = 0, []                                 # ONAM: the masters' placed objects this file overrides
    def grp(key, tail, node):
        nonlocal count
        count += 1; body = emit(node)
        if key[0] in (8, 9): onam.extend(f for f in node.recs if f >> 24 < len(masters))
        return b"GRUP" + struct.pack("<I", len(body) + 24) + key[1] + struct.pack("<I", key[0]) + tail + body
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
    body = emit(root)
    nxt = max([0x800, *used]) + 1
    hd = sub(b"HEDR", struct.pack("<fII", 1.7, count, nxt)) + sub(b"CNAM", b"merge_esps.py\0")
    for m in masters: hd += sub(b"MAST", m.encode("cp1252") + b"\0") + sub(b"DATA", bytes(8))
    if data: hd += sub(b"ONAM", struct.pack(f"<{len(onam)}I", *sorted(onam)))
    hd += sub(b"INTV", struct.pack("<I", 1))
    with open(dst, "wb") as f: f.write(b"TES4" + struct.pack("<III", len(hd), int(bool(data)), 0) + plug[0][1].tail + hd + body)
    print(f"{len(plug)} plugins -> {dst}: {count} records+groups, {len(used)} new IDs, {os.path.getsize(dst)/1e6:.1f} MB "
          f"(sources {sum(os.path.getsize(os.path.join(d, files[n.lower()])) for n in names)/1e6:.1f} MB)")

if __name__ == "__main__":
    a = sys.argv[1:]; data = None
    if a[:1] == ["--master"]: data = a[1]; a = a[2:]
    if len(a) != 3: sys.exit(__doc__)
    main(*a, data)
