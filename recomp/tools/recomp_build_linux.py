#!/usr/bin/env python3
"""Build the Linux version of the whole-game recompiler: out/recomp/recomp_NN.cpp (tools/recomp.py), the portable
runtime + PAL, and port/recomp/host_linux.cpp, for a 32-bit process. The default target is armhf (ROCKNIX handhelds,
Cortex-A53), cross-compiled with clang against the Arm GNU toolchain's sysroot and libstdc++.

The binary is linked above the exe's image (0x00400000-0x0140d000), which host_linux.cpp maps at its own addresses.
A shard whose source, headers and flags are unchanged keeps its object.

env: FNV_ARM_TC   the Arm GNU toolchain folder (arm-gnu-toolchain-*-x86_64-arm-none-linux-gnueabihf)
     FNV_OPT      optimisation (default -O2)
     FNV_LTO=1    ThinLTO across shards
     FNV_CC=gcc   compile and link with the Arm GNU toolchain's g++ instead of clang++ (armhf/aarch64; still links with lld)
     FNV_GFX=1    add the SDL2 + GLES front end (host_linux_gfx.cpp), linked against FNV_GFX_SYSROOT libraries
usage: python tools/recomp_build_linux.py [--jobs N] [--out out/recomp/linux_armhf]
"""
import argparse
import hashlib
import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import game  # noqa: E402  (FNV_GAME: fnv, or fo3 with its own shards, import table and hooks)
OUT = game.OUT
SHARED = OUT if (OUT / 'com_tables.inc').exists() else ROOT / 'out/recomp'  # per-game tables (build.sh copies them into OUT); direct builds fall back to the FNV game's copy, which is game-independent
# FNV_TARGET: armhf (default, the device's 32-bit userland), aarch64 (the device's 64-bit userland), or i686 (the bench
# PC, for debugging). The Arm GNU toolchain folder and triple follow the target.
FNV_TARGET = os.environ.get('FNV_TARGET', 'armhf')
I686 = FNV_TARGET == 'i686'
AARCH64 = FNV_TARGET == 'aarch64'
# x86_64: a PC graphics build for on-screen tests (the 64-bit host layout of aarch64, the PC's own SDL2/EGL/GLES)
X64 = FNV_TARGET == 'x86_64'
# android: the runtime as a shared library (libfnvgame.so) for the Android launcher, which loads it at a reserved low
# address (docs/android.md); NDK clang, bionic, arm64. FNV_GFX=1: the GLES front end over port/recomp/android_sdl.
ANDROID = FNV_TARGET == 'android'
ANDROID_API = os.environ.get('FNV_ANDROID_API', '29')
NDK = Path(os.environ.get('ANDROID_NDK', '')) if os.environ.get('ANDROID_NDK') else (
    sorted((Path.home() / 'Android/Sdk/ndk').glob('*'), key=lambda p: [int(x) for x in p.name.split('.') if x.isdigit()])[-1:] or [Path('/nonexistent')])[0]
TRIPLE = 'aarch64-none-linux-gnu' if AARCH64 else 'arm-none-linux-gnueabihf'
TC = Path(os.environ.get('FNV_ARM_TC', ROOT.parent / ('toolchains/arm-gnu-toolchain-15.2.rel1-x86_64-' + TRIPLE)))
SYSROOT = TC / TRIPLE / 'libc'
GFX = os.environ.get('FNV_GFX') == '1'
# the device's SDL2/EGL/GLESv2 (copied from it, for linking) and the matching headers; one per userland
# aarch64 links against Mesa's glvnd libEGL.so.1/libGLESv2.so.2 (sysroot-aarch64-panfrost): the same sonames as the Mali
# blob's, so one binary runs on either driver ROCKNIX has active (on the blob, the gl* symbols resolve at run time
# through its libGLESv2 -> libmali-hook -> libmali; measured at full speed). sysroot-aarch64 (the blob's libraries,
# linked with -lmali) still works as FNV_GFX_SYSROOT but then needs the blob.
GFX_SYSROOT = Path(os.environ.get('FNV_GFX_SYSROOT', ROOT.parent / ('sysroot-aarch64-panfrost' if FNV_TARGET == 'aarch64' else 'sysroot-armhf')))
HEADERS = [ROOT / 'port/recomp/fnv_recomp.h', ROOT / 'port/recomp/fnv_recomp_host.h', ROOT / 'port/runtime/fnv_lift_ops.h',
           ROOT / 'port/recomp/pal.h', ROOT / 'port/recomp/pal_com.h', OUT / 'import_table.inc', SHARED / 'com_tables.inc',
           ROOT / 'port/recomp/pal_d3d9.h', ROOT / 'port/recomp/pal_sound.h', SHARED / 'd3d9_caps.inc', ROOT / 'port/recomp/pal_compat.h', ROOT / 'port/recomp/android_sdl/SDL.h', ROOT / 'port/recomp/android_sdl/SDL_vulkan.h',
           ROOT / 'port/recomp/gfx_stream.h', ROOT / 'port/recomp/gfx_texpack.h']
