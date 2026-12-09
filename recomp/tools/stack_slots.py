"""Stack slot promotion for lifted bodies (used by tools/recomp.py).

The game's code keeps most of its locals in the stack frame ([ebp - k]) and reloads them all the time. In the lifted
C++ those are guest memory accesses, and since any guest store may alias any other, the compiler keeps every one of
them. This pass proves, per function, which frame bytes nothing outside the function reads or writes, and turns the
accesses to them into accesses to a local byte array (`fr_`) at constant offsets, which the compiler keeps in
registers.

Frame model: offsets relative to esp at entry (the return address is at 0..3). The pass tracks esp and ebp as offsets
through the body (push/pop, sub/add esp, mov ebp,esp / mov esp,ebp, pop ebp restoring a pushed value, calls). A call
pops the callee's `ret n` when known; otherwise n is the bytes pushed since the last call, or 0 when the caller adds
to esp right after (cdecl).

A frame byte below the return address is promoted unless
- it lies at or above an escaped frame address (one computed into a value: lea, mov reg/mem, esp/ebp, push of a frame
  address, an indexed access; whatever it points at extends upwards), or above the saved ebp,
- it is in a callee's argument window [esp, esp + n) at a call (n: the callee's `ret n`, the `add esp` after the call,
  or the bytes pushed since the previous call, whichever is largest),
- an access the pass cannot place (a statement with several pushes, an access through an unknown esp) touches it,
- an access that touches it also touches a byte that is not promoted (fixpoint).
Bodies are left alone when they call frame helpers (EH/SEH prologs, alloca/chkstk, setjmp), assign esp/ebp in a way
the model does not follow, or reach a statement with esp in two states.

FNV_SSP_CHECK builds keep every promoted store in memory too and compare every promoted load with memory, logging
the first mismatches (a byte someone else wrote: the analysis missed an escape).
"""
import re

LINE = re.compile(r'^    (.*?)  // ([0-9a-f]{8}) (.*)$')
LABEL = re.compile(r'^(L_\w+):$')
MEM = re.compile(r'\b(M8|M16|M32|M64|MF|MD|MFU|MDU)\(\(uint32_t\)\(0u \+ s\.(esp|ebp)(?: ([+-]) (0x[0-9a-f]+)u)?\)\)')
SIZE = {'M8': 1, 'M16': 2, 'M32': 4, 'M64': 8, 'MF': 4, 'MD': 8, 'MFU': 4, 'MDU': 8}
REG = re.compile(r'\bs\.(esp|ebp)\b')
ARITH_ESP = re.compile(r'^\{ uint32_t a_ = s\.esp, b_ = (0x[0-9a-f]+)u, r_ = a_ ([+-]) b_; (?:ADDF|SUBF)\(a_, b_, r_, 32\); '
                       r's\.esp = \(uint32_t\)\(r_\); \}$')
TERMINAL = re.compile(r'(?:^|[;{}])\s*(goto L_\w+|RETURN\(.*\)|RJMP\(.*\)|TAILCALL\(.*\)|return)\s*;\s*$|'
                      r'^\{ s\.esp \+= \d+u; goto L_\w+; \}$')
GOTO = re.compile(r'\bgoto (L_\w+)')
# RCALLIAT[K](slot index, slot, ret): the middle argument is skipped, the target (an index) is an unknown callee
CALL = re.compile(r'\b(RCALL[A-Z]*)\(([^,]+), (?:0x[0-9a-f]{8}u, )?(0x[0-9a-f]{8})u\)')
PUSH1 = re.compile(r'^PUSH\(([^;]*)\);$')
POP1 = re.compile(r'^s\.(e[a-ds][xip]|ebp) = \(uint32_t\)\(POP\(\)\);$')
FRAME_HELPER = re.compile(r'EH_prolog|EH_epilog|SEH_prolog|SEH_epilog|chkstk|alloca|setjmp|longjmp|NLG_|'
                          r'local_unwind|security_check|_except_handler', re.I)
FS0_ESP = re.compile(r'M32\(\(uint32_t\)\(s\.fs_base \+ \(uint32_t\)\(0u \+ 0x0u\)\)\) = \(uint32_t\)\(s\.esp\);')


class Bail(Exception):
    pass


