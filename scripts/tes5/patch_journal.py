#!/usr/bin/env python3
"""patch_journal.py <Skyrim - Interface.bsa> <out quest_journal.swf>

Adds the port's options to Skyrim's System > Settings > Display list. Reads the player's own Interface archive,
takes interface/exported/quest_journal.gfx (the Journal movie, Scaleform GFX), inserts the port's entries at the end of the
Display list in its ActionScript (OptionsListsPanel: the list is built from {text, movieType, options} objects, then
GameDelegate.call("RequestDisplayOptions") has the game fill ID / value / defaultVal), and writes the movie
uncompressed. Installed as Data/Interface/quest_journal.swf, a loose file the game loads ahead of the archived .gfx
(BSScaleformManager tries Interface/<name>.swf first). The game side (tes5_hooks.cpp) gives the new entries IDs from
1000 up and handles their OptionChange calls (port.ini). The output is made from the player's game files: never
commit or share it.
"""
import struct, sys, zlib

ENTRIES = [   # (label, movieType 0 slider / 1 stepper / 2 on-off, options) in menu order, appended after the game's 13
    ("Resolution (next start)", 1, ["640x480", "480x360", "400x300", "320x240"]),
    ("Interface Size (next start)", 1, ["Normal", "Large"]),
    ("FPS Limit", 1, ["20", "30", "60"]),
    ("FPS Counter", 2, None),
    ("Draw Distance", 1, ["Full", "Far", "Medium", "Near", "Very Near"]),
    ("Renderer (next start)", 1, ["OpenGL ES", "Vulkan"]),
    ("Extra Worker Thread", 2, None),
    ("Interior Lighting", 1, ["Full", "Fast"]),
    ("Texture Size", 1, ["Large", "Medium", "Small"]),
    ("Specular", 2, None),
]
GAME_COUNT = 13

def bsa_file(path, want):
    d = open(path, 'rb').read()
    magic, ver, off, flags, nfold, nfile, lfold, lfile, fflags = struct.unpack_from('<4sIIIIIIII', d, 0)
    if magic != b'BSA\0': sys.exit('not a BSA: ' + path)
    comp = bool(flags & 4); names_in = bool(flags & 0x100)
    p = off; counts = []
    for i in range(nfold):
        h, cnt, o = struct.unpack_from('<QII', d, p); p += 16; counts.append(cnt)
    files = []
    for cnt in counts:
        n = d[p]; folder = d[p + 1:p + n].rstrip(b'\0').decode(); p += 1 + n
        for j in range(cnt):
            h, sz, o = struct.unpack_from('<QII', d, p); p += 16; files.append((folder, sz, o))
    names = d[p:p + lfile].split(b'\0')
    for i, (folder, sz, o) in enumerate(files):
        if (folder + '\\' + names[i].decode()).lower() != want: continue
        cc = comp ^ bool(sz & 0x40000000); sz &= 0x3fffffff
        if names_in: k = d[o]; o += 1 + k; sz -= 1 + k
        return zlib.decompress(d[o + 4:o + sz]) if cc else d[o:o + sz]
    sys.exit(want + ' not found in ' + path)

def s0(x): return b'\x00' + x.encode('latin1') + b'\x00'          # push item: string
def i7(v): return b'\x07' + struct.pack('<i', v)                 # push item: int32
def push(items): return b'\x96' + struct.pack('<H', len(items)) + items

def entry_code(label, mt, options):
    if options is None:
        return push(s0('text') + s0(label) + s0('movieType') + i7(mt) + i7(2)) + b'\x43'          # initObject
    items = s0('text') + s0(label) + s0('movieType') + i7(mt) + s0('options')
    items += b''.join(s0(o) for o in reversed(options)) + i7(len(options))   # initArray: the last pushed is item 0
    return push(items) + b'\x42' + push(i7(3)) + b'\x43'

def actions(d, a, b):
    """(position, opcode, header length, payload) for every action in [a, b)"""
    p = a
    while p < b:
        op = d[p]
        if op >= 0x80:
            ln = struct.unpack_from('<H', d, p + 1)[0]; yield p, op, 3 + ln, d[p + 3:p + 3 + ln]; p += 3 + ln
        else:
            yield p, op, 1, b''; p += 1

def push_values(pl, pool):
    """a push action's items as Python values (strings through the block's constant pool)"""
    q = 0; out = []
    while q < len(pl):
        t = pl[q]; q += 1
        if t == 0: e = pl.index(b'\0', q); out.append(pl[q:e].decode('latin1')); q = e + 1
        elif t == 1: out.append(struct.unpack_from('<f', pl, q)[0]); q += 4
        elif t in (2, 3): out.append(None)
        elif t == 4: out.append(('reg', pl[q])); q += 1
        elif t == 5: out.append(bool(pl[q])); q += 1
        elif t == 6: out.append(struct.unpack_from('<d', pl[q + 4:q + 8] + pl[q:q + 4], 0)[0]); q += 8
        elif t == 7: out.append(struct.unpack_from('<i', pl, q)[0]); q += 4
        elif t == 8: out.append(pool[pl[q]]); q += 1
        elif t == 9: out.append(pool[struct.unpack_from('<H', pl, q)[0]]); q += 2
        else: raise ValueError('push type %d' % t)
    return out

