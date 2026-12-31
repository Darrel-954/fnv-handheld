#!/usr/bin/env python3
"""Whole-game recompiler: every function of FalloutNV.exe as portable C++ (docs/RECOMP.md).

Reuses the Phase 1 lifter's instruction translation (tools/lift_stubs.py) and changes the call boundary. All
functions share one FnvCpu per thread and a real guest stack: `call` pushes the original return address and calls
the target's host function, `ret N` pops it plus N bytes and returns, indirect calls/jumps dispatch on the original
address. Code addresses stay original values everywhere (immediates, jump tables, the data image), and `fs:` is
memory at the thread's TEB block.

Entries: every recipe function start (build/units.json), every relocation target in .text whose fixup lies outside
.text (vtables, EH tables, callback tables), code addresses used as immediates, the exe entry point, and every
direct call/jump target found while lifting.

Output (derived from the player's exe: git-ignored, never committed): out/recomp/recomp_NN.cpp, out/recomp/report.json.

usage: python tools/recomp.py --exe <FalloutNV.exe> [--shards 64] [--only 0xADDR,...]
"""
import argparse
import bisect
import json
import os
import re
import struct
import sys
import time
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import lift_stubs as ls  # noqa: E402
import x87_static  # noqa: E402

CRT_LO = 0x00ec2f00   # FalloutNV.exe 1.4.0.525: the statically linked MSVC CRT runs from here to the end of .text
from decomp_path import DECOMP_DIR  # noqa: E402
import game  # noqa: E402
from relink import Image  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
OUT = game.OUT


# ---- parallel workers ----------------------------------------------------------------------------------------------
# The three slow passes run in forked worker processes (copy-on-write: they read the parent's state without copying
# it): lifting (each function's body depends only on static facts about the exe, which is also why the per-function
# cache in run() is valid), the per-shard register/x87 rewrite and the saved-register scan. The output is identical to
# a serial run. FNV_LIFT_JOBS (default: FNV_JOBS, else the CPU count, limited by memory) sets the worker count; 1 runs
# everything in this process.
_W = {}                                     # state the forked workers read (set just before each pool starts)


def lift_jobs():
    j = os.environ.get('FNV_LIFT_JOBS') or os.environ.get('FNV_JOBS')
    if j:
        return max(1, int(j))
    n = os.cpu_count() or 1
    try:                                    # each worker grows by up to ~1 GB as it touches shared objects
        with open('/proc/meminfo') as f:
            avail = next(int(l.split()[1]) for l in f if l.startswith('MemAvailable:')) // (1024 * 1024)
        n = min(n, max(1, avail - 2))
    except (OSError, StopIteration, ValueError):
        pass
    return n


def _pool(jobs):
    import gc
    import multiprocessing as mp
    gc.collect()
    gc.freeze()                             # keep the collector from touching (and so copying) every shared object
    return mp.get_context('fork').Pool(jobs)


def _lift_chunk(chunk):
    """Lifts some entries in a worker. Each one is lifted with empty lifted/queued sets, so its queue holds every
    address it referenced (first occurrence, in order); run() replays the serial queue from these lists, which puts
    lifted in the serial order (later passes depend on that order)."""
    rc = _W['rc']
    keep = rc.lifted, rc.queued
    cn0, un0, tr0, h0 = len(rc.cache_new), set(rc.unsupported), set(rc.traps), rc.cache_hits
    bodies, pops, wants = {}, {}, {}
    for e in chunk:
        rc.lifted, rc.queued, rc.queue = {}, set(), []
        rc.lift(e)
        bodies[e] = rc.lifted[e]
        if e in rc.ret_pop:
            pops[e] = rc.ret_pop[e]
        wants[e] = rc.queue
    rc.lifted, rc.queued = keep
    rc.queue = []
    # cache entries without the body (the parent has it): (key, ret pop, unsupported, query log)
    cache = [(k, v[1], v[2], v[3]) for k, v in list(rc.cache_new.items())[cn0:]]
    return (bodies, pops, {a: v for a, v in rc.unsupported.items() if a not in un0}, rc.traps - tr0, cache,
            rc.cache_hits - h0, wants)


def _shard_body(k):
    lifted, summ, unaligned = _W['lifted'], _W['summ'], _W['unaligned']
    stats = [0, 0]
    body = '\n'.join(local_regs(unaligned_fp(lifted[a]) if a in unaligned else lifted[a], summ, stats)
                     for a in _W['groups'][k])
    return body, stats
# CRT helpers whose register/x87 conventions the Phase 1 lowering handles inline (by the decomp's name)
INLINE_HELPERS = re.compile(r'^(ftol2_sse|ftol2|ftol|allshl|aullshr|allshr|ci(acos|asin|atan|cos|sin|tan|sqrt|log|'
                            r'log10|exp|cosh|sinh|tanh|pow|fmod|atan2))$|chkstk|alloca_probe')


# The exe's CRT math functions (addresses from port/compat/crt_map.json): called inline as C math, because their
# bodies select SSE2 implementations full of instructions nothing else in the game uses
CRT_MATH = {0x00ec6054: ('sqrt', 1), 0x00ec6cde: ('fabs', 1), 0x00ec9010: ('atan', 1), 0x00ec9130: ('fmod', 2),
            0x00ec9610: ('asin', 1), 0x00ec9ac0: ('pow', 2), 0x00ec9e10: ('ceil', 1), 0x00ec9f30: ('cos', 1),
            0x00eca060: ('sin', 1), 0x00eca190: ('acos', 1), 0x00eca590: ('tan', 1), 0x00eca920: ('log', 1),
            0x00ecae30: ('exp', 1), 0x00ecbc80: ('log10', 1)}


# Cdecl routines with host implementations in port/recomp/fnv_intrinsics.cpp. The CRT addresses come from
# port/compat/crt_map.json. The lifted wrapper calls the host routine and pops the guest return address.
INTRINSICS = {0x00ec44d0: 'memmove', 0x00ec7230: 'memmove', 0x00ec61c0: 'memset', 0x00ec4835: 'memcmp',
              0x00ec6130: 'strlen', 0x00ec6370: 'strcpy', 0x00ec6380: 'strcat', 0x00ec6da0: 'strcmp',
              0x00ec7690: 'strchr', 0x00ec6e30: 'strrchr', 0x00ec7750: 'strstr', 0x00ec8a19: 'strncmp',
              0x00ecc7b0: 'strncpy', 0x00ecbf20: 'strpbrk', 0x00ecdb00: 'wcslen',
              0x00af6e50: 'archive_sort'}


# Fallout 3 game-bug fixes: C++ run after the instruction at the address (it has returned, for a call)
FO3_AFTER = {
    # the voice reader's open (0x9d9850) deletes its file when ov_open_callbacks fails but keeps the pointer, and the
    # caller (0x9d7743 -> 0x9d9790) deletes it again: harmless on Windows (the freed block keeps its vtable), a jump
    # into the heap here, where a freed block's first word is the free-list link
    0x9d997b: 'M32(s.edi + 0x2d0u) = 0u;',
    # the main loop sees the quit byte ([[0x123c5d4]+1]) and starts the shutdown here: end the process before the
    # game's racy teardown (threads left running into freed objects; fo3_hooks.cpp fo3_fast_exit)
    0x9b3ff8: 'fo3_fast_exit();',
}


