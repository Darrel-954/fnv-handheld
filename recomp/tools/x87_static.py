"""Static x87 stack depth for lifted bodies (used by tools/recomp.py).

The lifter emits x87 code against a run-time stack (`ST(i)`, `FPUSH`, `FPOP` over `s.st[s.depth - 1 - i]`). Inside a
function the depth at every instruction is almost always fixed relative to the depth at entry, so each `ST(i)` names
a fixed slot. This pass finds that relative depth by data flow over the lifted statements and rewrites the body to use
a local array with constant indices (`x87_[k]`), which the compiler keeps in registers. The FnvCpu's x87 stack is
then touched only where another function can see it:

- entry: the function's stack inputs (slots it reads or pops below its entry depth) are loaded;
- calls: `depth` is stored, and the callee's inputs; after the call, the callee's inputs and results are reloaded;
- returns, tail jumps, traps: `depth` and every live slot are stored.

Each function gets a summary (n_in, delta): how many slots below its entry depth it reads, and its net depth change
at return. A direct call uses the callee's summary. An indirect call (or a callee without one) is assumed to push one
result when the code after it reads ST(0) or pops before pushing, else nothing; the check build (FNV_X87_CHECK)
verifies every call site at run time. Bodies the pass cannot prove (depth differs where paths merge, a depth that is
assigned, an unknown call with live slots) keep the run-time stack.
"""
import re

import game as _game
FNV_GAME = _game.FNV

TOK = re.compile(r'ST\((\d)\)|FPUSH\(|FPOP\(\)|s\.depth\b(\s*=(?!=))?|FSW\(\)|'
                 r'\b(RCALL[A-Z]*|RJMP|TAILCALL|RETURN|fnv_trap)\(|\bgoto (L_\w+)|\breturn;')
LINE = re.compile(r'^    (.*?)  // ([0-9a-f]{8}) ')
LABEL = re.compile(r'^(L_\w+):$')
TERMINAL = re.compile(r'(?:^|[;{}])\s*(goto L_\w+|RETURN\(.*\)|RJMP\(.*\)|TAILCALL\(.*\)|return)\s*;\s*$|^\{ s\.esp \+= \d+u; goto L_\w+; \}$')
DIRECT = re.compile(r'\s*(f_[0-9a-f]{8})\s*,')
X87_ANY = re.compile(r'ST\(\d\)|FPUSH\(|FPOP\(\)')
NEXT_X87 = re.compile(r'ST\(\d\)|FPUSH\(|FPOP\(\)|\bRCALL[A-Z]*\(')
MAX_SLOTS = 16


class Fail(Exception):
    pass


def close_paren(t, i):
    """Index of the ')' matching the '(' at t[i-1] (string literals skipped)."""
    n, q = 1, False
    while i < len(t):
        ch = t[i]
        if q:
            if ch == '\\':
                i += 1
            elif ch == '"':
                q = False
        elif ch == '"':
            q = True
        elif ch == '(':
            n += 1
        elif ch == ')':
            n -= 1
            if n == 0:
                return i
        i += 1
    raise Fail('unbalanced')


def parse(src):
    """Body lines -> (stmts, label_index). stmts: [(text, addr, labels_before)]."""
    lines = src.split('\n')
    stmts, labels, pend = [], {}, []
    for ln in lines:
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


def reaches_below(t, r):
    """Skyrim lookahead step: follow the depth r (relative to just after the call) through one statement. Returns
    (True, r) as soon as a slot below 0 is read or popped, else (False, r); a push's operand is read before it."""
    i = 0
    while True:
        m = X87_ANY.search(t, i)
        if not m:
            return False, r
        g = m.group(0)
        if g.startswith('ST('):
            if r - 1 - int(g[3]) < 0:
                return True, r
            i = m.end()
        elif g.startswith('FPUSH('):
            j = close_paren(t, m.end())
            below, r2 = reaches_below(t[m.end():j], r)
            if below:
                return True, r
            r = r2 + 1
            i = j + 1
        else:
            r -= 1
            if r < 0:
                return True, r
            i = m.end()


def lookahead_result_tes5(stmts, i, rest):
    """Skyrim: after an unknown call, 1 if the straight-line code up to the next call or exit reads or pops a slot
    below the call's depth. The MSVC convention has an empty x87 stack at every call, so such a slot can only be the
    callee's float result. 0x006abbf0 (`call [edx+4]; fld [const]; fcompp`) pushes before it reads the result: the
    first-token rule below took it for an input of the function, every call left the stack one slot lower, and the
    slots below the array overwrote the host stack (crash after New Game, 2026-12-23)."""
    r = 0
    for t in [rest] + stmts[i + 1:i + 40]:
        cut = re.search(r'\bRCALL[A-Z]*\(', t)
        below, r = reaches_below(t[:cut.start()] if cut else t, r)
        if below:
            return 1
        if cut or TERMINAL.search(t):
            break
    return lookahead_result_first(stmts, i, rest)


