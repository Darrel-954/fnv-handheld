#!/usr/bin/env python3
"""Inclusive-time view of a guest call-stack profile (host_linux.cpp FNV_STACK_PROFILE): which game functions, with
everything they call, take the main thread's time, and a top-down tree of the frame.

Each sample is the chain of return addresses on the main thread's guest stack (innermost first). A return address
belongs to the calling function, so a function's inclusive share = the share of samples whose chain contains it.
Names come from fnv_decomp's units.json.

usage: stack_profile.py <profile.bin> [--decomp fnv_decomp] [--top 60] [--depth 14] [--min 1.0] [--root 0xADDR]
"""
import argparse
import bisect
import collections
import json
import re
import struct
from pathlib import Path


def load(path):
    d = Path(path).read_bytes()
    words = struct.unpack('<%dI' % (len(d) // 4), d)
    out, i = [], 0
    while i < len(words):
        n = words[i]
        out.append(words[i + 1:i + 1 + n])
        i += 1 + n
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('profile')
    ap.add_argument('--decomp', default=str(Path(__file__).resolve().parent.parent / 'fnv_decomp'))
    ap.add_argument('--top', type=int, default=60)
    ap.add_argument('--depth', type=int, default=14)
    ap.add_argument('--min', type=float, default=1.0, help='tree: hide nodes under this share (%%)')
    ap.add_argument('--root', default=None, help='tree: start at this function (hex address)')
    here = Path(__file__).resolve().parent.parent
    ap.add_argument('--recomp-out', default=str(here / 'recomp/out/recomp'))
    ap.add_argument('--exe', default=str(here / 'game/FalloutNV.exe'))
    a = ap.parse_args()
    units = json.loads((Path(a.decomp) / 'build/units.json').read_text())['units']
    fns = {}
    for u in units:
        for f in u['functions']:
            fns.setdefault(int(f['address'], 16), f['symbol'])
    # function starts: every lifted entry (complete, unlike the decomp's list), names from the decomp where known
    lifted = set()
    for src in sorted(Path(a.recomp_out).glob('recomp_*.cpp')):
        for m in re.finditer(r'^void f_([0-9a-f]{8})\(FnvCpu& s_\)', src.read_text(), re.M):
            lifted.add(int(m.group(1), 16))
    starts = sorted(lifted | set(fns))
    exe = Path(a.exe).read_bytes()
    pe = struct.unpack_from('<I', exe, 0x3c)[0]
    nsec, optsz = struct.unpack_from('<H', exe, pe + 6)[0], struct.unpack_from('<H', exe, pe + 20)[0]
    base = struct.unpack_from('<I', exe, pe + 24 + 28)[0]
    secs = [struct.unpack_from('<IIII', exe, pe + 24 + optsz + 40 * i + 8) for i in range(nsec)]

    def byte_at(va):
        rva = va - base
        for vs, va0, rs, raw in secs:
            if va0 <= rva < va0 + rs:
                return exe[raw + rva - va0]
        return None

    def direct_target(ret):
        if byte_at(ret - 5) != 0xe8:
            return None
        rel = bytes(byte_at(ret - 4 + k) for k in range(4))
        return (ret + struct.unpack('<i', rel)[0]) & 0xffffffff

    # address-taken functions: their start appears as a 32-bit word in a data section (vtables, callback tables);
    # only these can be the target of an indirect call
    starts_set = set(starts)
    taken = set()
    for i in range(nsec):
        name_ = exe[pe + 24 + optsz + 40 * i:pe + 24 + optsz + 40 * i + 8].rstrip(b'\0')
        vs, va0, rs, raw = secs[i]
        if name_ == b'.text':
            continue
        blob = exe[raw:raw + rs]
        for k in range(0, len(blob) - 3, 4):
            v = struct.unpack_from('<I', blob, k)[0]
            if v in starts_set:
                taken.add(v)

    def fn_of(addr):
        i = bisect.bisect_right(starts, addr) - 1
        return starts[i] if i >= 0 else 0

    dstarts = sorted(fns)                       # the decomp's functions: whole functions, no mid-function entries

    def in_fn(addr, f):
        """addr lies in the function starting at f (decomp extent, or the lifted entry list)"""
        if fn_of(addr) == f:
            return True
        i = bisect.bisect_right(dstarts, addr) - 1
        return i >= 0 and dstarts[i] == f

    def name(f):
        s = fns.get(f, '?')
        return '%08x %s' % (f, s[:90])

    samples = load(a.profile)
    total = len(samples)

    # drop stale return addresses (old frames' leftovers): walk from the outermost frame inward; the next inner
    # return address must lie in the function the outer call site calls (a thunk up to 32 bytes before it counts);
    # after an indirect call the target is unknown and the next candidate is taken
    # direct tail jumps (jmp to another function) leave no return address: a frame may sit in a function the
    # called one jumps to. Targets found by disassembling up to 0x2000 bytes of the function (capstone).
    import capstone
    cs = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    tsec = next(i for i in range(nsec) if exe[pe + 24 + optsz + 40 * i:pe + 24 + optsz + 40 * i + 5] == b'.text')
    tvs, tva, trs, traw = secs[tsec]
    tail_cache = {}

    def tails(fn):
        if fn in tail_cache:
            return tail_cache[fn]
        out = set()
        i = bisect.bisect_right(dstarts, fn)
        end = min(dstarts[i] if i < len(dstarts) else fn + 0x2000, fn + 0x2000)
        lo = traw + fn - base - tva
        for ins in cs.disasm(exe[lo:lo + (end - fn)], fn):
            if ins.mnemonic == 'jmp' and ins.op_str.startswith('0x'):
                tgt = int(ins.op_str, 16)
                if not (fn <= tgt < end):
                    out.add(tgt)
            elif ins.mnemonic == 'jmp' and '*' not in ins.op_str and '[' not in ins.op_str:
                out.add(None)                    # jmp reg: an indirect tail call (switch tables use jmp [mem*4])
            if ins.mnemonic == 'int3':
                break
        tail_cache[fn] = out
        return out

    def reaches(want, r, depth=3):
        if in_fn(r, want):
            return True
        if depth == 0:
            return False
        ts = tails(want)
        if None in ts and fn_of(r) in taken:
            return True
        return any(reaches(t, r, depth - 1) for t in ts if t is not None)

    def clean(s):
        out = []
        want = None                              # function the last kept call site calls (None: indirect)
        for r in reversed(s):
            f = fn_of(r)
            if want is not None and not (0 <= f - want < 32) and not reaches(want, r):
                continue
            if want is None and out and f not in taken:
                continue                         # after an indirect call: only an address-taken function fits
            out.append(r)
            want = direct_target(r)
        return list(reversed(out))
    def owner(r):
        i = bisect.bisect_right(dstarts, r) - 1
        d = dstarts[i] if i >= 0 else 0
        return d if d >= fn_of(r) - 0x400 and d else fn_of(r)
    chains = [[owner(r) for r in clean(s)] for s in samples]   # innermost caller first
    incl = collections.Counter()
    for c in chains:
        for f in set(c):
            incl[f] += 1
    print('%d samples (%.0f s at ~1 kHz)' % (total, total / 1000.0))
    print('\n== inclusive (function and everything it calls), top %d' % a.top)
    for f, n in incl.most_common(a.top):
        print('%6.2f%%  %s' % (100.0 * n / total, name(f)))

    # top-down tree from the outermost frame (optionally from --root down)
    tree = {}
    root = int(a.root, 16) if a.root else None
    for c in chains:
        path = list(reversed(c))
        if root is not None:
            if root not in path:
                continue
            path = path[path.index(root):]
        node = tree
        for f in path[:a.depth]:
            ent = node.setdefault(f, [0, {}])
            ent[0] += 1
            node = ent[1]
    print('\n== tree (outermost first, nodes >= %.1f%% of all samples)' % a.min)

    def show(node, indent):
        for f, (n, kids) in sorted(node.items(), key=lambda kv: -kv[1][0]):
            if 100.0 * n / total < a.min:
                continue
            print('%s%5.1f%%  %s' % ('  ' * indent, 100.0 * n / total, name(f)))
            show(kids, indent + 1)

    show(tree, 0)


if __name__ == '__main__':
    main()
