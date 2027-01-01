# nifdec.py (2027-01-01): decimate the static meshes of a Skyrim LE / Fallout 3 / New Vegas NIF (build.sh runs it on
# the player's own mesh archive through nifdec_bsa.py; the output is game-derived and stays on the player's PC). For every NiTriShapeData used only by NiTriShape / BSLODTriShape blocks without a skin:
# meshoptimizer simplify (open edges locked: modular pieces and UV seams keep their edges), target --ratio of the
# triangles within --error of the mesh size, BSLODTriShape ranges (LOD0/1/2 sizes, consecutive) each on their own;
# then vertex cache order and a vertex fetch remap, so unused vertices go and every array shrinks. Whole files are
# left alone when they hold skinning, morphing, particle mesh emitters or extra per-vertex data.
import struct, array, sys
sys.path.insert(0, __import__('os').path.dirname(__import__('os').path.abspath(__file__)))
import nif, mopt

SKIP_TYPES = {'NiSkinInstance', 'BSDismemberSkinInstance', 'NiSkinData', 'NiSkinPartition', 'NiGeomMorpherController',
              'NiMorphData', 'NiPSysMeshEmitter', 'NiAdditionalGeometryData', 'BSPackedAdditionalGeometryData'}
SKIP_STRIPS_83 = {'NiTriStrips', 'NiTriStripsData'}   # Skyrim: strips left alone; FO3/FNV (BS 34): converted to lists
# FNV_NIFDEC_KEEP_STRIPS=1 (build.sh, Skyrim): files with strips are left alone whatever their version (Skyrim's archive
# holds a few BS 34 files; the tested Skyrim archive kept them as they were)
KEEP_STRIPS = __import__('os').environ.get('FNV_NIFDEC_KEEP_STRIPS') == '1'


def shape_fields(blk, bsver=83):
    """NiTriShape / BSLODTriShape / NiTriStrips (20.2.0.7 BS 83 or 34): data ref, skin ref, the BSLOD sizes offset"""
    p = 4                                           # name
    nex = struct.unpack_from('<I', blk, p)[0]; p += 4 + 4 * nex
    p += 4                                          # controller
    p += 4 + 12 + 36 + 4                            # flags (u32 for BS > 26), translation, rotation, scale
    if bsver <= 34:                                 # property list (gone in Skyrim)
        npr = struct.unpack_from('<I', blk, p)[0]; p += 4 + 4 * npr
    p += 4                                          # collision
    data_at = p; data, skin = struct.unpack_from('<ii', blk, p); p += 8
    nm = struct.unpack_from('<I', blk, p)[0]; p += 4 + 8 * nm + 4 + 1
    if bsver > 34: p += 8                           # shader, alpha properties
    if p > len(blk): raise struct.error('shape block too short')
    return data, skin, p                            # p: BSLODTriShape's 3 sizes start here