# Skyrim: C++ run after the instruction at the address
TES5_AFTER = {
    # the CRT's __sse2_available (0x01bc0460, from its cpuid check): kept 0, so floor/ceil/pow/... take their x87
    # paths (the SSE2 ones use packed compares and shifts nothing else in the game uses); the lifter models x87
    # rounding control
    0xf62c6d: 'M32(0x01bc0460u) = 0u;',
    # Havok swept-transform split (0x00d68c40): the rotation over a step, clamped to pi, is cut into segments of at
    # most pi/4 written to a 4-entry array followed by its count (+0x110). On Windows D3D9 runs this thread's x87 at
    # single precision and the limit comes out at exactly 9.0 (4 segments); in double it can land a few ulps above
    # (9.0000095), a fifth segment overwrites the count and the loop after it runs off the stack (crash after New
    # Game, 2026-12-23). Cap the limit at 4 segments until x87 precision control is modelled.
    0xd68fcd: 'if (MD(s.esp + 0x20u) > 9.0) MD(s.esp + 0x20u) = 9.0;',
    # IOManager try-insert 0x00af8870 (from AddTask 0x00af6b60, which requeues or reprioritises a task, also one an IO
    # thread is running): CAS state (+0xc) old -> 2, insert; when the insert fails, a plain store at 0xaf8953 puts
    # `old` back. If the IO thread finished the task in between (0x00af8730: state 4 -> 5), that store turns 5 back
    # into 4 and nobody ever finishes it: waiters (0x00af8bb0) Sleep forever (clone hang 2026-12-31, a
    # BSTextureDB::QueuedHandles at 4, IO threads idle). Here edx = &state, ecx = old: put it back only if still 2, and
    # aim the store at this frame's own dead slot [esp+0x14]. The success path (plain store of 1) is left: in the same
    # race it only requeues a finished task.
    0xaf894c: '{ uint32_t e_ = 2u; __atomic_compare_exchange_n((uint32_t*)fnv_ptr(s.edx), &e_, s.ecx, false, '
              '__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); s.edx = s.esp + 0x14u; }',
}
GAME_AFTER = FO3_AFTER if game.FO3 else TES5_AFTER if game.TES5 else {}


# ---- displacement folding (2026-12-25, Skyrim lifts) -----------------------------------------------------------------
# A guest access [regs + disp] was M32((uint32_t)(0u + s.ecx + 0x4u)): the 32-bit sum (x86 wraps at 4 GB) costs an add
# before every displaced load or store on aarch64. FNV_EA(base, disp) (port/recomp/fnv_recomp.h) adds the sign-extended
# displacement in 64 bits, which the compiler folds into the access; the same address for every valid guest pointer
# (the arena ends at 0xF7000000) with a field-sized displacement (|disp| < 64 KB; larger ones are a global's address
# with an index register, whose sum can be "negative"). Only the access macros' address arguments change:
# lea and other value uses keep the 32-bit expression. FNV_EA_FOLD=0: off.
_EA_RE = re.compile(r'\b(M8|M16|M32|M64|MF|MD|MFU|MDU|MREL)\(\(uint32_t\)\(0u ((?:[+-] s\.[a-z]+(?:\*[1248])? )+)([+-]) (0x[0-9a-f]+)u\)')


def ea_fold(text):
    def rep(m):
        d = int(m.group(4), 16)
        if m.group(3) == '-':
            d = -d
        d = ((d + 0x80000000) & 0xffffffff) - 0x80000000
        if not -0x10000 < d < 0x10000:
            # a global's address as the displacement with a register index ([eax*4 + 0x1b3e580], a negative index):
            # the 32-bit sum wraps back below 4 GB, a 64-bit one does not (PC: fault at 0x101b3e580 at start-up)
            return m.group(0)
        return '%s(FNV_EA(0u %s, %d)' % (m.group(1), m.group(2).strip(), d)
    n = [0]
    def count(m):
        r = rep(m)
        n[0] += r != m.group(0)
        return r
    return _EA_RE.sub(count, text), n[0]