PORT = ['fnv_recomp_rt.cpp', 'fnv_intrinsics.cpp', 'pal_kernel.cpp', 'pal_fs_std.cpp', 'pal_com.cpp', 'pal_user.cpp',
        'pal_input.cpp', 'pal_start.cpp', 'pal_dsound.cpp', 'pal_d3d9.cpp', 'pal_d3dx.cpp', 'pal_dshow.cpp', 'pal_xaudio2.cpp', 'host_linux.cpp',
        game.GAME + '_hooks.cpp']    # fnv_hooks.cpp: New Vegas's engine hooks; fo3_hooks.cpp: Fallout 3's (few so far)
if GFX:
    PORT += ['host_linux_gfx.cpp', 'gfx_gles.cpp', 'gfx_d3dbc.cpp', 'gfx_vk.cpp', 'gfx_vk_glsl.cpp', 'gfx_shsrc.cpp']
# the ETC2 encoder for textures missing from the pack (gfx_texpack.h): etcpak (BSD-3) in dl/etcpak, if present
ETCPAK = ROOT.parent / 'dl/etcpak'
FILE_CFLAGS = {}        # source name -> extra flags for it alone
# the mesh simplifier for the decimated draws (pal_d3d9.cpp, FNV_DECIMATE): meshoptimizer (MIT) in dl/meshoptimizer, if present
MESHOPT = ROOT.parent / 'dl/meshoptimizer/src'
MESHOPT_SRCS = [MESHOPT / f for f in ('simplifier.cpp', 'allocator.cpp')] if (MESHOPT / 'simplifier.cpp').exists() else []
EXTRA_SRCS = [ETCPAK / f for f in ('ProcessRGB.cpp', 'Tables.cpp', 'Dither.cpp')] if GFX and (ETCPAK / 'ProcessRGB.cpp').exists() else []
EXTRA_SRCS += MESHOPT_SRCS
# i686: the same program as a 32-bit x86 Linux process on the build machine, for debugging (fast, local data).
# aarch64: the device's 64-bit userland. Linked low (LDFLAGS --image-base=0x20000000) so host statics and the glibc
# brk heap stay below 4 GB and the guest u32 pointers the PAL stores stay lossless; NEON is baseline on aarch64.
if I686:
    TARGET = ['--target=i686-pc-linux-gnu', '-march=pentium4', '-msse2', '-mfpmath=sse']
elif X64:
    TARGET = ['--target=x86_64-pc-linux-gnu', '-march=x86-64-v2']
elif ANDROID:
    TARGET = ['--target=aarch64-linux-android' + ANDROID_API, '-march=' + os.environ.get('FNV_MARCH', 'armv8.2-a')]
elif AARCH64:
    # FNV_MCPU: the core to tune for (default cortex-a53: the H700; the RK3326 clone is cortex-a35, same ISA)
    TARGET = ['--target=aarch64-none-linux-gnu', '--sysroot=' + str(SYSROOT), '--gcc-toolchain=' + str(TC),
              '-mcpu=' + os.environ.get('FNV_MCPU', 'cortex-a53')]
else:
    TARGET = ['--target=' + TRIPLE, '--sysroot=' + str(SYSROOT), '--gcc-toolchain=' + str(TC),
              '-mcpu=cortex-a53', '-mfpu=neon-fp-armv8', '-mfloat-abi=hard', '-marm']