def decimate_data(t, ranges, ratio, err):
    """t: TriShapeData; ranges: [(first triangle, count)] simplified separately. Returns new range counts or None"""
    idx_all = array.array('H', t.tris)
    pos = array.array('f', t.verts)
    out = []; counts = []
    for first, cnt in ranges:
        seg = array.array('I', idx_all[3 * first:3 * (first + cnt)])
        if cnt < 32:
            out.append(seg); counts.append(cnt); continue
        target = max(3, int(len(seg) * ratio) // 3 * 3)
        s, _ = mopt.simplify(seg, pos, t.nv, target, err, mopt.LOCK_BORDER)
        if len(s) < 3: s = seg
        s = mopt.vcache(s, t.nv)
        out.append(s); counts.append(len(s) // 3)
    idx = array.array('I')
    for s in out: idx.extend(s)
    if len(idx) >= len(idx_all): return None
    remap, nnew = mopt.fetch_remap(idx, t.nv)       # old vertex -> new (0xffffffff: unused)
    inv = [0] * nnew
    for old in range(t.nv):
        n = remap[old]
        if n != 0xffffffff: inv[n] = old
    def pick(raw, size):
        if raw is None: return None
        return b''.join(raw[size * o:size * o + size] for o in inv)
    t.verts = pick(t.verts, 12); t.norms = pick(t.norms, 12)
    if t.tans is not None: t.tans = pick(t.tans, 12); t.bitans = pick(t.bitans, 12)
    t.colors = pick(t.colors, 16); t.uvs = [pick(u, 8) for u in t.uvs]
    t.nv = nnew
    t.tris = array.array('H', (remap[i] for i in idx)).tobytes()
    t.ntri = len(idx) // 3
    t.match = []                                    # vertex match groups name old vertices
    return counts


def decimate_nif(b, ratio=0.25, err=0.01, stats=None):
    try:
        n = nif.Nif(b)
    except Exception:
        return b
    types = set(n.types)
    bsver = n.bsver
    if types & SKIP_TYPES or ((bsver > 34 or KEEP_STRIPS) and types & SKIP_STRIPS_83):
        if stats is not None: stats['skipped files'] += 1
        return b
    users = {}                                      # data block -> [(shape block, kind, sizes offset)]
    for i in range(len(n.blocks)):
        tn = n.tname(i)
        if tn in ('NiTriShape', 'BSLODTriShape', 'NiTriStrips'):
            try: data, skin, lod_at = shape_fields(n.blocks[i], bsver)
            except struct.error: return b
            if skin != -1 or data < 0: return b
            users.setdefault(data, []).append((i, tn, lod_at))
    changed = False
    for data, us in users.items():
        dt = n.tname(data)
        if dt not in ('NiTriShapeData', 'NiTriStripsData'): continue
        strips = dt == 'NiTriStripsData'
        if strips and any(u[1] != 'NiTriStrips' for u in us): continue
        try: t = nif.TriShapeData(n.blocks[data], bsver, strips)
        except Exception: continue
        if t.tris is None or t.verts is None or t.addl != -1 or t.ntri < 32: continue
        lods = [u for u in us if u[1] == 'BSLODTriShape']
        if lods and len(us) > 1: continue           # a BSLOD's data shared with another shape: leave it
        if lods:
            si, _, at = lods[0]
            sizes = list(struct.unpack_from('<3I', n.blocks[si], at))
            if sum(sizes) != t.ntri: continue
            ranges = []; first = 0
            for s in sizes: ranges.append((first, s)); first += s
        else:
            ranges = [(0, t.ntri)]
        before_v, before_t = t.nv, t.ntri
        counts = decimate_data(t, ranges, ratio, err)
        if counts is None: continue
        n.blocks[data] = t.build()
        if strips:                                  # the strips became a list: NiTriStrips -> NiTriShape, data likewise
            for nm in ('NiTriShape', 'NiTriShapeData'):
                if nm not in n.types: n.types.append(nm)
            n.type_idx[data] = n.types.index('NiTriShapeData')
            for si, _, _ in us: n.type_idx[si] = n.types.index('NiTriShape')
            if stats is not None: stats['strips converted'] += 1
        if lods:
            blk = bytearray(n.blocks[si]); struct.pack_into('<3I', blk, at, *counts); n.blocks[si] = bytes(blk)
        changed = True
        if stats is not None:
            stats['meshes'] += 1; stats['tri before'] += before_t; stats['tri after'] += t.ntri
            stats['vert before'] += before_v; stats['vert after'] += t.nv
    if not changed: return b
    if stats is not None: stats['files'] += 1
    return n.write()


if __name__ == '__main__':
    import collections
    st = collections.Counter()
    for fn in sys.argv[1:]:
        b = open(fn, 'rb').read(); o = decimate_nif(b, stats=st)
        print(fn.split('/')[-1], len(b), '->', len(o))
    print(dict(st))
