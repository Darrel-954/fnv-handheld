#!/usr/bin/env python3
"""Build sysroot-aarch64-panfrost/: the aarch64 SDL2 / EGL / GLESv2 libraries and headers the graphics build links
against, taken from Debian's arm64 packages (no device needed). Only sonames matter at run time: the device's own
libSDL2-2.0.so.0, libEGL.so.1 and libGLESv2.so.2 (Mali blob or Mesa/Panfrost) are used when the game runs.

usage: python3 setup/fetch_sysroot.py <out dir> [--suite bookworm] [--mirror https://deb.debian.org/debian]
"""
import argparse
import io
import lzma
import shutil
import tarfile
import urllib.request
from pathlib import Path

PACKAGES = ['libsdl2-2.0-0', 'libsdl2-dev', 'libegl1', 'libegl-dev', 'libgles2', 'libgles-dev', 'libglvnd0',
            'libglvnd-dev', 'libgl-dev']
WANT_LIBS = {'libSDL2-2.0.so.0', 'libEGL.so.1', 'libGLESv2.so.2', 'libGLdispatch.so.0'}
WANT_INC = ('SDL2/', 'EGL/', 'GLES2/', 'GLES3/', 'KHR/')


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
    a = ap.parse_args()
    out = Path(a.out)
    idx = lzma.decompress(fetch(f'{a.mirror}/dists/{a.suite}/main/binary-arm64/Packages.xz')).decode()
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
            with tarfile.open(fileobj=io.BytesIO(body)) as t:
                for m in t.getmembers():
                    p = m.name.lstrip('./')
                    inc = p[12:] if p.startswith('usr/include/') else ''
                    if inc.startswith('aarch64-linux-gnu/'):     # multiarch headers (SDL2/_real_SDL_config.h)
                        inc = inc[18:]
                    if inc.startswith(WANT_INC) and m.isfile():
                        dst = out / 'include' / inc
                        dst.parent.mkdir(parents=True, exist_ok=True)
                        dst.write_bytes(t.extractfile(m).read())
                    elif p.startswith('usr/lib/aarch64-linux-gnu/') and '/' not in p[26:]:
                        base = p[26:]
                        if any(base == w or base.startswith(w + '.') for w in WANT_LIBS):
                            if m.isfile():
                                (out / 'lib' / base).write_bytes(t.extractfile(m).read())
    # the real files carry full versions (libSDL2-2.0.so.0.2600.5): link the sonames and the -l names to them
    for w in WANT_LIBS:
        real = sorted(f for f in (out / 'lib').iterdir() if f.name.startswith(w))
        if not real:
            raise SystemExit('missing %s' % w)
        if not (out / 'lib' / w).exists():
            (out / 'lib' / w).symlink_to(real[-1].name)
    for dev, so in (('libSDL2.so', 'libSDL2-2.0.so.0'), ('libEGL.so', 'libEGL.so.1'), ('libGLESv2.so', 'libGLESv2.so.2')):
        if not (out / 'lib' / dev).exists():
            (out / 'lib' / dev).symlink_to(so)
    print('sysroot ready: %s' % out)


if __name__ == '__main__':
    main()