class Recompiler(ls.Lifter):
    def __init__(self, exe, text, starts, sizes, names):
        self.starts = starts                  # sorted function starts (recipe)
        self.sizes = sizes                    # start -> size
        self.names = names                    # address -> decomp name (helpers only need it)
        super().__init__(exe, self._resolve, text, gap_end=self._end, allow=lambda a: text[0] <= a < text[1])

    # ---- context ------------------------------------------------------------------------------------------------
    def _resolve(self, addr):
        n = self.names.get(addr)
        if n and INLINE_HELPERS.search(n.lstrip('_?@').split('@')[0].lower()):
            return ('sym', n)
        return None

    def _end(self, a):
        """End of the code an entry at `a` may reach without a call: its recipe function, else the next start."""
        k = bisect.bisect_right(self.starts, a) - 1
        if k >= 0 and self.starts[k] <= a < self.starts[k] + self.sizes[self.starts[k]]:
            return self.starts[k] + self.sizes[self.starts[k]]
        nxt = self.starts[k + 1] if k + 1 < len(self.starts) else self.text[1]
        return min(nxt, a + 0x10000)

    def lift(self, entry):
        if entry in INTRINSICS:
            self.lifted[entry] = ('void fnv_i_%s(FnvCpu& s);\nvoid f_%08x(FnvCpu& s) { fnv_i_%s(s); s.esp += 4; }  '
                                  '// %s (host)' % (INTRINSICS[entry], entry, INTRINSICS[entry], INTRINSICS[entry]))
            return
        # the base class bounds initializer-region entries by +0x2000; here every entry uses its function's end
        end = self._end(entry)
        hit = self.cache.get((entry, end))
        if hit and self.replay(entry, hit):
            self.cache_new[(entry, end)] = hit
            self.cache_hits += 1
            return
        self._log = []
        before = set(self.unsupported)
        self.lift_uncached(entry, end)
        unsupported = {a: v for a, v in self.unsupported.items() if a not in before}
        self.cache_new[(entry, end)] = (self.lifted[entry], self.ret_pop.get(entry), unsupported, self._log)
        self._log = None

    # ---- code addresses stay original ---------------------------------------------------------------------------
    def code_ptr_kind(self, addr):
        return '0x%08xu' % addr, None

    def code_ptr(self, addr):
        if self._log is not None:
            self._log.append(('c', addr, '0x%08xu' % addr))
        self.want(addr)
        return '0x%08xu' % addr

    def want(self, addr):
        if self.text[0] <= addr < self.text[1] and addr not in self.lifted and addr not in self.queued:
            self.queue.append(addr)
            self.queued.add(addr)

    # ---- operands -----------------------------------------------------------------------------------------------
    def parse(self, op):
        m = re.match(r'^(?:(byte|word|dword|qword|xmmword|tbyte) ptr )?fs:\[(.*)\]$', op.strip())
        if m:                                   # the thread's TEB block in guest memory
            return ('mem', ls.SIZES[m.group(1) or 'dword'], '(uint32_t)(s.fs_base + %s)' % self.mem_addr(m.group(2)))
        return super().parse(op)

    def read(self, o, size=None):
        k, sz, e = o
        size = size or sz
        if k == 'imm':
            if size == 32 and self.is_code(e & 0xffffffff):
                self.code_ptr(e & 0xffffffff)   # a code address handed to data: lift it as an entry
            return '%#xu' % (e & {8: 0xff, 16: 0xffff}.get(size, 0xffffffff))
        if k == 'mem':                          # .text is mapped at its original address: byte tables are memory
            if e == '(uint32_t)(0u + 0x1270a64u)':
                return '0u'                     # the CRT's "use SSE2 math" flag: always take the x87 paths
            return {8: 'M8(%s)', 16: 'M16(%s)', 32: 'M32(%s)'}[size] % e
        return super().read(o, size)

    # ---- the call boundary ----------------------------------------------------------------------------------------
    def extra(self, mnem, ops):
        """Instructions the Phase 1 lifter never needed (they live in CRT code it did not lift). None: not handled."""
        args = [a for a in re.split(r',(?![^\[]*\])', ops) if a.strip()] if ops else []
        if mnem == 'rep ret':                              # AMD's two-byte return
            return 'RETURN(0);'
        if mnem == 'std':
            return 's.df = 1;'
        if mnem == 'cld':
            return 's.df = 0;'
        if mnem in ('clc', 'stc', 'cmc'):
            return {'clc': 's.cf = 0;', 'stc': 's.cf = 1;', 'cmc': 's.cf = !s.cf;'}[mnem]
        m = re.match(r'^(rep )?(movs|stos)([bwd])$', mnem)
        if m and 'xmm' not in ops:                         # string moves and stores, honoring the direction flag
            w = {'b': 1, 'w': 2, 'd': 4}[m.group(3)]
            mm = {1: 'M8', 2: 'M16', 4: 'M32'}[w]
            step = '(s.df ? -%du : %du)' % (w, w)
            if m.group(2) == 'movs':
                one = '%s(s.edi) = %s(s.esi); s.edi += %s; s.esi += %s;' % (mm, mm, step, step)
            else:
                one = '%s(s.edi) = (%s)s.eax; s.edi += %s;' % (mm, {1: 'uint8_t', 2: 'uint16_t', 4: 'uint32_t'}[w], step)
            return ('while (s.ecx) { %s s.ecx--; }' % one) if m.group(1) else one
        m = re.match(r'^(repne|repe) (scas|cmps)b$', mnem)
        if m:
            cond = 's.zf' if m.group(1) == 'repne' else '!s.zf'
            if m.group(2) == 'scas':
                one = 'uint32_t a_ = s.eax & 0xffu, b_ = M8(s.edi), r_ = a_ - b_; SUBF(a_, b_, r_, 8); s.edi += (s.df ? -1u : 1u);'
            else:
                one = ('uint32_t a_ = M8(s.esi), b_ = M8(s.edi), r_ = a_ - b_; SUBF(a_, b_, r_, 8); '
                       's.esi += (s.df ? -1u : 1u); s.edi += (s.df ? -1u : 1u);')
            return 'while (s.ecx) { %s s.ecx--; if (%s) break; }' % (one, cond)
        if mnem == 'xlatb':
            return 's.eax = (s.eax & ~0xffu) | M8(s.ebx + (s.eax & 0xffu));'
        if mnem == 'pushal':
            return '{ uint32_t e_ = s.esp; PUSH(s.eax); PUSH(s.ecx); PUSH(s.edx); PUSH(s.ebx); PUSH(e_); PUSH(s.ebp); PUSH(s.esi); PUSH(s.edi); }'
        if mnem in ('rcr', 'rcl') and 1 <= len(args) <= 2:
            P = [self.parse(a) for a in args]
            bits = P[0][1]
            cnt = self.read(P[1]) if len(P) > 1 else '1u'
            if mnem == 'rcr':
                step = 'nc_ = v_ & 1u; v_ = (v_ >> 1) | ((uint32_t)s.cf << %d); s.cf = (int)nc_;' % (bits - 1)
            else:
                step = 'nc_ = (v_ >> %d) & 1u; v_ = ((v_ << 1) | (uint32_t)s.cf) & %#xu; s.cf = (int)nc_;' % (
                    bits - 1, {8: 0xff, 16: 0xffff, 32: 0xffffffff}[bits])
            return '{ uint32_t v_ = %s, nc_, c_ = (%s) & 31u; while (c_--) { %s } %s }' % (
                self.read(P[0]), cnt, step, self.write(P[0], 'v_'))
        if mnem in ('movlpd', 'movlps', 'movhpd', 'movhps') and len(args) == 2:
            d, s_ = self.parse(args[0]), self.parse(args[1])
            off = 0 if mnem.startswith('movl') else 8
            if d[0] == 'xmm':
                return 'memcpy(X(%s) + %d, (const uint8_t*)(uintptr_t)%s, 8);' % (d[2], off, s_[2])
            return 'memcpy((uint8_t*)(uintptr_t)%s, X(%s) + %d, 8);' % (d[2], s_[2], off)
        if mnem in ('andpd', 'andnpd', 'orpd', 'xorpd') and len(args) == 2:
            d, s_ = self.parse(args[0]), self.parse(args[1])
            src = 'X(%s)' % s_[2] if s_[0] == 'xmm' else '(const uint8_t*)(uintptr_t)%s' % s_[2]
            return 'SSEB(X(%s), %s, %d);' % (d[2], src, ('andpd', 'andnpd', 'orpd', 'xorpd').index(mnem))
        if mnem == 'unpcklpd' and len(args) == 2:
            d, s_ = self.parse(args[0]), self.parse(args[1])
            src = 'X(%s)' % s_[2] if s_[0] == 'xmm' else '(const uint8_t*)(uintptr_t)%s' % s_[2]
            return '{ uint8_t t_[8]; memcpy(t_, %s, 8); memcpy(X(%s) + 8, t_, 8); }' % (src, d[2])
        if mnem == 'cvtdq2ps' and len(args) == 2:
            d, s_ = self.parse(args[0]), self.parse(args[1])
            src = 'X(%s)' % s_[2] if s_[0] == 'xmm' else '(const uint8_t*)(uintptr_t)%s' % s_[2]
            return ('{ int32_t i_[4]; float f_[4]; memcpy(i_, %s, 16); for (int k_ = 0; k_ < 4; ++k_) f_[k_] = (float)i_[k_]; '
                    'memcpy(X(%s), f_, 16); }') % (src, d[2])
        if mnem == 'movd' and len(args) == 2 and re.match(r'^xmm\d$', args[0].strip()):
            s_ = self.parse(args[1])
            return '{ uint32_t v_ = %s; memset(X(%s), 0, 16); memcpy(X(%s), &v_, 4); }' % (
                self.read(s_), args[0].strip()[3:], args[0].strip()[3:])
        if mnem in ('movntps', 'movntdq') and len(args) == 2:
            d, s_ = self.parse(args[0]), self.parse(args[1])
            return 'memcpy((uint8_t*)(uintptr_t)%s, X(%s), 16);' % (d[2], s_[2])
        if mnem == 'popal':
            return ('s.edi = POP(); s.esi = POP(); s.ebp = POP(); (void)POP(); s.ebx = POP(); s.edx = POP(); '
                    's.ecx = POP(); s.eax = POP();')
        if mnem in ('fldenv', 'frstor') and len(args) == 1:
            return ''                              # the environment the CRT saved a moment before: nothing to restore
        if mnem in ('psrlq', 'psllq') and len(args) == 2 and re.match(r'^xmm\d$', args[1].strip()):
            d, c = args[0].strip()[3:], args[1].strip()[3:]
            op = '>>' if mnem == 'psrlq' else '<<'
            return ('{ uint64_t q_[2], n_; memcpy(q_, X(%s), 16); memcpy(&n_, X(%s), 8); '
                    'q_[0] = n_ < 64 ? q_[0] %s n_ : 0; q_[1] = n_ < 64 ? q_[1] %s n_ : 0; memcpy(X(%s), q_, 16); }') % (
                d, c, op, op, d)
        if mnem == 'pshufd' and len(args) == 3:
            d, s_ = self.parse(args[0]), self.parse(args[1])
            imm = ls.num(args[2].strip()) & 0xff
            src = 'X(%s)' % s_[2] if s_[0] == 'xmm' else '(const uint8_t*)(uintptr_t)%s' % s_[2]
            sel = ', '.join('a_[%d]' % ((imm >> (2 * i)) & 3) for i in range(4))
            return '{ uint32_t a_[4]; memcpy(a_, %s, 16); uint32_t r_[4] = {%s}; memcpy(X(%s), r_, 16); }' % (src, sel, d[2])
        if mnem in ('fnstenv', 'fstenv', 'fnsave', 'fsave') and len(args) == 1:
            d = self.parse(args[0])
            size = 28 if 'env' in mnem else 108
            st = ('{ uint8_t* e_ = (uint8_t*)(uintptr_t)%s; memset(e_, 0, %d); uint16_t cw_ = 0x027f, sw_ = (uint16_t)FSW(), '
                  'tw_ = s.depth ? 0 : 0xffff; memcpy(e_, &cw_, 2); memcpy(e_ + 4, &sw_, 2); memcpy(e_ + 8, &tw_, 2); }') % (d[2], size)
            return st + (' s.depth = 0;' if 'save' in mnem else '')
        return None

    def release_store(self, mnem, ops):
        """`mov dword ptr [m], 0|reg` and `and dword ptr [m], 0` to non-stack memory: the game's spinlocks unlock with
        a plain store of 0, so these become MREL (port/recomp/fnv_recomp.h), a release store on weakly ordered CPUs."""
        args = [a for a in re.split(r',(?![^\[]*\])', ops) if a.strip()] if ops else []
        if mnem not in ('mov', 'and') or len(args) != 2 or not args[0].strip().startswith('dword ptr ['):
            return None
        src = args[1].strip()
        if mnem == 'and' and src not in ('0x0', '0'):
            return None
        if mnem == 'mov' and src not in ('0x0', '0') and src not in ls.REG32[:4] + ls.REG32[5:]:
            return None                         # other immediates are never an unlock (esp is never a zero)
        k, sz, e = self.parse(args[0])
        if k != 'mem' or sz != 32 or 's.esp' in e or 's.ebp' in e:
            return None                         # stack slots: thread-private
        val = '0u' if src in ('0x0', '0') else 's.' + src
        return 'MREL(%s, %s);' % (e, val) + (' LOGICF(0u, 32);' if mnem == 'and' else '')

    def stmt(self, addr, n, raw, mnem, ops, labels, entry, end):
        st = self.stmt_base(addr, n, raw, mnem, ops, labels, entry, end)
        if addr in GAME_AFTER:
            st += ' ' + GAME_AFTER[addr]
        return st

    def stmt_base(self, addr, n, raw, mnem, ops, labels, entry, end):
        x = self.extra(mnem, ops)
        if x is not None:
            return x
        x = self.release_store(mnem, ops)
        if x is not None:
            return x
        if mnem == 'call':
            o, nxt = ops.strip(), addr + n
            # outside the statically linked CRT, callees keep ebx/esi/edi/ebp (checked at run time with
            # FNV_CHECK_SAVED: only CRT prolog/epilog/EH helpers change them), so those need no reload
            keep = addr < CRT_LO
            mi = re.fullmatch(r'dword ptr \[(0x[0-9a-f]+)\]', o)
            if mi and self.iat[0] <= int(mi.group(1), 16) < self.iat[1]:
                # an import (the IAT is filled once at load): straight to the host function, no dispatch
                slot = int(mi.group(1), 16)
                return '%s(%du, 0x%08xu, 0x%08xu);' % ('RCALLIATK' if keep else 'RCALLIAT', (slot - self.iat[0]) // 4,
                                                        slot, nxt)
            if o.startswith('dword ptr') or o.startswith('fs:') or o in ls.REG32:
                tgt = ('s.' + o) if o in ls.REG32 else self.read(self.parse(o))
                return '%s(%s, 0x%08xu);' % ('RCALLIK' if keep else 'RCALLI', tgt, nxt)
            target = ls.num(o.split()[0])
            if target in LIBM_XMM:
                return '{ double x_; memcpy(&x_, X(0), 8); x_ = %s(x_); memcpy(X(0), &x_, 8); }' % LIBM_XMM[target]
            m = CRT_MATH.get(target)
            if m:                               # cdecl double math: arguments at [esp], result in st0
                fn, nargs = m
                xs = ', '.join('MD(s.esp + %du)' % (8 * i) for i in range(nargs))
                return 'FPUSH(%s(%s));' % (fn, xs)
            # x87/edx:eax helpers (by name) and, for Fallout 3, the frame helpers (by address) lowered inline by the
            # base class. New Vegas calls its unnamed ones (__SEH_prolog4, the cookie check) as lifted functions,
            # which works on the shared guest stack; its output stays as it was.
            if self.resolve_code(target) or (not game.FNV and target in ls.FRAME_AT):
                return super().stmt(addr, n, raw, mnem, ops, labels, entry, end)
            if not self.is_code(target):
                return 'fnv_trap(0x%08xu, "recomp: call outside .text"); RETURN(0);' % addr
            self.code_ptr(target)
            if not (keep and target < CRT_LO):
                return 'RCALL(f_%08x, 0x%08xu);' % (target, nxt)
            # keep-convention call: RCALLKS when the callee reads callee-saved registers as inputs (stores them)
            return '%s(f_%08x, 0x%08xu);' % ('RCALLKS' if self.saved_in.get(target) else 'RCALLK', target, nxt)
        st = super().stmt(addr, n, raw, mnem, ops, labels, entry, end)
        # tail jumps to a known address become direct calls (TAILCALL keeps dispatching for computed targets)
        return re.sub(r'TAILCALL\(0x([0-9a-f]{8})u\)', lambda m: 'RJMP(f_%s)' % m.group(1), st)

    def lift_uncached(self, entry, end):
        """The base walk, stopping after any unconditional jump as well as ret (the code after one is reachable only
        through a label, which is queued): without it a walk runs on into the next function."""
        self.disassemble(entry, end)
        body, labels, todo, seen = {}, set(), [entry], set()
        queued, queued_n = set(), 0
        while todo:
            a = todo.pop()
            if a not in self.ins and entry <= a < end:
                self.resync(a, end)
            while a in self.ins and a not in seen and a < end:
                seen.add(a)
                n, raw, mnem, ops = self.ins[a]
                try:
                    st = self.stmt(a, n, raw, mnem, ops, labels, entry, end)
                except ls.Unsupported as e:
                    self.unsupported[a] = str(e)
                    st = 'fnv_trap(0x%08xu, "recomp: unsupported instruction"); return;' % a
                except (ValueError, KeyError, IndexError, AssertionError, TypeError) as e:
                    # an operand the lifter cannot read (16-bit addressing, ...): data decoded as code when the
                    # functions are found without a decompilation (Fallout 3). A trap, not a failed lift.
                    self.unsupported[a] = 'operand: %s %s (%s)' % (mnem, ops, e)
                    st = 'fnv_trap(0x%08xu, "recomp: unreadable instruction"); return;' % a
                body[a] = st
                if len(labels) != queued_n:
                    for t in labels - queued:
                        queued.add(t)
                        if t not in seen:
                            todo.append(t)
                    queued_n = len(labels)
                if mnem in ('ret', 'jmp') or 'RETURN(' in st or 'return;' in st:
                    break
                a += n
                if a not in self.ins and a < end:
                    self.resync(a, end)
        lines = ['void f_%08x(FnvCpu& s)' % entry, '{', '    FNV_ENTER(0x%08xu);' % entry]
        for a in sorted(body):
            if a in labels:
                lines.append('L_%08x:' % a)
            lines.append('    %s  // %08x %s %s' % (body[a], a, self.ins[a][2], self.ins[a][3][:60]))
        lines.append('    fnv_trap(0x%08xu, "recomp: fell off the end of the lifted range");' % entry)
        lines.append('}')
        self.lifted[entry] = '\n'.join(lines)

    # ---- cache and output -----------------------------------------------------------------------------------------
    def cache_path(self):
        import hashlib
        h = hashlib.sha1(Path(ls.__file__).read_bytes() + Path(__file__).read_bytes())
        with open(self.exe, 'rb') as f:
            h.update(hashlib.sha256(f.read()).digest())
        return game.CACHE / ('recomp_%s.pickle' % h.hexdigest()[:16])

    def run(self, entries, use_cache=True):
        import pickle
        path = self.cache_path() if use_cache else None
        if path and path.exists():
            self.cache = pickle.loads(path.read_bytes())
        self.stub_starts = set()                # no stub boundaries: every function is lifted
        self.queued = set(entries)
        jobs = lift_jobs()
        t0 = time.time()
        if jobs == 1:
            self.queue = sorted(entries, reverse=True)
            while self.queue:
                e = self.queue.pop()
                if e not in self.lifted:
                    self.lift(e)
        else:
            # in rounds: lift every known entry, then the entries those bodies referenced, until none is new
            bodies, wants = {}, {}
            todo = sorted(set(entries))
            while todo:
                n = jobs * 8                    # contiguous chunks: neighbouring functions share disassembly ranges
                chunks = [c for c in (todo[k * len(todo) // n:(k + 1) * len(todo) // n] for k in range(n)) if c]
                _W['rc'] = self
                with _pool(jobs) as pool:
                    for b, pops, unsup, traps, cache, hits, w in pool.imap_unordered(_lift_chunk, chunks):
                        bodies.update(b)
                        wants.update(w)
                        self.ret_pop.update(pops)
                        self.unsupported.update(unsup)
                        self.traps |= traps
                        for key, pop, un, log in cache:
                            self.cache_new[key] = (bodies[key[0]], pop, un, log)
                        self.cache_hits += hits
                        print('  %d lifted, %.0f s' % (len(bodies), time.time() - t0), flush=True)
                _W.clear()
                todo = sorted({a for e in todo for a in wants[e] if a not in bodies})
            # the serial order: replay the LIFO queue with each body's references
            queue, queued = sorted(entries, reverse=True), set(entries)
            while queue:
                e = queue.pop()
                if e in self.lifted:
                    continue
                self.lifted[e] = bodies[e]
                for a in wants[e]:
                    if a not in self.lifted and a not in queued:
                        queue.append(a)
                        queued.add(a)
            self.queued = queued
        print('lifted %d functions in %.0f s (%d jobs)' % (len(self.lifted), time.time() - t0, jobs), flush=True)
        if path and self.cache_new != self.cache:
            path.parent.mkdir(parents=True, exist_ok=True)
            for old in path.parent.glob('recomp_*.pickle'):
                old.unlink()
            path.write_bytes(pickle.dumps(self.cache_new, protocol=pickle.HIGHEST_PROTOCOL))

    def shards(self, n):
        """Write the lifted functions into n shards (see the passes below)."""
        groups = [[] for _ in range(n)]
        for a in sorted(self.lifted):
            groups[zlib.crc32(struct.pack('<I', a)) % n].append(a)
        ref = re.compile(r'\bf_([0-9a-f]{8})\b')
        out = []
        hooks = load_hooks()
        unaligned = load_addr_list(game.UNALIGNED)
        # static x87 depth (tools/x87_static.py); FNV_X87_DYNAMIC=1 keeps the run-time stack everywhere
        import os
        base = runtime_imm(self.lifted)
        lifted = dict(base) if os.environ.get('FNV_NO_INLINE') else inline_leaves(base, hooks)
        if os.environ.get('FNV_SSP'):           # stack slot promotion (tools/stack_slots.py), opt-in for now
            import stack_slots
            n_f = n_a = 0
            for a in lifted:
                if a < CRT_LO:
                    new, n = stack_slots.promote(lifted[a], self.ret_pop, self.names)
                    if n:
                        lifted[a] = new
                        n_f += 1
                        n_a += n
            print('ssp: %d accesses promoted in %d functions' % (n_a, n_f), flush=True)
        if game.TES5 and os.environ.get('FNV_EA_FOLD', '1') != '0':   # Skyrim only: New Vegas's output stays as it is
            n_ea = 0
            for a in lifted:
                lifted[a], k = ea_fold(lifted[a])
                n_ea += k
            print('ea_fold: %d guest accesses with a 64-bit displacement' % n_ea, flush=True)
        summ = {} if os.environ.get('FNV_X87_DYNAMIC') else x87_static.summaries(lifted, skip=lambda a: a >= CRT_LO)
        self.x87_stats = [0, 0]
        jobs = lift_jobs()
        if jobs > 1:
            _W.update(lifted=lifted, summ=summ, unaligned=unaligned, groups=groups)
            with _pool(jobs) as pool:
                bodies = pool.map(_shard_body, range(n))
            _W.clear()
        else:
            bodies = [None] * n
        for k, funcs in enumerate(groups):
            if bodies[k] is None:
                body = '\n'.join(local_regs(unaligned_fp(lifted[a]) if a in unaligned else lifted[a], summ,
                                             self.x87_stats) for a in funcs)
            else:
                body, st = bodies[k]
                self.x87_stats[0] += st[0]
                self.x87_stats[1] += st[1]
            # hooked functions: the lifted body becomes f_X_orig; port/recomp/fnv_hooks.cpp defines f_X (and calls
            # the original), so direct calls and the dispatch table both reach the hook
            for a in funcs:
                if a in hooks:
                    body = body.replace('void f_%08x(FnvCpu& s_)\n{' % a, 'void f_%08x_orig(FnvCpu& s_)\n{' % a, 1)
            used = sorted(set(ref.findall(body)) - {'%08x' % a for a in funcs})
            head = ['// Generated by tools/recomp.py from the player\'s FalloutNV.exe: do not commit (rule 1).',
                    '#include "fnv_recomp.h"', '']
            head += ['void f_%s(FnvCpu& s);' % a for a in used]
            head += ['void f_%08x(FnvCpu& s);' % a for a in funcs]
            head += ['void f_%08x_orig(FnvCpu& s);' % a for a in funcs if a in hooks]
            tail = ['', 'static const uint32_t kAddrs[] = {%s};' % ', '.join('0x%08xu' % a for a in funcs),
                    'static const FnvFn kFns[] = {%s};' % ', '.join('f_%08x' % a for a in funcs),
                    '// in an anonymous namespace: one Reg type per shard. A global `struct Reg` would be the same type in all 64,',
                    '// with an inline constructor each, and an -Oz build keeps one copy: every shard registered shard 0.',
                    'namespace { struct Reg { Reg() { fnv_register_functions(kAddrs, kFns, %d); } } reg_; }' % len(funcs)]
            out.append('\n'.join(head) + '\n' + body + '\n' + '\n'.join(tail) + '\n')
        return out



# Immediates replaced by run-time values: {instruction address: (lifted text, replacement)}. The PC build of
# BSParallelTaskManager (the engine's parallel-for: workers and the caller take items with InterlockedIncrement) has its
# worker count compiled in as 1; the Xbox ran more. Its ctor (array size, create loop), StartThreads, WaitForThreads and
# dtor loops read fnv_ptm_workers instead (FNV_PTM_WORKERS, default 1 = the original).
RUNTIME_IMM = {
    0x00c449ee: ('PUSH(0x4u)', 'PUSH(4u * fnv_ptm_workers)'),    # ctor: new WorkerThread*[n]
    0x00c44a20: ('b_ = 0x1u', 'b_ = fnv_ptm_workers'),            # ctor: create loop
    0x00c44b8b: ('b_ = 0x1u', 'b_ = fnv_ptm_workers'),            # dtor loop
    0x00c44ceb: ('b_ = 0x1u', 'b_ = fnv_ptm_workers'),            # StartThreads
    0x00c44d4b: ('b_ = 0x1u', 'b_ = fnv_ptm_workers'),            # WaitForThreads
}


LIBM_XMM = {}
if game.TES5:
    # TESV.exe (2013, VS2008): the CRT runs from about here (std::_Lockit at 0x00f50e7c, the lowest helper found by
    # matching New Vegas's CRT code); x87 maths like New Vegas. Not yet identified: the CRT maths entry points (each
    # matches twice: VS2008 has x87 and SSE2 copies), memmove.
    CRT_LO = 0x00f50000
    INTRINSICS = {0x00f52e30: 'memmove', 0x00f537f0: 'memmove', 0x00f52240: 'memset', 0x00f5b670: 'strlen', 0x00f6fc7d: 'memcmp', 0x00f5d180: 'strcmp',
                  0x00f520f0: 'strchr', 0x00f53700: 'strrchr', 0x00f521b0: 'strstr', 0x00f54538: 'strncmp',
                  0x00f59140: 'strncpy', 0x00f593f0: 'strpbrk'}
    RUNTIME_IMM = {}
    # identified by byte match with New Vegas (sqrt fabs fmod exp), by running them natively on test values (floor
    # ceil exp pow atan sin cos tan, _CIpow _CIexp; skyrim/harness) and by their x87 cores (log fldln2+fyl2x, log10
    # fldlg2+fyl2x; asin = fpatan(x / sqrt(1-x^2)), acos = the operands swapped)
    CRT_MATH = {0x00f52d84: ('sqrt', 1), 0x00f531cc: ('fabs', 1), 0x00f53290: ('fmod', 2), 0x00f55df0: ('exp', 1),
                0x00f53f40: ('floor', 1), 0x00f54a20: ('ceil', 1), 0x00f54070: ('pow', 2), 0x00f54b40: ('cos', 1),
                0x00f54c70: ('acos', 1), 0x00f54dc0: ('sin', 1), 0x00f54ef0: ('asin', 1), 0x00f55230: ('atan', 1),
                0x00f55350: ('log', 1), 0x00f554a0: ('tan', 1), 0x00f5af10: ('log10', 1),
                0x00f55dd0: ('atan2', 2)}   # (y, x) doubles on the stack: dispatch table 0x012df3a0 named "atan2"
    # x87-convention helpers (argument and result in st0; pow: st1 ^ st0), inlined by name (INLINE_HELPERS)
    FO3_NAMES = {0x00f53e50: '_chkstk', 0x00f52680: '_ftol2_sse', 0x00f54b80: '_CIcos', 0x00f54cb0: '_CIacos',
                 0x00f54e00: '_CIsin', 0x00f54f30: '_CIasin', 0x00f55270: '_CIatan', 0x00f55390: '_CIlog',
                 0x00f554e0: '_CItan', 0x00f55e2c: '_CIexp', 0x00f5af50: '_CIlog10', 0x00f540b0: '_CIpow',
                 0x00f5329a: '_CIfmod', 0x00f52d70: '_CIsqrt', 0x00f55dda: '_CIatan2'}
    # _CIatan2 / atan2 (0x00f55dda / 0x00f55dd0, 17 call sites each) were missing until 2026-12-23 as well: the
    # stick direction (and other headings) came out wrong -- the left stick only walked forward. A scan of every
    # CRT stub of the form `mov edx, <table>; jmp <dispatcher>` found no other unmapped one (fmod's pair is mapped).
    # _CIsqrt (0x00f52d70, 595 call sites) was missing until 2026-12-23: the lifted call left st0 as it was, so every
    # x87 square root returned its argument (bound radii came out squared: frustum culling and distances broken)
elif not game.FNV:
    # Fallout3.exe (Steam, 2021, VS2019): none of New Vegas's addresses apply. The statically linked runtime (the C++
    # library, then the CRT) starts around 0xd78f00; a little early only costs register reloads after calls.
    CRT_LO = 0x00d78000
    INTRINSICS, RUNTIME_IMM = {}, {}
    # identified by running the exe's own code on test values (32-bit harness, 2026-12-22)
    CRT_MATH = {0x00d80de0: ('floor', 1), 0x00d81f20: ('ceil', 1)}
    # VS2019's __libm_sse2_* (/arch:SSE2 code calls them): the argument and the result in xmm0's low double
    LIBM_XMM = {0x00d7ed50: 'sqrt', 0x00d8a370: 'sin', 0x00d8a1b0: 'cos', 0x00d83340: 'tan', 0x00d878a0: 'atan',
                0x00d87c50: 'exp', 0x00d8b4a0: 'log', 0x00d8b7b0: 'log10', 0x00d87350: 'asin', 0x00d89c90: 'acos'}
    # helpers found by their code (the lifter handles these by name): the stack probe, x87-convention math
    FO3_NAMES = {0x00d7a190: '_chkstk', 0x00d8db30: '_CIsqrt', 0x00d7a0e0: '_ftol2_sse'}


def runtime_imm(lifted):
    out = dict(lifted)
    for a, src in lifted.items():
        if not 0x00c44980 <= a < 0x00c44d90:
            continue
        lines = src.split('\n')
        for k, line in enumerate(lines):
            m = re.search(r'// ([0-9a-f]{8}) ', line)
            if m and int(m.group(1), 16) in RUNTIME_IMM:
                old, new = RUNTIME_IMM[int(m.group(1), 16)]
                assert old in line, line
                lines[k] = line.replace(old, new, 1)
        out[a] = '\n'.join(lines)
    return out


INLINE_MAX = int(os.environ.get('FNV_INLINE_MAX', '24'))
LEAF_STMT = re.compile(r'^    (.*?)  // ([0-9a-f]{8}) (.*)$')
LEAF_LABEL = re.compile(r'^(L_[0-9a-f]{8}):$')
LEAF_BAD = re.compile(r'\b(RCALL[A-Z]*|RJMP|TAILCALL|fnv_trap|switch|return|FNV_ENTER)\b')
CALL_SITE = re.compile(r'^    (RCALL|RCALLK|RCALLKS)\((f_[0-9a-f]{8}), (0x[0-9a-f]{8}u)\);  // ([0-9a-f]{8}) (.*)$', re.M)


def inline_leaves(lifted, hooks):
    """Direct calls to small leaf functions (no calls, no traps, no jump tables; branches and early returns allowed)
    become the callee's statements on the caller's registers: the return address is still pushed and popped, so guest
    memory and the stack walk see the same thing; only the sync of the caller's register locals around the call goes.
    Labels get the call site's address as a suffix; each `ret` jumps to the end of the inlined copy. The callee keeps
    its own body for indirect calls."""
    leaves = {}
    for a, src in lifted.items():
        if a in hooks or a >= CRT_LO or not LOCAL_HEAD.match(src):
            continue
        items, ok, n = [], True, 0
        for ln in src.split('\n')[3:]:
            if ln in ('}', '') or ln.startswith('    fnv_trap(0x%08xu, "recomp: fell off' % a):
                continue
            lm = LEAF_LABEL.match(ln)
            if lm:
                items.append(('L', lm.group(1)))
                continue
            m = LEAF_STMT.match(ln)
            if not m or LEAF_BAD.search(m.group(1)):
                ok = False
                break
            items.append(('S', m))
            n += 1
        if not ok or not n or n > INLINE_MAX or items[-1][0] != 'S':
            continue
        if not re.fullmatch(r'RETURN\(\d+\);', items[-1][1].group(1)):
            continue                            # must end in a ret (else it falls into the next function)
        if any(re.search(r'RETURN\(', m.group(1)) and not re.fullmatch(r'(if \(.*\) )?RETURN\(\d+\);', m.group(1))
               for k, m in items if k == 'S'):
            continue
        leaves['f_%08x' % a] = items
    out, sites = {}, 0
    for a, src in lifted.items():
        def sub(m):
            nonlocal sites
            items = leaves.get(m.group(2))
            if items is None:
                return m.group(0)
            sites += 1
            tag = '_' + m.group(4)
            end = 'L_%s_ret%s' % (m.group(2)[2:], tag)
            lines = ['    PUSH(%s);  // %s %s' % (m.group(3), m.group(4), m.group(5))]
            used_end = False
            for i, (k, v) in enumerate(items):
                if k == 'L':
                    lines.append('%s%s:' % (v, tag))
                    continue
                st = re.sub(r'\bgoto (L_[0-9a-f]{8})\b', lambda g: 'goto %s%s' % (g.group(1), tag), v.group(1))
                last = i == len(items) - 1
                def ret(r):
                    nonlocal used_end
                    if last and r.start() == 0:
                        return 's.esp += %du;' % (4 + int(r.group(1)))
                    used_end = True
                    return '{ s.esp += %du; goto %s; }' % (4 + int(r.group(1)), end)
                st = re.sub(r'RETURN\((\d+)\);', ret, st)
                lines.append('    %s  // %s %s' % (st, v.group(2), v.group(3)))
            if used_end:
                lines.append('%s:' % end)
                lines.append('    ;  // %s inlined return' % m.group(4))
            return '\n'.join(lines)
        out[a] = CALL_SITE.sub(sub, src) if leaves else src
    print('inline: %d leaf functions, %d call sites' % (len(leaves), sites), flush=True)
    return out


def unaligned_fp(src):
    """Float/double accesses made byte-safe (MFU/MDU): functions in port/recomp/fnv_unaligned_fp.txt write floats
    at addresses that are not multiples of 4, which fault in FNV_ALIGNED_FP builds."""
    return re.sub(r'\bM([FD])\(', r'M\1U(', src)


def load_hooks():
    return load_addr_list(game.HOOKS)


def load_addr_list(name):
    """Addresses listed in port/recomp/<name> (one hex address per line, # comments)."""
    p = ROOT / 'port/recomp' / name
    if not p.exists():
        return set()
    out = set()
    for line in p.read_text().splitlines():
        line = line.split('#')[0].strip()
        if line:
            out.add(int(line, 16))
    return out


LOCAL_HEAD = re.compile(r'^void (f_[0-9a-f]{8})\(FnvCpu& s\)\n\{\n    FNV_ENTER\((0x[0-9a-f]{8}u)\);\n')
LOCAL_FIELDS = [('eax', r'\bs\.eax\b|\bSAHF\('), ('ecx', r'\bs\.ecx\b'), ('edx', r'\bs\.edx\b'), ('ebx', r'\bs\.ebx\b'),
                ('esp', r'.'), ('ebp', r'\bs\.ebp\b'), ('esi', r'\bs\.esi\b'), ('edi', r'\bs\.edi\b'),
                ('flags', r'\bs\.(zf|sf|cf|of|pf)\b|\b(LOGICF|ADDF|SUBF|SAHF)\('), ('df', r'\bs\.df\b'),
                ('x87', r'\b(ST|FPUSH|FPOP|FSW|FCOM)\(|\bs\.(c0|c2|c3|depth|st)\b')]


def local_regs(src, summ=None, stats=None):
    """A lifted body with its registers in locals (FnvLocal, port/recomp/fnv_recomp.h): `s` becomes the local view
    and the parameter `s_`. The mask names the fields the body uses (macros included: the stack macros use esp,
    the flag macros set all five flags). x87 bodies get constant stack slots (tools/x87_static.py, mask bit 2048)
    when the pass can prove the depth, else the run-time stack (bit 1024)."""
    m = LOCAL_HEAD.match(src)
    if not m:
        return src                              # host intrinsics: no body of their own
    static = None
    if summ and int(m.group(2)[2:10], 16) < CRT_LO and x87_static.X87_ANY.search(src, m.end()):
        try:
            n_in, _, din, _ = x87_static.analyze(src, summ)
            lines = x87_static.rewrite(src, summ, n_in, din, check=X87_CHECK)
            static = n_in
            src = '\n'.join(lines)
        except x87_static.Fail:
            pass
        if stats is not None:
            stats[0 if static is not None else 1] += 1
    mask = sum(1 << i for i, (_, pat) in enumerate(LOCAL_FIELDS) if re.search(pat, src[m.end():]))
    if static is not None:
        nslots = max([int(x) for x in re.findall(r'x87_\[(\d+)\]', src)] + [0]) + 1
        x87 = '    double x87_[%d];\n    int x87b_ = s_.depth;\n' % nslots
        x87 += ''.join('    x87_[%d] = s_.st[x87b_ - %d];\n' % (j, static - j) for j in range(static))
        if X87_CHECK:
            x87 += '    X87CHK_IN(x87b_, %d, %s);\n' % (static, m.group(2))
        mask = (mask & ~1024) | 2048
        return ('void %s(FnvCpu& s_)\n{\n    FNV_ENTER(%s);\n%s    FnvLocal<%#xu> s(s_);\n'
                % (m.group(1), m.group(2), x87, mask) + src[m.end():])
    x87 = '    double x87_[8];\n' if mask & 1024 else ''        # FnvX87Local's stack, outside the FnvLocal object
    return ('void %s(FnvCpu& s_)\n{\n    FNV_ENTER(%s);\n%s    FnvLocal<%#xu> s(s_%s);\n'
            % (m.group(1), m.group(2), x87, mask, ', x87_' if x87 else '')
            + src[m.end():])


X87_CHECK = True   # X87CHK macros: no-ops unless the build defines FNV_X87_CHECK


def entries_of(img, units, text):
    starts = sorted({int(f['address'], 16) for u in units for f in u['functions']})
    sizes = {}
    for u in units:
        for f in u['functions']:
            a = int(f['address'], 16)
            sizes[a] = max(sizes.get(a, 0), f['size'])
    ent = set(starts)
    pe = struct.unpack_from('<I', img.data, 0x3c)[0]
    pe_entry = img.base + struct.unpack_from('<I', img.data, pe + 0x28)[0]
    ent.add(pe_entry)
    from_data = 0
    for site in img.relocs():
        if text[0] <= site < text[1]:
            continue                            # immediates are found while lifting; jump tables are labels
        v = img.u32(site)
        if v is not None and text[0] <= v < text[1]:
            ent.add(v)
            from_data += 1
    return starts, sizes, ent, pe_entry, from_data


SAVED_BITS = {'ebx': 8, 'ebp': 32, 'esi': 64, 'edi': 128}     # FnvLocal mask bits of the callee-saved registers


def _saved_scan(chunk):
    """saved_inputs' per-function scan for some entries: ({entry: mask}, {entry: [(callee, registers)]})."""
    import capstone
    from capstone import x86_const as X
    code, tstart, sizes, text = _W['si']
    cs = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    cs.detail = True
    reg_id = {'ebx': X.X86_REG_EBX, 'ebp': X.X86_REG_EBP, 'esi': X.X86_REG_ESI, 'edi': X.X86_REG_EDI}
    subs = {X.X86_REG_EBX: (X.X86_REG_BX, X.X86_REG_BL, X.X86_REG_BH), X.X86_REG_ESI: (X.X86_REG_SI,),
            X.X86_REG_EDI: (X.X86_REG_DI,), X.X86_REG_EBP: (X.X86_REG_BP,)}
    out, edges = {}, {}                         # edges: f -> [(callee, registers still unwritten at the call)]
    for e in chunk:
        if not (text[0] <= e < text[1]):
            continue
        end = e + sizes[e] if sizes.get(e) else min(e + 0x4000, text[1])
        pending, mask = dict(reg_id), 0
        n = 0
        for ins in cs.disasm(code[e - tstart:end - tstart], e):
            n += 1
            try:
                rd, wr = ins.regs_access()
            except capstone.CsError:
                break
            # a direct call, or a jump out of the function, passes the unwritten registers through to its target
            if ins.mnemonic in ('call', 'jmp') and ins.operands and ins.operands[0].type == X.X86_OP_IMM:
                tgt = ins.operands[0].imm
                if ins.mnemonic == 'call' or not (e <= tgt < end):
                    pm = sum(SAVED_BITS[r] for r in pending)
                    if pm:
                        edges.setdefault(e, []).append((tgt, pm))
            for name, r in list(pending.items()):
                fam = (r,) + subs[r]
                if ins.mnemonic == 'push' and ins.op_str == name:
                    continue                    # saving it: not a use
                reads = any(x in fam for x in rd)
                writes = any(x in fam for x in wr)
                zeroing = ins.mnemonic in ('xor', 'sub') and ins.op_str == '%s, %s' % (name, name)
                if reads and not zeroing:
                    mask |= SAVED_BITS[name]
                    del pending[name]
                elif writes:
                    del pending[name]
            if not pending or n > 4000 or (not sizes.get(e) and ins.mnemonic in ('ret', 'retn')):
                break
        if mask:
            out[e] = mask
    return out, edges


def saved_inputs(img, entries, sizes, text):
    """Callee-saved registers each function reads as inputs, as FnvLocal mask bits. MSVC's whole-program
    optimisation gives some internal functions custom conventions that pass values in esi/edi/ebx; calls to those must
    store the registers (RCALLKS). For each register, the first instruction in address order that touches it other
    than the `push` that saves it decides: a read (not a zeroing idiom) means input. Address order is not path order,
    so a read in an earlier-placed block also counts: the error is towards storing more, which is safe."""
    tsec = next(s for s in img.sections if s['name'] == '.text')
    _W['si'] = (img.data[tsec['raw']:tsec['raw'] + tsec['rsize']], tsec['start'], sizes, text)
    ent = sorted(entries)
    jobs = lift_jobs()
    if jobs > 1:
        n = jobs * 8
        with _pool(jobs) as pool:
            parts = pool.map(_saved_scan, [ent[i * len(ent) // n:(i + 1) * len(ent) // n] for i in range(n)])
    else:
        parts = [_saved_scan(ent)]
    _W.clear()
    out, edges = {}, {}
    for o, ed in parts:
        out.update(o)
        edges.update(ed)
    # transitive closure: reading through a callee counts as reading
    changed = True
    while changed:
        changed = False
        for f, lst in edges.items():
            m = out.get(f, 0)
            for tgt, pm in lst:
                m |= out.get(tgt, 0) & pm
            if m != out.get(f, 0):
                out[f] = m
                changed = True
    return out


class LazySavedInputs(dict):
    """Fallout 3: saved_inputs computed per call target when a call is lifted. Its functions are found from the
    relocations, immediates and calls, and ~30k of the 82k lifted ones are only discovered while lifting, so a scan of
    the entry list missed them: a call to 0x445980 (Havok's per-island pool, edi is its input) kept the caller's
    stale edi and Havok read a garbage pool (the new-game crash, 2026-12-22). Registers a callee passes through
    unwritten to its own direct callees count as read when those read them."""

    def __init__(self, img, sizes, text):
        super().__init__()
        tsec = next(s for s in img.sections if s['name'] == '.text')
        self.si = (img.data[tsec['raw']:tsec['raw'] + tsec['rsize']], tsec['start'], sizes, text)
        self.busy = set()
        sys.setrecursionlimit(max(sys.getrecursionlimit(), 50000))

    def get(self, f, default=None):
        if f not in self:
            self[f] = self._compute(f)
        return dict.get(self, f) or default

    def _compute(self, f):
        if f in self.busy:                      # a call cycle: what is known so far
            return 0
        self.busy.add(f)
        _W['si'] = self.si
        o, ed = _saved_scan([f])
        m = o.get(f, 0)
        for tgt, pm in ed.get(f, []):
            if m & pm != pm:
                m |= (self.get(tgt) or 0) & pm
        self.busy.discard(f)
        return m


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--exe', required=True)
    ap.add_argument('--shards', type=int, default=64)
    ap.add_argument('--only', default='', help='comma-separated entries (a quick partial build for testing)')
    ap.add_argument('--no-cache', action='store_true')
    a = ap.parse_args()
    t0 = time.time()
    img = Image(a.exe)
    tsec = next(s for s in img.sections if s['name'] == '.text')
    text = (tsec['start'], tsec['start'] + tsec['vsize'])
    # Fallout 3 has no decompilation: its functions are found from the relocations, immediates and calls alone
    units = json.loads((Path(DECOMP_DIR) / 'build/units.json').read_text())['units'] if game.FNV else []
    names = {}
    for u in units:
        for f in u['functions']:
            names.setdefault(int(f['address'], 16), f['symbol'])
        for k, v in u.get('symbols', {}).items():
            names.setdefault(int(v, 0), k)
    if not game.FNV:
        names.update(FO3_NAMES)
    starts, sizes, ent, pe_entry, from_data = entries_of(img, units, text)
    if a.only:
        ent = {int(x, 16) for x in a.only.split(',')}
    print('entries: %d (%d recipe starts, %d from data fixups), entry point %#x' %
          (len(ent), len(starts), from_data, pe_entry), flush=True)
    rc = Recompiler(a.exe, text, starts, sizes, names)
    pe = struct.unpack_from('<I', img.data, 0x3c)[0]
    iat_rva, iat_size = struct.unpack_from('<II', img.data, pe + 24 + 96 + 12 * 8)
    rc.iat = (img.base + iat_rva, img.base + iat_rva + iat_size)   # import address table (fnv_iat in the runtime)
    rc.saved_in = saved_inputs(img, ent, sizes, text) if game.FNV else LazySavedInputs(img, sizes, text)
    print('callee-saved inputs: %s' % ('%d functions read ebx/esi/edi/ebp as inputs' % len(rc.saved_in) if game.FNV
                                       else 'per call target, while lifting'), flush=True)
    rc.run(sorted(ent), use_cache=not a.no_cache)
    OUT.mkdir(parents=True, exist_ok=True)
    for old in OUT.glob('recomp_*.cpp'):
        old.unlink()
    for k, src in enumerate(rc.shards(a.shards)):
        (OUT / ('recomp_%02d.cpp' % k)).write_text(src)
    print('x87: %d bodies with static depth, %d with the run-time stack' % tuple(rc.x87_stats), flush=True)
    from collections import Counter
    unsup = Counter(v.split(' ')[0] for v in rc.unsupported.values())
    report = dict(entries=len(ent), lifted=len(rc.lifted), traps=len(rc.traps), unsupported=len(rc.unsupported),
                  unsupported_top=unsup.most_common(20), cache_hits=rc.cache_hits, entry_point='%#x' % pe_entry,
                  seconds=round(time.time() - t0))
    (OUT / 'report.json').write_text(json.dumps(report, indent=1))
    print(json.dumps(report, indent=1))


if __name__ == '__main__':
    main()