GCC = os.environ.get('FNV_CC') == 'gcc'
CXX = str(NDK / 'toolchains/llvm/prebuilt/linux-x86_64/bin/clang++') if ANDROID else 'clang++'
if GCC:
    if I686:
        raise SystemExit('FNV_CC=gcc: armhf/aarch64 only')
    if os.environ.get('FNV_PGO'):
        raise SystemExit('FNV_CC=gcc: FNV_PGO uses clang profiles')
    CXX = str(TC / 'bin' / (TRIPLE + '-g++'))      # knows its own sysroot
    TARGET = [f for f in TARGET if not f.startswith(('--target=', '--sysroot=', '--gcc-toolchain='))]
CFLAGS = TARGET + [os.environ.get('FNV_OPT', '-O2'), '-fno-strict-aliasing', '-fwrapv', '-fno-delete-null-pointer-checks',
                   ] + ([] if GCC else ['-fno-strict-float-cast-overflow']) + ['-ffp-contract=off', '-fno-pie', '-fno-stack-protector', '-fno-stack-protector', '-c', '-w', '-pthread',
                   '-std=c++17', '-g1', '-I' + str(ROOT / 'port/recomp')]
if ANDROID:      # position-independent (a shared library); the launcher picks its address
    CFLAGS = [('-fPIC' if f == '-fno-pie' else f) for f in CFLAGS] + ['-DFNV_ANDROID=1']
CFLAGS += [] if game.FNV else ['-DFNV_GAME_FO3=1'] if game.FO3 else ['-DFNV_GAME_TES5=1']
# Skyrim on the aarch64 handhelds (A53/A35: no LSE atomics): the atomics inline (LL/SC) instead of calling the outline
# helpers, which test for LSE on every call (atomic adds were 4.7% of the clone's main thread; part of the +2.6% CPU-side
# change of 2026-12-25 with the culling and displacement-folding changes). FNV_OUTLINE_ATOMICS=1 keeps the helpers.
if AARCH64 and game.TES5 and os.environ.get('FNV_OUTLINE_ATOMICS') != '1':
    CFLAGS += ['-mno-outline-atomics']
CFLAGS += os.environ.get('FNV_CFLAGS', '').split()       # experiments, e.g. FNV_CFLAGS=-mthumb FNV_VARIANT=thumb
if GFX and ANDROID:   # the front end over port/recomp/android_sdl (EGL, no SDL); Vulkan headers for gfx_vk.cpp
    CFLAGS += ['-DFNV_GFX=1', '-isystem', str(ROOT / 'port/recomp/android_sdl'),
               '-isystem', str(Path(os.environ.get('FNV_VULKAN_HEADERS', ROOT.parent / 'dl/Vulkan-Headers/include')))]
    # Vulkan on Android: the platform's own surface code (VK_USE_PLATFORM_ANDROID_KHR: AHardwareBuffer import); the
    # shader compiler from the NDK's glslang/SPIRV-Tools sources (tools/build_android_glslang.sh -> FNV_ANDROID_VK_ROOT,
    # lib/*.a + inc/ with compatibility headers); without it the renderer only uses SPIR-V already in its disk cache
    ANDROID_VK = Path(os.environ.get('FNV_ANDROID_VK_ROOT', ROOT.parent / 'android-vk'))
    VK_GLSLANG = (ANDROID_VK / 'lib/libglslang.a').exists()
    FILE_CFLAGS['gfx_vk.cpp'] = ['-DVK_USE_PLATFORM_ANDROID_KHR=1'] + (
        ['-DFNV_VK_GLSLANG=1', '-isystem', str(ANDROID_VK / 'inc'), '-isystem', str(ANDROID_VK / 'inc/glslang')] if VK_GLSLANG else [])
    if any(p.parent == ETCPAK for p in EXTRA_SRCS):
        CFLAGS += ['-DFNV_ETCPAK=1', '-isystem', str(ETCPAK)]
