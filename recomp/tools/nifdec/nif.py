# nif.py: Skyrim LE / FO3 / FNV NIF (20.2.0.7; BS version 83 or 34) header + raw blocks, and a NiTriShapeData codec
# (NiTriStripsData converts to a triangle list: TriShapeData.from_strips).
import struct
class Nif:
    def __init__(self, b):
        self.b = b; p = b.index(b'\n') + 1
        self.headline = b[:p]
        self.version, self.endian, self.user, nb = struct.unpack_from('<IBII', b, p); p += 13
        self.bsver = struct.unpack_from('<I', b, p)[0]; p += 4
        self.bs_strings = []
        for _ in range(3):
            n = b[p]; self.bs_strings.append(b[p + 1:p + 1 + n]); p += 1 + n
        nt = struct.unpack_from('<H', b, p)[0]; p += 2
        self.types = []
        for _ in range(nt):
            n = struct.unpack_from('<I', b, p)[0]; self.types.append(b[p + 4:p + 4 + n].decode('latin1')); p += 4 + n
        self.type_idx = list(struct.unpack_from('<%dH' % nb, b, p)); p += 2 * nb
        sizes = list(struct.unpack_from('<%dI' % nb, b, p)); p += 4 * nb
        ns, self.maxlen = struct.unpack_from('<II', b, p); p += 8
        self.strings = []
        for _ in range(ns):
            n = struct.unpack_from('<I', b, p)[0]; self.strings.append(b[p + 4:p + 4 + n]); p += 4 + n
        ng = struct.unpack_from('<I', b, p)[0]; p += 4
        self.groups = list(struct.unpack_from('<%dI' % ng, b, p)); p += 4 * ng
        self.blocks = []
        for s in sizes: self.blocks.append(b[p:p + s]); p += s
        self.footer = b[p:]
    def tname(self, i): return self.types[self.type_idx[i] & 0x7fff]
    def write(self):
        o = [self.headline, struct.pack('<IBII', self.version, self.endian, self.user, len(self.blocks)), struct.pack('<I', self.bsver)]
        for s in self.bs_strings: o.append(bytes([len(s)]) + s)
        o.append(struct.pack('<H', len(self.types)))
        for t in self.types: o.append(struct.pack('<I', len(t)) + t.encode('latin1'))
        o.append(struct.pack('<%dH' % len(self.blocks), *self.type_idx))
        o.append(struct.pack('<%dI' % len(self.blocks), *[len(x) for x in self.blocks]))
        o.append(struct.pack('<II', len(self.strings), self.maxlen))
        for s in self.strings: o.append(struct.pack('<I', len(s)) + s)
        o.append(struct.pack('<I', len(self.groups)) + struct.pack('<%dI' % len(self.groups), *self.groups))
        o += self.blocks; o.append(self.footer)
        return b''.join(o)

class TriShapeData:
    """NiTriShapeData (NiGeometryData + NiTriBasedGeomData), 20.2.0.7 BS 83 / 34: parse() and build()"""
    def __init__(self, blk, bsver=83, strips=False):
        b = blk; p = 0; self.bsver = bsver
        self.group, nv, self.keep, self.comp, hasv = struct.unpack_from('<iHBBB', b, p); p += 9
        self.nv = nv
        self.verts = b[p:p + 12 * nv] if hasv else None; p += 12 * nv if hasv else 0
        if bsver > 34: self.vflags, self.matcrc, hasn = struct.unpack_from('<HIB', b, p); p += 7
        else: (self.vflags, hasn), self.matcrc = struct.unpack_from('<HB', b, p), None; p += 3
        self.norms = b[p:p + 12 * nv] if hasn else None; p += 12 * nv if hasn else 0
        self.tans = self.bitans = None
        if hasn and self.vflags & 0x1000:
            self.tans = b[p:p + 12 * nv]; p += 12 * nv
            self.bitans = b[p:p + 12 * nv]; p += 12 * nv
        self.center_radius = b[p:p + 16]; p += 16
        hasc = b[p]; p += 1
        self.colors = b[p:p + 16 * nv] if hasc else None; p += 16 * nv if hasc else 0
        self.nuv = self.vflags & 1
        self.uvs = []
        for _ in range(self.nuv): self.uvs.append(b[p:p + 8 * nv]); p += 8 * nv
        self.consistency, self.addl = struct.unpack_from('<Hi', b, p); p += 6
        self.ntri = struct.unpack_from('<H', b, p)[0]; p += 2
        if strips:                                  # NiTriStripsData: strips -> a triangle list (degenerates dropped)
            ns = struct.unpack_from('<H', b, p)[0]; p += 2
            lens = struct.unpack_from('<%dH' % ns, b, p); p += 2 * ns
            haspts = b[p]; p += 1
            tris = []
            if haspts:
                for L in lens:
                    pts = struct.unpack_from('<%dH' % L, b, p); p += 2 * L
                    for i in range(L - 2):
                        a, c, d = (pts[i], pts[i + 1], pts[i + 2]) if i % 2 == 0 else (pts[i + 1], pts[i], pts[i + 2])
                        if a != c and c != d and a != d: tris += (a, c, d)
            self.tris = struct.pack('<%dH' % len(tris), *tris) if tris else None
            self.ntri = len(tris) // 3; self.npts = len(tris); self.match = []
            self.size = p
            assert p == len(blk), 'NiTriStripsData parse: %d of %d bytes' % (p, len(blk))
            return
        self.npts, hast = struct.unpack_from('<IB', b, p); p += 5
        self.tris = b[p:p + 6 * self.ntri] if hast else None; p += 6 * self.ntri if hast else 0
        nmg = struct.unpack_from('<H', b, p)[0]; p += 2
        self.match = []
        for _ in range(nmg):
            k = struct.unpack_from('<H', b, p)[0]; self.match.append(b[p:p + 2 + 2 * k]); p += 2 + 2 * k
        self.size = p
        assert p == len(blk), 'NiTriShapeData parse: %d of %d bytes' % (p, len(blk))
    def build(self):
        nv = self.nv
        o = [struct.pack('<iHBBB', self.group, nv, self.keep, self.comp, 1 if self.verts is not None else 0)]
        if self.verts is not None: o.append(self.verts)
        if self.bsver > 34: o.append(struct.pack('<HIB', self.vflags, self.matcrc, 1 if self.norms is not None else 0))
        else: o.append(struct.pack('<HB', self.vflags, 1 if self.norms is not None else 0))
        if self.norms is not None:
            o.append(self.norms)
            if self.vflags & 0x1000: o += [self.tans, self.bitans]
        o.append(self.center_radius)
        o.append(bytes([1 if self.colors is not None else 0]))
        if self.colors is not None: o.append(self.colors)
        o += self.uvs
        o.append(struct.pack('<Hi', self.consistency, self.addl))
        o.append(struct.pack('<H', self.ntri))
        o.append(struct.pack('<IB', self.ntri * 3 if self.tris is not None else self.npts, 1 if self.tris is not None else 0))
        if self.tris is not None: o.append(self.tris)
        o.append(struct.pack('<H', len(self.match))); o += self.match
        return b''.join(o)