def main():
    if len(sys.argv) != 3: sys.exit(__doc__)
    gfx = bsa_file(sys.argv[1], 'interface\\exported\\quest_journal.gfx')
    sig, ver = gfx[:3], gfx[3]
    body = zlib.decompress(gfx[8:]) if sig[:1] in (b'C',) else gfx[8:]
    d = bytearray(b'GFX' + bytes([ver]) + struct.pack('<I', 8 + len(body)) + body)
    # tags, keeping the chain of enclosing sprites for each DoInitAction / DoAction
    nbits = d[8] >> 3; p0 = 8 + (5 + 4 * nbits + 7) // 8 + 4
    blocks = []
    def walk(p, end, parents):
        while p < end:
            hdr = p; cl = struct.unpack_from('<H', d, p)[0]; p += 2; code, ln = cl >> 6, cl & 63; longf = False
            if ln == 63: ln = struct.unpack_from('<I', d, p)[0]; p += 4; longf = True
            if code == 0: break
            if code == 39: walk(p + 4, p + ln, parents + [(hdr, longf)])
            if code in (12, 59): blocks.append((p + (2 if code == 59 else 0), p + ln, parents + [(hdr, longf)]))
            p += ln
    walk(p0, len(d), [])
    key = s0('$General Subtitles')
    blk = next((x for x in blocks if key in d[x[0]:x[1]]), None)
    if not blk: sys.exit('Display list not found (an unexpected quest_journal version)')
    a, b, chain = blk
    acts = list(actions(d, a, b))
    pool = []
    if acts and acts[0][1] == 0x88:
        pl = acts[0][3]; pool = [x.decode('latin1') for x in pl[2:].split(b'\0')[:struct.unpack_from('<H', pl, 0)[0]]]
    vals = {p: push_values(pl, pool) for p, op, hl, pl in acts if op == 0x96}
    ins = next(p for p in vals if vals[p][:2] == ['text', '$General Subtitles'])
    # the list's element count: the first "push 13" after the $Brightness entry (patched in place: same size)
    br = next(p for p in vals if vals[p][:2] == ['text', '$Brightness'])
    cnt = next(p for p in sorted(vals) if p > br and vals[p] == [GAME_COUNT])
    if d[cnt + 3] != 7: sys.exit('the list count is not an int32 push (unexpected)')
    new = b''.join(entry_code(*e) for e in reversed(ENTRIES))      # pushed first = last in the list
    n = len(new)
    struct.pack_into('<i', d, cnt + 4, GAME_COUNT + len(ENTRIES))
    # branches and function bodies that span the insertion point
    fixes = []
    for p, op, hl, pl in acts:
        if op in (0x99, 0x9d):                                       # jump / if: offset from the next action
            src = p + 5; off = struct.unpack_from('<h', pl, 0)[0]; tgt = src + off
            nsrc = src + n if src > ins else src
            ntgt = tgt + n if tgt > ins else tgt
            if ntgt - nsrc != off: fixes.append(('h', p + 3, ntgt - nsrc))
        elif op in (0x8e, 0x9b):                                     # defineFunction(2): codeSize closes the header
            size = struct.unpack_from('<H', pl, len(pl) - 2)[0]; start = p + hl
            if start <= ins < start + size: fixes.append(('H', p + hl - 2, size + n))
        elif op == 0x94:                                             # with: block size
            size = struct.unpack_from('<H', pl, 0)[0]; start = p + hl
            if start <= ins < start + size: fixes.append(('H', p + 3, size + n))
    for fmt, at, v in fixes:
        if not (-32768 <= v <= 65535): sys.exit('branch out of range')
        struct.pack_into('<' + fmt, d, at, v)
    for hdr, longf in chain:                                         # the DoInitAction and its enclosing sprites
        if not longf: sys.exit('short tag header in the chain (unexpected)')
        struct.pack_into('<I', d, hdr + 2, struct.unpack_from('<I', d, hdr + 2)[0] + n)
    d[ins:ins] = new
    struct.pack_into('<I', d, 4, len(d))
    open(sys.argv[2], 'wb').write(d)
    print('patched quest_journal: %d entries added to the Display list (%d bytes, %d branch/size fixes) -> %s'
          % (len(ENTRIES), n, len(fixes), sys.argv[2]))

if __name__ == '__main__':   # (thin_guards.py imports bsa_file from here)
    main()