elif GFX and X64:
    CFLAGS += ['-DFNV_GFX=1', '-isystem', '/usr/include/SDL2']   # (not -isystem /usr/include: breaks libstdc++'s include_next)
    CFLAGS += ['-isystem', str(Path(os.environ.get('FNV_VULKAN_HEADERS', ROOT.parent / 'dl/Vulkan-Headers/include')))]
    # FNV_X64_VK=1 (opt-in; the Vulkan pipeline tour on another PC): the Vulkan renderer's GLSL -> SPIR-V compiler,
    # static glslang + SPIRV-Tools from sysroot-x86_64-vk (tools/fetch_vk_sysroot.py --arch amd64: Debian's generic
    # x86-64 builds; this PC's own packages are x86-64-v4 and die on older CPUs), and glibc_x64_compat.h (math
    # functions pinned to their old symbol versions: runs on a distribution one glibc release behind). Without it the
    # x86_64 renderer only uses SPIR-V already in its disk cache.
    X64_VK = Path(os.environ.get('FNV_X64_VK_SYSROOT', ROOT.parent / 'sysroot-x86_64-vk'))
    if os.environ.get('FNV_X64_VK') == '1' and (X64_VK / 'lib/libglslang.a').exists():
        FILE_CFLAGS['gfx_vk.cpp'] = ['-DFNV_VK_GLSLANG=1', '-isystem', str(X64_VK / 'include')]
        CFLAGS += ['-include', str(ROOT / 'port/recomp/glibc_x64_compat.h')]
elif GFX:
    CFLAGS += ['-DFNV_GFX=1', '-isystem', str(GFX_SYSROOT / 'include'), '-isystem', str(GFX_SYSROOT / 'include/SDL2')]
    # Vulkan renderer (gfx_vk.cpp): Khronos headers only; libvulkan.so.1 is loaded at run time through SDL
    VK_HEADERS = Path(os.environ.get('FNV_VULKAN_HEADERS', ROOT.parent / 'dl/Vulkan-Headers/include'))
    CFLAGS += ['-isystem', str(VK_HEADERS)]
    # its run-time GLSL -> SPIR-V compiler: glslang + SPIRV-Tools, static, from sysroot-aarch64-vk
    # (tools/fetch_vk_sysroot.py); without it the renderer only uses SPIR-V already in its disk cache
    VK_SYSROOT = Path(os.environ.get('FNV_VK_SYSROOT', ROOT.parent / 'sysroot-aarch64-vk'))
    VK_GLSLANG = AARCH64 and (VK_SYSROOT / 'lib/libglslang.a').exists()
    if VK_GLSLANG:     # per-file flags: the other objects' keys stay as they were
        FILE_CFLAGS['gfx_vk.cpp'] = ['-DFNV_VK_GLSLANG=1', '-isystem', str(VK_SYSROOT / 'include')]

    if any(p.parent == ETCPAK for p in EXTRA_SRCS):
        CFLAGS += ['-DFNV_ETCPAK=1', '-isystem', str(ETCPAK)]
if MESHOPT_SRCS:     # per-file: the lifted shards' keys stay as they were
    FILE_CFLAGS['pal_d3d9.cpp'] = ['-DFNV_MESHOPT=1', '-isystem', str(MESHOPT)]
LTO = os.environ.get('FNV_LTO') == '1'
# i686 links fully static: the benchmark machine has no 32-bit userland
LDFLAGS = TARGET + ['-fuse-ld=lld', '-no-pie', '-pthread'] + (['-static'] if I686 else ['-static-libstdc++', '-static-libgcc']) + [
                    # above the exe image and the fixed-address area's likely home; shared libraries go high
                    '-Wl,--image-base=0x20000000', '-Wl,-z,noexecstack', '-Wl,--gc-sections', '-Wl,--icf=safe']
if ANDROID:
    # 16 KB pages: required by Android 15 devices that use them; liblog for logcat
    LDFLAGS = TARGET + ['-fuse-ld=lld', '-shared', '-static-libstdc++', '-Wl,-z,noexecstack', '-Wl,--gc-sections',
                        '-Wl,--icf=safe', '-Wl,-z,max-page-size=16384', '-llog']
# profile-ordered link: hot functions first (icache/iTLB). The device porch profile put this at +1.6% (28.2 -> 28.7);
# the file lists mangled names, stale entries are ignored by lld. FNV_ORDER=<file> picks another, FNV_ORDER=0 off.
# The default file is an armhf profile: aarch64 and PGO builds skip it, since an explicit ordering file makes lld drop
# its own call-graph-profile sort (fed by PGO), which measured +0.7% over the armhf order on aarch64+PGO (29.67 vs 29.46).
ORDER = os.environ.get('FNV_ORDER', '0' if (AARCH64 or ANDROID or os.environ.get('FNV_PGO')) else
                       str(ROOT.parent / 'profiles/porch_armhf.order'))