def parse(src):
    stmts, labels, pend = [], {}, []
    for ln in src.split('\n'):
        m = LABEL.match(ln)
        if m:
            pend.append(m.group(1))
            continue
        m = LINE.match(ln)
        if m:
            for l in pend:
                labels[l] = len(stmts)
            pend = []
            stmts.append(m.group(1))
    return stmts, labels


def disp_of(sign, hexv):
    return (int(hexv, 16) * (-1 if sign == '-' else 1)) if hexv else 0


class Facts:
    def __init__(self):
        self.access = {}        # (stmt, kind, pos) -> (F, size); kind: 'm' memory macro, 'push', 'pop'
        self.blocked = set()    # frame bytes that stay in memory
        self.escape = None      # lowest escaped frame offset
        self.top = None         # saved ebp slot (the frame's locals are below it)

    def esc(self, off):
        self.escape = off if self.escape is None else min(self.escape, off)

    def block(self, lo, n):
        self.blocked.update(range(lo, lo + n))


def step(stmts, k, st, fx, ret_pop, names, policy=0):
    """Statement k at state st = (esp, ebp, saved, pushed): esp/ebp offsets (None: unknown), saved: ((F, ebp), ...)
    for pushed ebp values, pushed: bytes pushed since the last call. Returns the new state."""
    t = stmts[k]
    esp, ebp, saved, pushed, ex = st
    for key in [key for key in fx.access if key[0] == k]:
        del fx.access[key]                      # a later, more cautious pass over this statement replaces the earlier
    if FS0_ESP.search(t):                       # an SEH registration record: the unwinder reads it from here up
        if esp is None:
            raise Bail('fs:0 with esp unknown')
        fx.esc(esp)
        return st
    m = ARITH_ESP.match(t)
    if m:
        if esp is None:
            raise Bail('esp arith unknown')
        d = int(m.group(1), 16)
        if d >= 1 << 31:
            d -= 1 << 32                        # add esp, -4 is lifted as + 0xfffffffc
        delta = -d if m.group(2) == '-' else d  # signed change of esp
        if abs(delta) > 0x10000:
            raise Bail('frame step too large')
        if delta < 0:
            # frame allocation (right after mov ebp, esp) is not an argument; later subs are (sub esp, 8; fstp [esp])
            alloc = k > 0 and stmts[k - 1] == 's.ebp = (uint32_t)(s.esp);'
            return (esp + delta, ebp, saved, pushed + (0 if alloc else -delta), ex)
        return (esp + delta, ebp, saved, max(0, pushed - delta), ex)
    if t == 's.ebp = (uint32_t)(s.esp);':
        if esp is None:
            raise Bail('ebp from unknown esp')
        if not ex:
            # an inlined frame placed by a guessed callee pop: its accesses are left in memory (they reach only its
            # own locals and the arguments pushed for it, all below the caller's esp, never the caller's locals)
            return (esp, ('g', esp), saved, 0, ex)
        if fx.top is None:
            fx.top = esp
        return (esp, esp, saved, 0, ex)
    if t == 's.esp = (uint32_t)(s.ebp);':
        if ebp is None:
            raise Bail('esp from unknown ebp')
        if isinstance(ebp, tuple):
            return (ebp[1], ebp, saved, 0, False)
        return (ebp, ebp, saved, 0, True)     # resynced: exact again
    m = re.fullmatch(r's\.esp \+= (\d+)u;', t)
    if m:                                       # an inlined leaf's ret
        if esp is None:
            raise Bail('inlined ret with esp unknown')
        return (esp + int(m.group(1)), ebp, saved, max(0, pushed - int(m.group(1))), ex)
    if re.fullmatch(r'\{ s\.esp \+= \d+u; goto L_\w+; \}', t) or re.fullmatch(r'if \(.*\) \{ s\.esp \+= \d+u; goto L_\w+; \}', t):
        return st                               # handled by the edge (see analyze)
    # memory operands at esp/ebp + constant
    for mm in MEM.finditer(t):
        off = esp if mm.group(2) == 'esp' else ebp
        if isinstance(off, tuple):
            continue                            # a guessed inlined frame (see above)
        if off is None:
            if mm.group(2) == 'esp':
                raise Bail('esp access unknown')
            continue                            # ebp is not our frame pointer here
        if mm.group(2) == 'esp' and not ex:
            # with a guessed esp, [esp + small] is the outgoing argument area (below our locals): leave it in memory
            if disp_of(mm.group(3), mm.group(4)) < 0x20 and mm.group(3) != '-':
                continue
            raise Bail('esp access with guessed esp')
        fx.access[(k, 'm', mm.start())] = (off + disp_of(mm.group(3), mm.group(4)), SIZE[mm.group(1)])
    rest = MEM.sub('M_', t)
    cm = CALL.search(rest)
    if cm:
        tgt = cm.group(2).strip()
        if tgt.startswith('f_') and names and FRAME_HELPER.search(names.get(int(tgt[2:], 16), '') or ''):
            raise Bail('frame helper')
        if esp is None:
            raise Bail('call with esp unknown')
        n = ret_pop.get(int(tgt[2:], 16)) if tgt.startswith('f_') else None
        nxt = stmts[k + 1] if k + 1 < len(stmts) else ''
        am = ARITH_ESP.match(nxt)
        cdecl_add = int(am.group(1), 16) if am and am.group(2) == '+' else 0
        if cdecl_add >= 1 << 31:
            cdecl_add = 0                       # add esp, -k: not a cleanup
        window = max(n or 0, cdecl_add, pushed)
        if window > 0x10000:
            raise Bail('argument window too large')
        fx.block(esp - 4, 4 + window)           # return address and arguments
        # unknown callee: policy 0 guesses it pops what was pushed since the last call (stdcall/thiscall with
        # arguments), policy 1 that it pops nothing (no stack arguments, or cdecl cleaned up later)
        if n is None and not cdecl_add and policy == 0 and pushed and later_needs(stmts, k, ret_pop) > 0:
            pop = 0                             # the pushes belong to a later call (see later_needs)
        else:
            pop = n if n is not None else (0 if cdecl_add or policy == 1 else pushed)
        if REG.search(rest[:cm.start()] + rest[cm.end():]):
            raise Bail('esp/ebp next to a call')
        return (esp + pop, ebp, saved, 0, ex and n is not None)
    m = PUSH1.match(rest)
    if m:
        if esp is None:
            raise Bail('push with esp unknown')
        x = m.group(1)
        F = esp - 4
        if x.strip() == 's.ebp':
            if ebp is not None and not isinstance(ebp, tuple) and fx.top is not None:
                fx.esc(ebp)                     # pushing our own frame pointer as data
            saved = tuple(p for p in saved if p[0] != F) + ((F, ebp),)
        elif REG.search(x):
            rm = re.search(r's\.(esp|ebp)(?: ([+-]) (0x[0-9a-f]+)u)?', x)
            off = esp if rm.group(1) == 'esp' else ebp
            if isinstance(off, tuple):
                off = None
                if rm.group(1) == 'ebp':
                    rm = None
            if off is None:
                if rm is not None and rm.group(1) == 'esp':
                    raise Bail('push of unknown esp')
            else:
                fx.esc(off + disp_of(rm.group(2), rm.group(3)))
        if ex:
            fx.access[(k, 'push', 0)] = (F, 4)  # promotable only where esp is exact
        return (F, ebp, saved, pushed + 4, ex)
    m = POP1.match(rest)
    if m:
        if esp is None:
            raise Bail('pop with esp unknown')
        F = esp
        if ex:
            fx.access[(k, 'pop', 0)] = (F, 4)
        if m.group(1) == 'ebp':
            d = dict(saved)
            ebp = d.get(F)
        return (esp + 4, ebp, saved, max(0, pushed - 4), ex)
    n_push, n_pop = len(re.findall(r'\bPUSH\(', rest)), len(re.findall(r'\bPOP\(\)', rest))   # not FPUSH/FPOP
    if n_push or n_pop:
        if esp is None:
            raise Bail('pushes with esp unknown')
        if ex:
            fx.block(esp - 4 * n_push, 4 * (n_push + n_pop))
        if REG.search(re.sub(r'\bPUSH\(s\.e[a-ds][xip]\)', '', rest)):
            raise Bail('esp/ebp in a multi-push')
        return (esp - 4 * n_push + 4 * n_pop, ebp, saved, pushed + 4 * n_push, ex)
    for rm in REG.finditer(rest):
        if re.match(r's\.(esp|ebp) (=|\+=|-=) ', rest[rm.start():]):
            raise Bail('esp/ebp assigned')
        off = esp if rm.group(1) == 'esp' else ebp
        if isinstance(off, tuple):
            continue                            # an address in a guessed inlined frame: below our locals
        if off is None:
            if rm.group(1) == 'esp':
                raise Bail('esp value unknown')
            continue
        tail = rest[rm.start():]
        mi = re.match(r's\.(?:esp|ebp) \+ s\.e\w\w(?:\s*\*\s*\d+u?)?(?: ([+-]) (0x[0-9a-f]+)u)?\)', tail)
        if mi:                                  # indexed: an array in the frame, from its base upwards
            fx.esc(off + disp_of(mi.group(1), mi.group(2)))
            continue
        if re.match(r's\.(?:esp|ebp) [+-] s\.', tail):
            fx.esc(off - 0x10000)               # some other computed address: the whole frame
            continue
        m2 = re.match(r's\.(?:esp|ebp)(?: ([+-]) (0x[0-9a-f]+)u)?', tail)
        fx.esc(off + disp_of(m2.group(1), m2.group(2)))
    if re.search(r'\bRETURN\(', t) and not GOTO.search(t):   # (a switch ends in an unreachable RETURN)
        return (None, None, (), 0, True)
    return st