def lookahead_result(stmts, i, rest):
    if _game.TES5:
        return lookahead_result_tes5(stmts, i, rest)
    return lookahead_result_first(stmts, i, rest)


def lookahead_result_first(stmts, i, rest):
    """After an unknown call: 1 if the code that follows reads ST or pops before pushing (a float result), else 0."""
    texts = [rest] + stmts[i + 1:i + 40]
    for t in texts:
        m = NEXT_X87.search(t)
        if m:
            g = m.group(0)
            return 1 if g.startswith('ST(') or g.startswith('FPOP') else 0
        if TERMINAL.search(t):
            # Fallout 3: the code leaves (return, tail jump, goto) before touching the stack, so a float result may
            # pass through to the caller (0x7d9d80: `call [edx+0x398]; pop esi; pop ebp; ret` hands back the
            # virtual call's ST(0)); assuming none dropped it and the callers popped an empty stack (depth -1 wrote
            # below the slot array: host stack corruption, 2026-12-22). Undecided: the body keeps the run-time stack.
            if not FNV_GAME:
                raise Fail('unknown call result undecided')
            return 0
    return 0


class Walk:
    """One statement at entry depth d. emit: build the rewritten text (needs n_in)."""

    def __init__(self, summ, stmts, i, n_in=0, emit=False, check=False):
        self.summ, self.stmts, self.i, self.n_in, self.emit, self.check = summ, stmts, i, n_in, emit, check
        self.lo = 0          # lowest slot touched (relative)
        self.hi = 0          # highest depth reached
        self.gotos = []      # (label, d, mem)
        self.mem = None      # depth the FnvCpu holds (relative), None: unknown
        self.rets = []       # depth at RETURN / RJMP result (None: unknown)
        self.unknown_live = False
        self.uses = False    # touches x87 slots

    def slot(self, p):
        self.lo = min(self.lo, p)
        if p >= MAX_SLOTS or p < -8:
            raise Fail('depth range')
        return 'x87_[%d]' % (p + self.n_in)

    def store(self, lo, d):
        return ''.join('s.c.st[x87b_ + %d] = x87_[%d]; ' % (p, p + self.n_in) for p in range(lo, d))

    def load(self, lo, d):
        return ''.join('x87_[%d] = s.c.st[x87b_ + %d]; ' % (p + self.n_in, p) for p in range(lo, d))

    def run(self, t, d):
        out, i = [], 0
        while True:
            m = TOK.search(t, i)
            if not m:
                out.append(t[i:])
                return ''.join(out), d
            out.append(t[i:m.start()])
            g = m.group(0)
            if g.startswith('ST('):
                self.uses = True
                out.append(self.slot(d - 1 - int(m.group(1))))
                i = m.end()
            elif g.startswith('FPUSH('):
                self.uses = True
                j = close_paren(t, m.end())
                inner, d2 = self.run(t[m.end():j], d)
                if d2 != d:
                    raise Fail('push inside push')
                out.append('(%s = (%s))' % (self.slot(d), inner))
                d += 1
                self.hi = max(self.hi, d)
                i = j + 1
            elif g.startswith('FPOP'):
                self.uses = True
                out.append('((void)0)')
                d -= 1
                self.lo = min(self.lo, d)
                i = m.end()
            elif g.startswith('s.depth'):
                if m.group(2):
                    raise Fail('depth assigned')
                out.append('(x87b_ + %d)' % d)
                i = m.end()
            elif g == 'FSW()':
                out.append('FSWD(x87b_ + %d)' % d)
                i = m.end()
            elif g.startswith('goto '):
                self.gotos.append((m.group(4), d, self.mem))
                out.append(g)
                i = m.end()
            elif g == 'return;':
                out.append(g)
                i = m.end()
            else:
                kind = m.group(3)
                j = close_paren(t, m.end())
                call = t[m.start():j + 1]
                if kind.startswith('RCALL'):
                    dm = DIRECT.match(t, m.end())
                    sm = self.summ.get(dm.group(1)) if dm else None
                    if sm is not None and sm[1] is not None:
                        n_c, dl = sm
                    else:
                        dl = lookahead_result(self.stmts, self.i, t[j + 1:])
                        n_c = None
                        if d != 0:
                            self.unknown_live = True
                    lo = (d - n_c) if n_c is not None else self.lo_bound()
                    d2 = d + dl
                    self.lo = min(self.lo, lo, d2)
                    self.hi = max(self.hi, d2)
                    if self.emit:
                        pre = ('' if self.mem == d else 's.c.depth = x87b_ + %d; ' % d) + self.store(lo, d)
                        post = self.load(lo, d2)
                        if self.check:
                            post += 'X87CHK(x87b_ + %d, %s); ' % (d2, call.rsplit(',', 1)[1].rstrip(')').strip())
                        out.append('do { %s%s; %s} while (0)' % (pre, call, post))
                    else:
                        out.append(call)
                    d = d2
                    self.mem = d2 if n_c is not None else None
                else:
                    if kind == 'RETURN':
                        self.rets.append(d)
                    elif kind == 'RJMP':
                        sm = self.summ.get(t[m.end():j].strip())
                        self.rets.append(d + sm[1] if sm is not None and sm[1] is not None else None)
                    elif kind == 'TAILCALL':
                        self.rets.append(None)
                    if self.emit:
                        dep = '' if self.mem == d else 's.c.depth = x87b_ + %d; ' % d
                        out.append('do { %s%s%s; } while (0)' % (dep, self.store(self.lo_bound(), d), call))
                    else:
                        out.append(call)
                i = j + 1

    def lo_bound(self):
        return -self.n_in