if ORDER != '0' and Path(ORDER).exists() and '--symbol-ordering-file' not in os.environ.get('FNV_LDFLAGS', ''):
    LDFLAGS += ['-Wl,--symbol-ordering-file=' + ORDER]
if LTO:
    CFLAGS.append('-flto=thin')
    LDFLAGS += ['-flto=thin', '-Wl,--thinlto-jobs=%d' % int(os.environ.get('FNV_JOBS', os.cpu_count() or 8))]
else:
    CFLAGS += ['-ffunction-sections']
# PGO. The distro clang ships libclang_rt.profile only for x86_64/i386 and will not fall back to GCC's libgcov
# (verified: -fprofile-generate and --coverage both demand their own runtime even with -rtlib=libgcc), so the aarch64
# runtime is extracted from the official LLVM release (Linux ARM64, version-matched to clang) into a resource-dir
# overlay: toolchains/aarch64-clang-rt (builtin headers symlinked to the system's, lib/<triple>/ holds the runtime).
# FNV_PGO=generate instruments (run on the device with LLVM_PROFILE_FILE to collect .profraw, then llvm-profdata
# merge); FNV_PGO=use[=/path/merged.profdata] consumes it. Re-extract the overlay after a clang upgrade.
PGO = os.environ.get('FNV_PGO', '')
if PGO:
    # only instrumenting needs the profiling runtime; using a profile needs nothing but clang
    if PGO == 'generate':
        RTDIR = {'aarch64': ROOT.parent / 'toolchains/aarch64-clang-rt',
                 'armhf': ROOT.parent / 'toolchains/armhf-clang-rt'}.get(FNV_TARGET)
        if RTDIR is None or not (RTDIR / 'lib').is_dir():
            raise SystemExit('FNV_PGO: no profiling-runtime overlay for target %r (expected %s; see toolchains/aarch64-clang-rt)'
                             % (FNV_TARGET, RTDIR))
        CFLAGS += ['-resource-dir', str(RTDIR)]
        LDFLAGS += ['-resource-dir', str(RTDIR)]
    if PGO == 'generate':
        CFLAGS += ['-fprofile-generate']
        LDFLAGS += ['-fprofile-generate']
    elif PGO == 'use' or PGO.startswith('use='):
        prof = PGO[4:] if PGO.startswith('use=') else str(OUT / 'merged.profdata')
        CFLAGS += ['-fprofile-use=' + prof, '-fprofile-correction']
    else:
        raise SystemExit('FNV_PGO: use "generate" or "use[=/path/merged.profdata]"')
if GFX and ANDROID:
    LDFLAGS += ['-lEGL', '-lGLESv3', '-landroid']
    if VK_GLSLANG:
        LDFLAGS += ['-L' + str(ANDROID_VK / 'lib'), '-lSPIRV', '-lglslang', '-lHLSL', '-lOSDependent', '-lOGLCompiler',
                    '-lSPIRV-Tools-opt', '-lSPIRV-Tools']
elif GFX and X64:
    LDFLAGS += ['-lSDL2', '-lEGL', '-lGLESv2']
    if 'gfx_vk.cpp' in FILE_CFLAGS:
        LDFLAGS += ['-L' + str(X64_VK / 'lib'), '-Wl,-Bstatic', '-lglslang', '-lSPIRV', '-lMachineIndependent',
                    '-lGenericCodeGen', '-lOSDependent', '-lOGLCompiler', '-lglslang-default-resource-limits',
                    '-lSPIRV-Tools-opt', '-lSPIRV-Tools', '-Wl,-Bdynamic']
elif GFX:
    LDFLAGS += ['-L' + str(GFX_SYSROOT / 'lib'), '-Wl,-rpath-link,' + str(GFX_SYSROOT / 'lib'),
                '-Wl,--allow-shlib-undefined', '-lSDL2', '-lEGL', '-lGLESv2']
    # the device's aarch64 GLES is the Mali blob behind a thin libGLESv2 (libGLESv2 -> libmali-hook -> libmali): the gl*
    # symbols are defined in libmali only, and lld does not search a library's own dependencies
    if (GFX_SYSROOT / 'lib/libmali.so').exists():
        LDFLAGS += ['-lmali']
    if VK_GLSLANG:
        LDFLAGS += ['-L' + str(VK_SYSROOT / 'lib'), '-lglslang', '-lSPIRV', '-lMachineIndependent', '-lGenericCodeGen',
                    '-lOSDependent', '-lOGLCompiler', '-lglslang-default-resource-limits', '-lSPIRV-Tools-opt', '-lSPIRV-Tools']