def later_needs(stmts, k, ret_pop):
    """After an unknown call at k: bytes the next call with a known argument window needs beyond what is pushed after
    k (> 0: the earlier pushes are its arguments, so the unknown callee popped none of them). Straight-line only."""
    pushed_after = 0
    for i in range(k + 1, min(len(stmts), k + 40)):
        t = stmts[i]
        if re.search(r'\bgoto\b|\bRETURN\(|\bRJMP\(|\bTAILCALL\(', t):
            return 0
        pushed_after += 4 * len(re.findall(r'\bPUSH\(', MEM.sub('M_', t)))
        am = ARITH_ESP.match(t)
        if am and am.group(2) == '-' and int(am.group(1), 16) < 0x100:
            pushed_after += int(am.group(1), 16)
        cm = CALL.search(t)
        if cm:
            tgt = cm.group(2).strip()
            n = ret_pop.get(int(tgt[2:], 16)) if tgt.startswith('f_') else None
            nxt = stmts[i + 1] if i + 1 < len(stmts) else ''
            am2 = ARITH_ESP.match(nxt)
            add = int(am2.group(1), 16) if am2 and am2.group(2) == '+' and int(am2.group(1), 16) < 0x1000 else 0
            w = max(n or 0, add)
            return w - pushed_after if (n is not None or add) else 0
    return 0