def analyze(src, summ):
    """Data flow over one lifted body. Returns (n_in, delta, depths, uses) or raises Fail."""
    stmts, labels = parse(src)
    if not stmts:
        raise Fail('empty')
    din = [None] * len(stmts)
    din[0] = 0
    work = [0]
    lo, rets, uses, unknown_live = 0, set(), False, False
    while work:
        k = work.pop()
        w = Walk(summ, stmts, k)
        _, dout = w.run(stmts[k], din[k])
        lo = min(lo, w.lo)
        uses |= w.uses
        unknown_live |= w.unknown_live
        rets.update(w.rets)
        succ = [(labels[l], dd) for l, dd, _ in w.gotos if l in labels]
        if len(succ) != len(w.gotos):
            raise Fail('goto outside body')
        if not TERMINAL.search(stmts[k]) and k + 1 < len(stmts):
            succ.append((k + 1, dout))
        for s2, dd in succ:
            if din[s2] is None:
                din[s2] = dd
                work.append(s2)
            elif din[s2] != dd:
                raise Fail('merge %d vs %d' % (din[s2], dd))
    if uses and unknown_live:
        raise Fail('unknown call with live slots')
    if any(x is None for x in din):
        raise Fail('unreachable statement')        # code the walk reached some other way: keep the run-time stack
    delta = rets.pop() if len(rets) == 1 else None
    return -lo, delta, din, uses


def mem_flow(stmts, labels, summ, n_in, din):
    """Per statement, the depth the FnvCpu already holds (relative to entry) when it starts, or None: lets calls and
    returns skip storing `depth` when it is already right. 0 at entry; set by every call to a callee with a summary
    (it leaves depth + delta), unknown after other calls; paths that disagree give None."""
    UNSET = object()
    mem = [UNSET] * len(stmts)
    mem[0] = 0
    work = [0]
    while work:
        k = work.pop()
        w = Walk(summ, stmts, k, n_in=n_in)
        w.mem = mem[k]
        _, dout = w.run(stmts[k], din[k])
        succ = [(labels[l], mm) for l, _, mm in w.gotos]
        if not TERMINAL.search(stmts[k]) and k + 1 < len(stmts):
            succ.append((k + 1, w.mem))
        for s2, mm in succ:
            if mem[s2] is UNSET:
                mem[s2] = mm
                work.append(s2)
            elif mem[s2] is not None and mem[s2] != mm:
                mem[s2] = None
                work.append(s2)
    return [None if m is UNSET else m for m in mem]


def rewrite(src, summ, n_in, din, check=False):
    """The body with constant x87 slots. src: a lifted body as tools/recomp.py makes it (header, statements, '}')."""
    stmts, labels = parse(src)
    mem = mem_flow(stmts, labels, summ, n_in, din)
    lines = src.split('\n')
    out, k = [], 0
    for ln in lines:
        m = LINE.match(ln)
        if not m:
            out.append(ln)
            continue
        w = Walk(summ, stmts, k, n_in=n_in, emit=True, check=check)
        w.mem = mem[k]
        new, _ = w.run(m.group(1), din[k])
        out.append('    ' + new + ln[len(m.group(1)) + 4:])
        k += 1
    return out


def summaries(lifted, rounds=8, skip=lambda a: False):
    """{'f_xxxxxxxx': (n_in, delta)} for every body the pass can analyze, iterated until stable. skip(a): bodies
    left to the run-time stack (the statically linked CRT, whose math helpers pass values between each other on the
    x87 stack in ways the model does not follow); their callers use the look-ahead guess. After the first round only
    bodies that call or tail-jump to a function whose summary changed are analyzed again."""
    ref = re.compile(r'\b(?:RCALL[A-Z]*|RJMP)\(\s*(f_[0-9a-f]{8})\b')
    callers = {}
    for a, src in lifted.items():
        for c in set(ref.findall(src)):
            callers.setdefault(c, []).append(a)
    summ = {}
    todo = list(lifted)
    for _ in range(rounds):
        changed = set()
        for a in todo:
            name = 'f_%08x' % a
            if skip(a):
                v = None
            else:
                try:
                    n_in, delta, _, _ = analyze(lifted[a], summ)
                    v = (n_in, delta)
                except Fail:
                    v = None
            if summ.get(name, 'x') != v:
                summ[name] = v
                changed.add(name)
        if not changed:
            break
        todo = sorted({a for c in changed for a in callers.get(c, ())})
    return summ