def compile_one(args):
    src, obj, key = args
    extra = FILE_CFLAGS.get(src.name, [])
    stamp = Path(str(obj) + '.key')
    if obj.exists() and stamp.exists() and stamp.read_text() == key:
        return src, True, '', 0.0
    t = time.time()
    r = subprocess.run([CXX] + CFLAGS + extra + [str(src), '-o', str(obj)], capture_output=True, text=True, errors='replace')
    if r.returncode:
        return src, False, (r.stdout + r.stderr)[-4000:], 0.0
    stamp.write_text(key)
    return src, True, '', time.time() - t


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--jobs', type=int, default=int(os.environ.get('FNV_JOBS', os.cpu_count())))
    ap.add_argument('--out', type=Path, default=OUT / (('linux_i686' if I686 else 'android_arm64' if ANDROID else 'linux_x86_64' if X64 else ('linux_aarch64' if AARCH64 else 'linux_armhf')) +
                                                       ('_' + os.environ['FNV_VARIANT'] if os.environ.get('FNV_VARIANT') else '')))
    ap.add_argument('--only-port', action='store_true', help='compile the runtime/PAL/host only (no shards, no link)')
    a = ap.parse_args()
    t0 = time.time()
    # the PGO profile's contents too, not only its path: a new profile under the same name must recompile everything
    prof = b''.join(Path(f[len('-fprofile-use='):]).read_bytes() for f in CFLAGS if f.startswith('-fprofile-use=') and Path(f[len('-fprofile-use='):]).is_file())
    hdr = hashlib.sha1(b''.join(h.read_bytes() for h in HEADERS) + ' '.join(CFLAGS).encode() + hashlib.sha1(prof).digest()).hexdigest()
    srcs = [ROOT / 'port/recomp' / p for p in PORT] + EXTRA_SRCS
    if not a.only_port:
        srcs += sorted(OUT.glob('recomp_*.cpp'))
    objdir = a.out / ('obj_lto' if LTO else 'obj')
    objdir.mkdir(parents=True, exist_ok=True)
    jobs = [(s, objdir / (s.stem + '.o'), hashlib.sha1(s.read_bytes()).hexdigest() + hdr + ' '.join(FILE_CFLAGS.get(s.name, [])))
            for s in srcs]
    # biggest first, so the long shards do not start last
    jobs.sort(key=lambda j: -j[0].stat().st_size)
    failed, slow = [], []
    with ThreadPoolExecutor(a.jobs) as ex:
        for n, (src, ok, err, dt) in enumerate(ex.map(compile_one, jobs), 1):
            if not ok:
                failed.append(src)
                print('compile failed: %s\n%s' % (src, err), flush=True)
            elif dt > 60:
                slow.append('%s %.0fs' % (src.name, dt))
            if n % 4 == 0 or n == len(jobs):
                print('  compiled %d/%d sources (%.0f s)' % (n, len(jobs), time.time() - t0), flush=True)
    if slow:
        print('slow: ' + ', '.join(slow))
    if failed:
        raise SystemExit('%d sources failed' % len(failed))
    print('compiled %d sources in %.0f s' % (len(jobs), time.time() - t0), flush=True)
    if a.only_port:
        return
    exe = a.out / ('libfnvgame.so' if ANDROID else 'fnv_linux')
    objs = sorted(str(j[1]) for j in jobs)
    r = subprocess.run([CXX] + LDFLAGS + os.environ.get('FNV_LDFLAGS', '').split() + objs + ['-o', str(exe)],
                       capture_output=True, text=True, errors='replace')
    if r.returncode:
        print('\n'.join(l[:300] for l in (r.stdout + r.stderr).splitlines()[:60]))
        raise SystemExit('link failed')
    print('linked %s (%.1f MB) in %.0f s total' % (exe, exe.stat().st_size / 1e6, time.time() - t0), flush=True)


if __name__ == '__main__':
    main()