def analyze(src, ret_pop, names=None):
    try:
        return analyze1(src, ret_pop, names, 0)
    except Bail as e:
        if not str(e).startswith('merge'):
            raise
    return analyze1(src, ret_pop, names, 1)


def analyze1(src, ret_pop, names, policy):
    """Promoted accesses of one body: {(stmt, kind, pos): (F, size)} and the statements."""
    stmts, labels = parse(src)
    if len(stmts) < 3 or stmts[0] != 'PUSH(s.ebp);' or stmts[1] != 's.ebp = (uint32_t)(s.esp);':
        raise Bail('no ebp frame')
    fx = Facts()
    state = [None] * len(stmts)
    state[0] = (0, None, (), 0, True)
    work = [0]
    budget = 20 * len(stmts) + 1000
    while work:
        budget -= 1
        if budget < 0:
            raise Bail('no fixpoint')
        k = work.pop()
        t = stmts[k]
        new = step(stmts, k, state[k], fx, ret_pop, names, policy)
        succ = []
        for g in GOTO.findall(t):
            if g not in labels:
                raise Bail('goto outside')
            e2 = new
            gm = re.search(r'\{ s\.esp \+= (\d+)u; goto ' + g + r'; \}', t)
            if gm:                              # an inlined leaf's early ret
                if new[0] is None:
                    raise Bail('inlined ret unknown')
                e2 = (new[0] + int(gm.group(1)), new[1], new[2], max(0, new[3] - int(gm.group(1))), new[4])
            succ.append((labels[g], e2))
        if not TERMINAL.search(t) and k + 1 < len(stmts):
            succ.append((k + 1, new))
        for s2, e2 in succ:
            if state[s2] is None:
                state[s2] = e2
                work.append(s2)
            elif state[s2] != e2:
                a, b = state[s2], e2
                ea, eb = (a[1][1] if isinstance(a[1], tuple) else a[1]), (b[1][1] if isinstance(b[1], tuple) else b[1])
                if a[0] == b[0] and ea == eb and a[1] != b[1]:
                    a = (a[0], ('g', ea), a[2], a[3], a[4])     # exact meets guessed: keep the cautious one
                    b = (b[0], ('g', eb), b[2], b[3], b[4])
                if a[0] != b[0] or a[1] != b[1]:
                    raise Bail('merge: stmt %d %s vs %s' % (s2, a[:2], b[:2]))
                m2 = (a[0], a[1], tuple(sorted(set(a[2]) & set(b[2]))), min(256, max(a[3], b[3])), a[4] and b[4])
                if m2 != state[s2]:
                    state[s2] = m2
                    work.append(s2)
    top = fx.top if fx.top is not None else -4
    limit = top if fx.escape is None else min(top, fx.escape)
    blocked = set(fx.blocked)
    # pushes are promoted only in the prologue (local allocations such as push ecx); later pushes are arguments
    labelled = set(labels.values())
    first_ctrl = next((i for i, t in enumerate(stmts)
                       if i in labelled or re.search(r'\bRCALL|\bgoto\b|\bRETURN\(|\bRJMP\(|\bTAILCALL\(', t)), len(stmts))
    acc = {}
    for key, (F, n) in fx.access.items():
        if F >= 0 or F + n > limit or (key[1] == 'push' and key[0] >= first_ctrl):
            blocked.update(range(F, F + n))
        else:
            acc[key] = (F, n)
    changed = True
    while changed:
        changed = False
        for key in list(acc):
            F, n = acc[key]
            bs = range(F, F + n)
            if any(b in blocked for b in bs):
                del acc[key]
                if not all(b in blocked for b in bs):
                    blocked.update(bs)
                    changed = True
    return acc, stmts


