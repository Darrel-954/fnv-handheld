#!/usr/bin/env python3
"""Build sysroot-aarch64-vk/: static glslang + SPIRV-Tools libraries and headers (Debian arm64 packages) for the Vulkan
renderer's run-time GLSL -> SPIR-V compiler (gfx_vk.cpp). Linked statically, so nothing extra goes to the device.

usage: python3 tools/fetch_vk_sysroot.py <out dir> [--suite bookworm] [--mirror https://deb.debian.org/debian] [--arch arm64|amd64]
(amd64: sysroot-x86_64-vk for the PC build's Vulkan pipeline tour, generic x86-64 code unlike a -v4 distribution's)
"""
import argparse
import io
import lzma
import shutil
import tarfile
import urllib.request
from pathlib import Path

PACKAGES = ['glslang-dev', 'spirv-tools']
WANT_LIBS = {'libglslang.a', 'libSPIRV.a', 'libMachineIndependent.a', 'libGenericCodeGen.a', 'libOSDependent.a',
             'libOGLCompiler.a', 'libglslang-default-resource-limits.a', 'libSPIRV-Tools-opt.a', 'libSPIRV-Tools.a'}
WANT_INC = ('glslang/',)


def fetch(url):
    with urllib.request.urlopen(url, timeout=120) as r:
        return r.read()


def ar_members(data):
    assert data[:8] == b'!<arch>\n', 'not a .deb'
    i = 8
    while i < len(data):
        name = data[i:i + 16].decode().strip().rstrip('/')
        size = int(data[i + 48:i + 58].decode().strip())
        yield name, data[i + 60:i + 60 + size]
        i += 60 + size + (size & 1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--suite', default='bookworm')
    ap.add_argument('--mirror', default='https://deb.debian.org/debian')
    ap.add_argument('--arch', default='arm64')
    a = ap.parse_args()
    out = Path(a.out)
    idx = lzma.decompress(fetch(f'{a.mirror}/dists/{a.suite}/main/binary-{a.arch}/Packages.xz')).decode()
    files = {}
    for block in idx.split('\n\n'):
        f = dict(l.split(': ', 1) for l in block.splitlines() if ': ' in l and not l.startswith(' '))
        if f.get('Package') in PACKAGES:
            files[f['Package']] = f['Filename']
    missing = set(PACKAGES) - set(files)
    if missing:
        raise SystemExit('not in the index: %s' % ', '.join(sorted(missing)))
    if out.exists():
        shutil.rmtree(out)
    (out / 'lib').mkdir(parents=True)
    (out / 'include').mkdir()
    for pkg in PACKAGES:
        deb = fetch(f'{a.mirror}/{files[pkg]}')
        print('  %s' % files[pkg].rsplit('/', 1)[-1])
        for name, body in ar_members(deb):
            if not name.startswith('data.tar'):
                continue
            mode = 'r:xz' if name.endswith('.xz') else 'r:zst' if name.endswith('.zst') else 'r:*'
            with tarfile.open(fileobj=io.BytesIO(body), mode=mode) as t:
                for m in t.getmembers():
                    if not m.isfile():
                        continue
                    p = m.name.lstrip('./')
                    base = p.rsplit('/', 1)[-1]
                    if base in WANT_LIBS and '/lib/' in '/' + p:
                        dst = out / 'lib' / base
                    elif p.startswith('usr/include/') and p[len('usr/include/'):].startswith(WANT_INC):
                        dst = out / 'include' / p[len('usr/include/'):]
                    else:
                        continue
                    dst.parent.mkdir(parents=True, exist_ok=True)
                    dst.write_bytes(t.extractfile(m).read())
    got = {p.name for p in (out / 'lib').iterdir()}
    if WANT_LIBS - got:
        raise SystemExit('missing libraries: %s' % ', '.join(sorted(WANT_LIBS - got)))
    print('%s: %d libraries, headers in include/glslang' % (out, len(got)))


if __name__ == '__main__':
    main()
