# nifdec_bsa.py (2027-01-01): a copy of a version-104 BSA with its static meshes decimated (nifdec.py); every other
# file copied unchanged with the same compression. Header layout as tools/mobile_archives.py (sizes/offsets patched).
# usage: python3 nifdec_bsa.py <src.bsa> <dst.bsa> [ratio 0.25] [error 0.01]   (FNV_JOBS: worker processes)
import os, struct, sys, time, zlib, collections
from concurrent.futures import ProcessPoolExecutor
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import nifdec
F_COMPRESSED, F_EMBED_NAMES, SIZE_TOGGLE = 0x4, 0x100, 0x40000000
RATIO, ERR = 0.25, 0.01
def convert(job):
    raw, compressed, prefix_len, path, ratio, err = job
    if not path.endswith('.nif'): return raw, None
    prefix, body = raw[:prefix_len], raw[prefix_len:]
    data = zlib.decompress(body[4:]) if compressed else body
    st = collections.Counter()
    try: new = nifdec.decimate_nif(data, ratio, err, st)
    except Exception as e: return raw, {'errors': 1}
    if new is data: return raw, dict(st)
    if compressed: return prefix + struct.pack('<I', len(new)) + zlib.compress(new, 6), dict(st)
    return prefix + new, dict(st)
def main():
    src, dst = sys.argv[1], sys.argv[2]
    ratio = float(sys.argv[3]) if len(sys.argv) > 3 else RATIO; err = float(sys.argv[4]) if len(sys.argv) > 4 else ERR
    t0 = time.time(); total = collections.Counter()
    with open(src, 'rb') as f, ProcessPoolExecutor(int(os.environ['FNV_JOBS']) if os.environ.get('FNV_JOBS') else None) as pool:
        magic, ver, off, flags, nfold, nfile, foldlen, filelen, fileflags = struct.unpack('<4sIIIIIIII', f.read(36))
        assert magic == b'BSA\0' and ver == 104
        folders = [struct.unpack('<QII', f.read(16)) for _ in range(nfold)]
        files = []
        for _, count, _ in folders:
            name = f.read(f.read(1)[0])[:-1].decode('cp1252') if flags & 1 else ''
            for _ in range(count):
                pos = f.tell(); h, size, offset = struct.unpack('<QII', f.read(16))
                comp = bool(flags & F_COMPRESSED) != bool(size & SIZE_TOGGLE)
                files.append({'rec': pos, 'size': size & ~SIZE_TOGGLE, 'toggle': size & SIZE_TOGGLE, 'offset': offset, 'compressed': comp, 'folder': name.lower()})
        names = f.read(filelen).split(b'\0') if flags & 2 else []
        for rec, nm in zip(files, names): rec['path'] = rec['folder'] + '\\' + nm.decode('cp1252').lower()
        data_start = min(r['offset'] for r in files)
        f.seek(0); header = bytearray(f.read(data_start))
        order = sorted(files, key=lambda r: r['offset'])
        tmp = dst + '.tmp'
        with open(tmp, 'wb') as o:
            o.write(header); at = data_start
            for i in range(0, len(order), 256):
                part = order[i:i + 256]; jobs = []
                for rec in part:
                    f.seek(rec['offset']); raw = f.read(rec['size'])
                    jobs.append((raw, rec['compressed'], 1 + raw[0] if flags & F_EMBED_NAMES else 0, rec['path'], ratio, err))
                for rec, (new, st) in zip(part, pool.map(convert, jobs, chunksize=4)):
                    struct.pack_into('<II', header, rec['rec'] + 8, len(new) | rec['toggle'], at)
                    o.write(new); at += len(new)
                    if st: total.update(st)
                if (i // 256) % 20 == 19: print(f'  {min(i + 256, len(order))} / {len(order)} files, {time.time() - t0:.0f} s', flush=True)
            o.seek(0); o.write(header)
    os.replace(tmp, dst)
    print(f'{os.path.basename(src)}: {os.path.getsize(src) / 1e6:.0f} MB -> {os.path.getsize(dst) / 1e6:.0f} MB in {time.time() - t0:.0f} s; {dict(total)}')
if __name__ == '__main__': main()