FR = {'M8': 'FR8', 'M16': 'FR16', 'M32': 'FR32', 'M64': 'FR64', 'MF': 'FRF', 'MD': 'FRD', 'MFU': 'FRF', 'MDU': 'FRD'}


def rewrite(src, acc):
    """The body with promoted accesses on `fr_` (declared by the caller of this function: see promote())."""
    if not acc:
        return src, 0
    lo = min(F for F, _ in acc.values()) & ~7
    hi = max(F + n for F, n in acc.values())
    by_stmt = {}
    for (k, kind, pos), (F, n) in acc.items():
        by_stmt.setdefault(k, []).append((pos, kind, F - lo))
    out, k = [], 0
    for ln in src.split('\n'):
        m = LINE.match(ln)
        if not m:
            out.append(ln)
            continue
        t = m.group(1)
        for pos, kind, off in sorted(by_stmt.get(k, ()), reverse=True):
            if kind == 'm':
                mm = MEM.match(t, pos)
                addr = t[mm.start() + len(mm.group(1)) + 1:mm.end() - 1]
                t = t[:mm.start()] + '%s(%d, %s)' % (FR[mm.group(1)], off, addr) + t[mm.end():]
            elif kind == 'push':
                x = PUSH1.match(t).group(1)
                t = '{ uint32_t v__ = (uint32_t)(%s); s.esp -= 4; FR32(%d, s.esp) = v__; }' % (x, off)
            else:
                r = POP1.match(t).group(1)
                t = 's.%s = (uint32_t)(FR32(%d, s.esp)); s.esp += 4;' % (r, off)
        out.append('    ' + t + ln[len(m.group(1)) + 4:])
        k += 1
    return '\n'.join(out), hi - lo


HEAD = re.compile(r'^(void f_[0-9a-f]{8}\(FnvCpu& s\)\n\{\n    FNV_ENTER\(0x[0-9a-f]{8}u\);\n)')


def promote(src, ret_pop, names=None):
    """(new body, promoted access count); the body unchanged when nothing can be promoted."""
    try:
        acc, _ = analyze(src, ret_pop, names)
    except Bail:
        return src, 0
    if not acc:
        return src, 0
    body, size = rewrite(src, acc)
    lo = min(F for F, _ in acc.values()) & ~7
    m = HEAD.match(body)
    if not m:
        return src, 0
    return (m.group(1) + '    alignas(8) uint8_t fr_[%d]; FR_INIT(s.esp, %d, %d);\n' % (size, lo, size) + body[m.end():],
            len(acc))
