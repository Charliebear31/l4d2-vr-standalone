# Translates Ghidra p-code (ExportPcode.java output) into C: one C function per x86 function.
# usage: python pc2c.py <pcode dir> <funcs.tsv> <indirect.tsv> <out dir> [--only addr,addr,...] [--noflagdce]
# Output: gen_NNN.c (about PER functions each), gen.h (prototypes), gen_table.c (address -> function).
# The generated code only needs fgm/rt/cpu.h.
import sys, os, re, collections

PER = 250
TABLE = 'gen_table'
# --reloc <pe file> <new base>: a DLL translated at a base other than its preferred one.
# Ghidra rebased the addresses but not the instruction bytes, so absolute addresses in
# instructions still hold the preferred-base values. Like the Windows loader, every value at a
# relocation site is shifted by (new base - preferred base): constants and direct memory
# operands of an instruction that covers a site, when they equal the dword stored there.
RELOC_SITES = {}      # new-base address of a relocation site -> original 32-bit value
RELOC_DELTA = 0

def load_relocs(path, newbase):
    import struct
    b = open(path, 'rb').read()
    pe = struct.unpack_from('<I', b, 0x3c)[0]
    nsec = struct.unpack_from('<H', b, pe + 6)[0]
    optsz = struct.unpack_from('<H', b, pe + 20)[0]
    opt = pe + 24
    base = struct.unpack_from('<I', b, opt + 28)[0]
    secs = []
    for i in range(nsec):
        o = opt + optsz + 40 * i
        vs, va, rs, ra = struct.unpack_from('<IIII', b, o + 8)
        secs.append((va, max(vs, rs), ra, rs))
    def off(rva):
        for va, sz, ra, rs in secs:
            if va <= rva < va + sz:
                return rva - va + ra if rva - va < rs else None
        return None
    rrva, rsz = struct.unpack_from('<II', b, opt + 96 + 8 * 5)
    sites = {}
    p, end = off(rrva), off(rrva) + rsz
    while p < end:
        page, size = struct.unpack_from('<II', b, p)
        if not size: break
        for k in range((size - 8) // 2):
            e = struct.unpack_from('<H', b, p + 8 + 2 * k)[0]
            if e >> 12 == 3:
                rva = page + (e & 0xfff)
                o = off(rva)
                if o is not None:
                    sites[newbase + rva] = struct.unpack_from('<I', b, o)[0]
        p += size
    return sites, newbase - base

def load_imports(path):
    """{address of an IAT slot (at the PE's own image base, as the p-code text has it): name}"""
    import struct
    b = open(path, 'rb').read()
    pe = struct.unpack_from('<I', b, 0x3c)[0]
    nsec = struct.unpack_from('<H', b, pe + 6)[0]
    optsz = struct.unpack_from('<H', b, pe + 20)[0]
    opt = pe + 24
    base = struct.unpack_from('<I', b, opt + 28)[0]
    secs = []
    for i in range(nsec):
        vs, va, rs, ra = struct.unpack_from('<IIII', b, opt + optsz + 40 * i + 8)
        secs.append((va, max(vs, rs), ra, rs))
    def off(rva):
        for va, sz, ra, rs in secs:
            if va <= rva < va + sz:
                return rva - va + ra if rva - va < rs else None
        return None
    def cstr(rva):
        o = off(rva)
        return b[o:b.index(b'\0', o)].decode('latin-1') if o is not None else '?'
    irva = struct.unpack_from('<I', b, opt + 96 + 8 * 1)[0]
    out = {}
    p = off(irva) if irva else None
    while p is not None:
        oft, _, _, name, ft = struct.unpack_from('<IIIII', b, p)
        if not ft: break
        t = off(oft or ft)
        k = 0
        while t is not None:
            v = struct.unpack_from('<I', b, t + 4 * k)[0]
            if not v: break
            out[base + ft + 4 * k] = ('#%d' % (v & 0xffff)) if v & 0x80000000 else cstr(v + 2)
            k += 1
        p += 20
    return out
IMPORTS = {}       # --reloc file's imports (load_imports), for --x87: which calls take x87 arguments
HOOKABLE = False   # --hookable: every function can be redirected at run time (hk_ADDR)
OVERRIDES = set()  # --overrides file: function entries the host can replace (one hex address per line, # comments)
BREAK = None     # --break sar: translate arithmetic right shift as logical (to prove the tests can fail)
FLAG_LO, FLAG_HI = 0x200, 0x20b          # CF..OF, one byte each
PROMOTE = True   # registers as C locals inside each function (Gen.promote); --nopromote for trace builds
CTRL = {'BRANCH', 'CBRANCH', 'BRANCHIND', 'CALL', 'CALLIND', 'RETURN', 'CALLOTHER'}
ITYPE = {1: 'uint8_t', 2: 'uint16_t', 4: 'uint32_t', 8: 'uint64_t'}
STYPE = {1: 'int8_t', 2: 'int16_t', 4: 'int32_t', 8: 'int64_t'}


def ctype(size):
    if size in ITYPE: return ITYPE[size]
    if size == 10: return 'double'
    if size == 16: return 'u128'
    return None


class V:
    __slots__ = ('sp', 'off', 'size')

    def __init__(self, s):
        sp, off, size = s.split(':')
        self.sp, self.off, self.size = sp, int(off, 16), int(size)

    def key(self): return (self.sp, self.off, self.size)


class Unsup(Exception):
    pass


class Fn:
    def __init__(self, entry, name):
        self.entry, self.name = entry, name
        self.ins = []            # [addr, length, text, [ops]]


RELOC_FIXED = [0]
PATCHED = {}           # --patched file: address of a run-time patched imm32 -> its original value
PATCHED_FIXED = [0]

def parse(path, only):
    cur = None
    rvals = ()
    pvals = {}
    def fix(v):
        # --patched: a dword constant of an instruction whose immediate the program rewrites at
        # run time is read from the code bytes instead (the guest image holds the live value)
        if pvals and v.sp == 'c' and v.size == 4 and v.off in pvals:
            v.sp, v.off = 'm', pvals[v.off]
            PATCHED_FIXED[0] += 1
            return v
        # a direct memory operand (space m) is an address whatever its access size (MOV AL,[g]
        # is a 1-byte access to a relocated address); a constant (space c) only when it is a dword
        if rvals and ((v.sp == 'm') or (v.sp == 'c' and v.size == 4)) and v.off in rvals:
            v.off = (v.off + RELOC_DELTA) & 0xffffffff
            RELOC_FIXED[0] += 1
        # a 16-byte operand is split into 8-byte parts: the upper part's address is the relocated
        # value + 8 (ucrtbase 0x2705261a ADDPD XMM5,[0x10007d60] read 0x10007d68 unrelocated)
        elif rvals and v.sp == 'm' and any((v.off - k) in rvals for k in range(1, 32)):
            v.off = (v.off + RELOC_DELTA) & 0xffffffff
            RELOC_FIXED[0] += 1
        return v
    with open(path, encoding='utf-8', errors='replace') as f:
        for line in f:
            t = line[0]
            if t == 'F' and line[1] == ' ':
                if cur: yield cur          # (False = a function --only leaves out)
                p = line.split()
                e = int(p[1], 16)
                cur = Fn(e, p[2]) if (only is None or e in only) else False
            elif cur is False:
                continue
            elif t == 'I' and line[1] == ' ':
                p = line.rstrip('\n').split(' ', 3)
                a, ln = int(p[1], 16), int(p[2])
                cur.ins.append([a, ln, p[3] if len(p) > 3 else '', []])
                rvals = {RELOC_SITES[s] for s in range(a, a + ln) if s in RELOC_SITES} if RELOC_SITES else ()
                pvals = {PATCHED[s]: s for s in range(a, a + ln) if s in PATCHED} if PATCHED else {}
            else:
                p = line.split()
                cur.ins[-1][3].append((p[0], None if p[1] == '_' else fix(V(p[1])), [fix(V(x)) for x in p[2:]]))
    if cur: yield cur


# ---- --lean -----------------------------------------------------------------
# Less work around every call, same results:
#  - arithmetic flags (CF PF AF ZF SF OF) cross a call, return or tail jump only where something
#    reads them on the other side (flag_summary / flag_solve below, over the whole module);
#  - LOCKed instructions become host atomics (AT_* ops) instead of a global spin lock. The host's
#    Interlocked* shims must then use the same atomics (cpu.h rt_at_*), not rt_lock;
#  - helpers that touch no guest register need no write-back/reload around them (PURE);
#  - the popped return address (EIP, 0x284) is only kept in FGM_RETCHK builds (RETADDR).
LEAN = False
SHIFT_IMM = re.compile(r'(SHL|SHR|SAR|SAL|SHLD|SHRD|ROL|ROR)\b.*,(0x[0-9a-f]+|1)$', re.I)
SHIFT_0 = re.compile(r',0x(0|[2468ace]0)$', re.I)     # count & 31 == 0
FALL = (1 << (FLAG_HI - FLAG_LO + 1)) - 1
FARITH = sum(1 << k for k in (0, 2, 4, 6, 7, 0xb))
FKEEP = FALL & ~FARITH                       # DF and friends: always kept
PURE = {'minps', 'maxps', 'fsin', 'fcos', 'rsqrtss', 'rsqrtps', 'rcpps', 'rcpss', 'fpatan', 'fscale', 'f2xm1', 'log2',
        'fptan', 'movmskps', 'movmskpd', 'pmaddwd', 'paddsw', 'paddusw', 'psubusw', 'packssdw', 'packsswb', 'pmulhw',
        'pshuflw', 'psraw', 'psllw', 'divps', 'divpd', 'sqrtps', 'pmulld', 'pmovzxbd', 'pmovzxwd', 'segment'}
ATOMIZED = collections.Counter()

# ---- --x87 MIN,MOUT ----------------------------------------------------------
# Ghidra models the x87 stack as ST0..ST7 that shift on every push and pop. With the slots in C
# locals, every x87-using function loaded all 8 at entry and wrote all 8 back (and reloaded them)
# around every call: ~17 memory operations per call site in 10-35% of the game's functions.
# Here each function gets a liveness pass over the slots (shift copies only carry liveness when
# their destination is live) and the rule between functions is two global masks:
#   MIN  = slots a callee may read at entry (args of _CIpow-style helpers, the values its pops
#          shift into MOUT), so callers write back MIN | (slots they read after the call);
#   MOUT = slots a caller may read after a call (the returned ST0, ...), so returns write back MOUT.
# The pass checks both against every function (entry liveness within MIN, liveness after each call
# within MOUT) and stops the translation if any function breaks them: run every module with the
# same masks. Host shims that touch the x87 stack (shims_crt.c CI1/CI2, x87_push/pop) read at most
# ST0..ST2 and write what MOUT asks. The x87 last-instruction pointer (0x10ac) is never read by any
# module (FSAVE/FNSTENV read 0x10a8), so its writes are left out too.
X87 = None
X87REPORT = False
XSTATS = collections.Counter()
XEX = {}


def xbits(v):
    """(bit of the slot this varnode is exactly, bits of the slots it overlaps)"""
    if v is None or v.sp != 'r': return 0, 0
    lo, hi = v.off, v.off + v.size
    if hi <= 0x1100 or lo >= 0x1180: return 0, 0
    ov = 0
    for k in range(8):
        s = 0x1100 + 16 * k
        if lo < s + 10 and s < hi: ov |= 1 << k
    # a whole slot, or an MMX register (its low 8 bytes: what is left above them means nothing)
    ex = (1 << ((lo - 0x1100) // 16)) if v.size in (10, 8) and (lo - 0x1100) % 16 == 0 else 0
    return ex, ov


def atomize(txt, ops):
    """p-code of one LOCKed instruction (LOCK ... UNLOCK) -> AT_* op + plain ops, no branches"""
    ops = ops[1:-1]
    mn = txt.split()[0].split('.')[0]
    def same(x, y): return x is not None and y is not None and x.key() == y.key()
    fi = next(i for i, (m, o, a) in enumerate(ops) if m == 'LOAD' or (o is not None and o.sp == 'm') or any(v.sp == 'm' for v in a))
    pre, rest = ops[:fi], ops[fi:]
    m0, o0, a0 = rest[0]
    if m0 == 'LOAD':
        size, A, mem = o0.size, a0[1], None
    else:
        mem = next(v for m, o, a in rest for v in ([o] if o is not None else []) + list(a) if v.sp == 'm')
        size, A = mem.size, V('c:%x:4' % mem.off)
    old, new = V('u:7f000000:%d' % size), V('u:7f000010:%d' % size)
    if mn == 'CMPXCHG8B':
        st = next(i for i, x in enumerate(rest) if x[0] == 'STORE')
        cb = next(i for i, x in enumerate(rest) if x[0] == 'CBRANCH')
        eq = next(i for i, x in enumerate(rest) if x[0] == 'INT_EQUAL')
        br = next(i for i, x in enumerate(rest) if x[0] == 'BRANCH')
        want, seen = rest[eq][2]
        des = list(rest[br + 1:st])
        if not same(des[-1][1], rest[st][2][2]): raise SystemExit('cmpxchg8b form: ' + txt)
        des[-1] = (des[-1][0], new, des[-1][2])
        out = pre + [x for x in rest[1:eq] if not same(x[1], seen)] + des
        out += [('AT_CAS', old, [A, want, new]), ('COPY', seen, [old]), rest[eq]] + [x for x in rest[cb + 1:br]]
        ATOMIZED[mn] += 1
        return out
    if mn == 'CMPXCHG':
        cb = next(i for i, x in enumerate(rest) if x[0] == 'CBRANCH')
        st = next(i for i, x in enumerate(rest) if x[0] == 'STORE')
        val = next(x[2][0] for x in rest[cb + 3:st] if x[0] == 'COPY' and same(x[1], rest[st][2][2]))
        acc = V('r:0:%d' % size)
        if not same(rest[cb + 1][1], acc): raise SystemExit('cmpxchg form: ' + txt)
        out = pre + [('AT_CAS', old, [A, acc, val]), ('COPY', o0, [old])] + rest[1:cb]
        # equal: EAX already holds the old value, so the copy needs no branch
        out.append(rest[cb + 1])
        ATOMIZED[mn] += 1
        return out
    if mn == 'XADD':
        at = ('AT_XADD', old, [A, next(x for x in rest if x[0] == 'INT_CARRY')[2][1]])
    elif mn in ('INC', 'DEC'):
        at = ('AT_XADD', old, [A, V('c:%x:%d' % (1 if mn == 'INC' else (1 << (8 * size)) - 1, size))])
    elif mn == 'XCHG':
        if mem is None:
            sv = next(x for x in rest if x[0] == 'STORE')[2][2]
            val = next(x[2][0] for x in rest if x[0] == 'COPY' and same(x[1], sv))
        else: val = next(x[2][0] for x in rest if x[1] is not None and x[1].sp == 'm')
        at = ('AT_XCHG', old, [A, val])
    elif mn in ('AND', 'OR', 'XOR'):
        # the first op that reads the old value must be the logic op itself; its other input is the operand
        m, o, a = rest[1] if mem is None else rest[0]
        got = o0 if mem is None else mem
        if m != 'INT_' + mn or not any(same(v, got) for v in a): raise SystemExit('LOCK %s form: %s' % (mn, txt))
        at = ('AT_' + mn, old, [A, next(v for v in a if not same(v, got))])
    else: raise SystemExit('LOCK form not handled: ' + txt)
    out, cur = pre + [at], old
    for m, o, a in rest:
        if m == 'LOAD': out.append(('COPY', o, [cur])); continue
        if m == 'STORE': out.append(('COPY', new, [a[2]])); cur = new; continue
        a = [cur if v.sp == 'm' else v for v in a]
        if o is not None and o.sp == 'm': out.append((m, new, a)); cur = new
        else: out.append((m, o, a))
    ATOMIZED[mn] += 1
    return out


class Gen:
    def __init__(self, entries, switches, userops, flagdce):
        self.entries, self.switches, self.userops, self.flagdce = entries, switches, userops, flagdce
        self.unsup = collections.Counter()
        self.pmap, self.slots, self.sbit, self.top, self.cur_d = {}, [], {}, 'c->top', 0
        self.elive, self.retflags, self.rf = {}, set(), False      # --lean: flag_solve's results
        self.xentry, self.xafter, self.cur_ii = 0xff, {}, 0        # --x87: x87_live's results
        self.xret, self.xE, self.xEE = 0xff, {}, {}

    # flags that matter across a boundary (--lean)
    def f_ret(self): return FALL if not LEAN or self.rf else FKEEP
    def f_tail(self, t): return FALL if not LEAN or self.rf else (self.elive.get(t, FKEEP) | FKEEP)   # not a function: never reached
    def f_call(self, t): return FALL if not LEAN else (self.elive.get(t, 0) | FKEEP)

    def is_pure(self, m, a):
        return LEAN and m == 'CALLOTHER' and self.userops.get(a[0].off) in PURE

    # ---- --x87: which x87 slots each point needs ---------------------------
    def x87_live(self, f, normal, stats=False, emit=True):
        """Slot liveness (bit k = ST k). normal: this function reads no x87 argument (self.xE == 0),
        so its callers only read ST0 after it returns. Returns (slots live at entry,
        {(ins index, op index) of each call: (store mask, reload mask)}); 0xff/0xff = full.
        Calls and jumps to unknown code write back every changed slot anyway (full), so what those
        read only matters for the entry loads of the code emitted (emit), not for xE (emit=False):
        a slot never loaded or written still holds its true value in c->r."""
        ALL8, IND = 0xff, X87[0]
        # at a return callers read only ST0 (the MSVC rule: the x87 stack is empty at calls but for
        # arguments, and holds at most the float result after), and ST0 is written back there when
        # it changed (xret), so nothing has to be live for it. Exception, in the emitted code: a
        # function taking x87 arguments (the CRT's _CIfmod & co) may be called with more values
        # held below them, so it keeps the whole Ghidra stack shift (RET = all, full write-back).
        # In the emitted code ST0 stays live at a return all the same: Ghidra's pop copies ST1 into
        # ST0, so a balanced push/pop "changes" ST0 and the write-back must carry its true value.
        RET = (ALL8 if not normal else 1) if emit else 0
        # unknown code (an import, a jump out) reads at most its arguments, ST0..ST2 (the host's
        # _CI* shims); the call writes back every changed slot and reloads all 8 there
        UNK = IND if emit else 0
        idx = {ins[0]: i for i, ins in enumerate(f.ins)}
        n = len(f.ins)
        inner = [any(m in ('BRANCH', 'CBRANCH') and a[0].sp == 'c' for m, out, a in ops) for addr, ln, txt, ops in f.ins]
        live_in = [0] * n
        site = {}
        # outside this function: a tail jump to a function hands it our return (it reads its own
        # arguments; its callers, ours, read RET); anything else is unknown
        # a jump to another function's entry (a tail call, or code shared between functions that
        # may still hold values: shaderapidx9 0x22a45950 falls into the next function with its
        # caller's ST0 pushed down): in the emitted code, what that function loads at its entry
        # (xEE, the same fixpoint under the emitted code's rules)
        def tgt(t):
            if t in idx: return live_in[idx[t]]
            e = (self.xEE if emit else self.xE).get(t)
            if e is not None: return e | RET
            return UNK | RET
        def callee(m, a, txt):
            """slots the callee reads, and whether the call may be lean"""
            if txt.startswith('INT'): return 0, False
            if m == 'CALL':
                e = self.xE.get(a[0].off)
                if e is not None: return e, True
                return (IND if emit else 0), False
            # CALL dword ptr [abs]: an import. The CRT's x87 helpers (_CIpow & co, _ftol*: the host's
            # shims read ST0..ST2) are full; any other import is a normal function. An unknown slot: full
            if '[0x' in txt and not any(r in txt.split('[', 1)[1] for r in ('E', '+')):
                nm = IMPORTS.get(int(txt.split('[0x', 1)[1].split(']', 1)[0], 16))
                if nm is not None and not nm.startswith(('_CI', '_ftol', '#')): return 0, True
                if nm in ('_CIpow', '_CIfmod', '_CIatan2'): return 3, True
                if nm in ('_CIsin', '_CIcos', '_CItan', '_CIasin', '_CIacos', '_CIatan', '_CIexp', '_CIlog',
                          '_CIlog10', '_CIsqrt', '_CIsinh', '_CIcosh', '_CItanh') or (nm or '').startswith('_ftol'):
                    return 1, True
                return (IND if emit else 0), False
            return 0, True                      # vtable / function pointer: a normal function
        def scan(ii, rec):
            addr, ln, txt, ops = f.ins[ii]
            if inner[ii]:
                L = tgt(addr + ln)
                for oi, (m, out, a) in enumerate(ops):
                    if m in ('CALL', 'CALLIND', 'BRANCHIND') or (m == 'CALLOTHER' and not (self.is_pure(m, a) and out is not None)):
                        if rec:
                            for oj, (m2, o2, a2) in enumerate(ops):
                                if m2 in ('CALL', 'CALLIND', 'CALLOTHER'): site[(ii, oj)] = (ALL8, ALL8, False)
                        return ALL8
                    if m == 'RETURN': L |= RET
                    elif m in ('BRANCH', 'CBRANCH') and a[0].sp != 'c': L |= tgt(a[0].off)
                    for v in a: L |= xbits(v)[1]
                    L |= xbits(out)[1]
                return L
            L = tgt(addr + ln)
            U = set()       # temporaries (unique space) still to be read later in this instruction
            # FSAVE stores all 8 slots, also the empty ones, for its FRSTOR: not an x87 argument
            nox = not emit and txt.split(' ', 1)[0] in ('FSAVE', 'FNSAVE')
            for oi in range(len(ops) - 1, -1, -1):
                m, out, a = ops[oi]
                if out is not None and out.sp == 'u':
                    # an op whose temporary result is never read reads nothing either (for this
                    # analysis: Ghidra's push copies ST7 to a temporary that it then overwrites)
                    if out.off not in U and m not in ('CALL', 'CALLIND', 'CALLOTHER'): continue
                    U.discard(out.off)
                if m == 'RETURN': L = RET
                elif m == 'BRANCHIND':
                    sw = self.switches.get(addr, ())
                    # no switch table: a tail call through a pointer, to a normal function
                    L = ((IND if emit else 0) if sw else 0) | RET
                    for t in sw: L |= tgt(t)
                elif m == 'BRANCH': L = tgt(a[0].off)
                elif m == 'CBRANCH': L |= tgt(a[0].off)
                elif m in ('CALL', 'CALLIND'):
                    e, lean = callee(m, a, txt)
                    if lean and not (L & ~1):
                        # only ST0 read after it: write back its arguments and ST0, reload ST0
                        # (through a pointer also the slots an odd callee might take)
                        # ST0 read after a call that started with an empty stack is its float result
                        # X87BREAK=1 (to prove the tests can fail): ST0 not written back before the call
                        # ST0 can also be a value held across a void call: MSVC keeps a function's
                        # float result in ST0 across its __security_check_cookie call. So the
                        # emitted code writes ST0 back and reloads it; only the classification
                        # (xE) takes it as the callee's result.
                        if e:
                            # a callee that takes x87 arguments pops them (_ftol, _CIpow: 1): what is
                            # read after it was one or two slots deeper before (engine 0x21a21c30)
                            if rec: site[(ii, oi)] = (ALL8, L, False)
                            L = ((L | (L << 1) | (L << 2)) & ALL8 | e) if emit else e
                        else:
                            if rec: site[(ii, oi)] = ((0 if os.environ.get('X87BREAK') == '1' else L) | (IND if m == 'CALLIND' else 0), L, False)
                            L = L if emit else 0
                    elif lean and e == 0:
                        # values held across a call to a normal function (MSVC's whole-program
                        # optimisation does this, shaderapidx9 0x22a138f0): the callee writes back
                        # only ST0, so the caller moves its held values itself, by the callee's net
                        # push (0 or 1: c->top before and after; "shift" site, see call emission)
                        if rec:
                            site[(ii, oi)] = (1 | (IND if m == 'CALLIND' else 0), 0, True); XSTATS['shift call sites'] += stats
                        L = L | ((L >> 1) & 0x7f) | e
                    else:
                        # values held across the call: full write-back and reload
                        if rec:
                            site[(ii, oi)] = (ALL8, ALL8, False); XSTATS['held across call' if lean else 'unknown callee'] += stats
                            if stats and lean: XEX.setdefault('held', []).append('%x@%x:%x' % (f.entry, addr, L))
                        # a slot read after it was not changed by it: the stored value comes back
                        # (a callee with x87 arguments pops them: as above, so the rule stays monotone)
                        L = ((L | (L << 1) | (L << 2)) & ALL8 | e) if (emit and e) else (L | e)
                elif m == 'CALLOTHER' and not (self.is_pure(m, a) and out is not None):
                    if rec: site[(ii, oi)] = (ALL8, ALL8, False)       # helpers read no x87 slot; full write-back anyway
                else:
                    ex, ov = xbits(out)
                    if ex and m == 'COPY':
                        if not (L & ex): continue          # dead copy: reads nothing
                        L = (L & ~ex) | xbits(a[0])[1]
                    else:
                        if ex: L &= ~ex
                        elif ov: L |= ov
                        if not nox:
                            for v in a: L |= xbits(v)[1]
                for v in a:
                    if v.sp == 'u': U.add(v.off)
            return L
        changed = True
        while changed:
            changed = False
            for ii in range(n - 1, -1, -1):
                # only grows (a rule that is not monotone once made this loop run for ever)
                v = scan(ii, False) | live_in[ii]
                if v != live_in[ii]: live_in[ii] = v; changed = True
        for ii in range(n): scan(ii, True)
        entry = live_in[idx[f.entry]] if f.entry in idx else ALL8
        if (emit == (os.environ.get('X87DBGE') == '1')) and os.environ.get('X87DBG', '').split(',').count('%x' % f.entry):
            for ii, ins in enumerate(f.ins): print('  %x %02x %s' % (ins[0], live_in[ii], ins[2]))
        if stats:
            XSTATS['functions'] += 1
            if not normal:
                XSTATS['x87-argument functions'] += 1; XEX.setdefault('xarg', []).append('%x:%x' % (f.entry, self.xE.get(f.entry, ALL8)))
            for k, (s, r, sh) in site.items():
                XSTATS['full call sites' if r == ALL8 else 'lean call sites'] += 1
        return entry, site

    def x87_solve(self, fns_iter):
        """self.xE[entry] = x87 slots each function reads at entry when its callers read only ST0
        after it (the least fixpoint over the module: start from 0, then run again only the callers
        of functions whose value grew). Entries with no code stay out of xE (unknown)."""
        self.xE, callers = {}, collections.defaultdict(set)
        for f in fns_iter(None):
            self.xE[f.entry] = 0
        changed = set()
        for f in fns_iter(None):
            e, _ = self.x87_live(f, True, emit=False)
            if e: self.xE[f.entry] = e; changed.add(f.entry)
            for addr, ln, txt, ops in f.ins:
                for m, out, a in ops:
                    if m in ('CALL', 'BRANCH', 'CBRANCH') and a and a[0].sp == 'm' and a[0].off in self.xE and a[0].off != f.entry:
                        callers[a[0].off].add(f.entry)
        rounds = 0
        while changed:
            rounds += 1
            if rounds > 40: raise SystemExit('x87_solve: no fixpoint')
            todo = set()
            for c in changed: todo |= callers[c]
            changed = set()
            for f in fns_iter(todo):
                e, _ = self.x87_live(f, True, emit=False)
                if e | self.xE[f.entry] != self.xE[f.entry]:
                    self.xE[f.entry] |= e; changed.add(f.entry)
        print('x87: %d functions, %d read x87 slots at entry (%d rounds)' % (len(self.xE), sum(1 for v in self.xE.values() if v), rounds))
        # the same under the emitted code's rules: the slots each function loads at entry
        self.xEE = {e: 0 for e in self.xE}
        changed = set(self.xE)
        rounds = 0
        while changed:
            rounds += 1
            if rounds > 60: raise SystemExit('x87_solve: no fixpoint (xEE)')
            todo = set()
            if rounds == 1: todo = changed
            else:
                for c in changed: todo |= callers[c]
            changed = set()
            for f in fns_iter(todo):
                e, _ = self.x87_live(f, self.xE.get(f.entry, 0xff) == 0, emit=True)
                if e | self.xEE[f.entry] != self.xEE[f.entry]:
                    self.xEE[f.entry] |= e; changed.add(f.entry)
        print('x87: %d functions load x87 slots at entry (%d rounds)' % (sum(1 for v in self.xEE.values() if v), rounds))

    # ---- varnode access -------------------------------------------------
    def rd(self, v):
        t = ctype(v.size)
        if t is None: raise Unsup('size%d' % v.size)
        if v.sp == 'c':
            if v.size == 8: return '0x%xULL' % v.off
            if v.size in (1, 2, 4): return '((%s)0x%xu)' % (t, v.off & ((1 << (8 * v.size)) - 1))
            if v.size == 16: return 'u128_lo(0x%xULL)' % v.off
            raise Unsup('const%d' % v.size)
        if v.sp == 'r':
            p = self.pmap.get((v.off, v.size))
            if p: return p
            return 'R%d(0x%x)' % (v.size, v.off)
        if v.sp == 'm':
            return 'M%d(0x%xu)' % (v.size, v.off)
        if v.sp == 'u':
            return self.uname(v)
        raise Unsup('space_' + v.sp)

    def uname(self, v):
        k = (v.off, v.size)
        if k in self.uscalar: return 'u%x_%d' % k
        base = self.ucluster[k]
        return '(*(%s*)(ub%x+%d))' % (ctype(v.size), base, v.off - base)

    def fl(self, v):      # value as a C floating expression
        if v.size == 4: return 'F4(%s)' % self.rd(v)
        if v.size == 8: return 'F8(%s)' % self.rd(v)
        if v.size == 10: return self.rd(v)
        raise Unsup('float%d' % v.size)

    def wfl(self, out, expr):
        if out.size == 4: return '%s = B4((float)(%s));' % (self.rd(out), expr)
        if out.size == 8: return '%s = B8((double)(%s));' % (self.rd(out), expr)
        if out.size == 10: return '%s = (double)(%s);' % (self.rd(out), expr)
        raise Unsup('float%d' % out.size)

    # ---- one op ----------------------------------------------------------
    def op(self, f, addr, idx, o, nxt):
        m, out, a = o
        rd, T = self.rd, ITYPE
        if m == 'COPY':
            if out.size != a[0].size: raise Unsup('copysize')
            if X87 and out.sp == 'r' and out.off == 0x10ac and out.size == 4: return ''   # x87 last-instruction pointer: never read
            # Ghidra's x87 model moves values between ST0..ST7 and has no stack-top field.
            # Count pushes (ST7 <- ST6) and pops (ST6 <- ST7) so FNSTSW returns the real TOP bits.
            if out.sp == 'r' and a[0].sp == 'r' and out.size == 10:
                if (out.off, a[0].off) == (0x1170, 0x1160):
                    return '%s = %s; %s = (%s - 1) & 7;' % (rd(out), rd(a[0]), self.top, self.top)
                if (out.off, a[0].off) == (0x1160, 0x1170):
                    return '%s = %s; %s = (%s + 1) & 7;' % (rd(out), rd(a[0]), self.top, self.top)
            if a[0].sp == 'r' and a[0].off == 0x10a2 and a[0].size == 2:
                # low 6 bits: the sticky x87 exception flags. Ghidra does not model them; in a
                # running game they are all long since set (they are never cleared), so report that.
                return '%s = (uint16_t)(R2(0x10a2) | (%s << 11) | 0x3f);' % (rd(out), self.top)
            if out.sp == 'r' and out.off == 0x10a0 and out.size == 2:
                # FLDCW: bit 6 of the x87 control word is reserved and reads back as 1 on real
                # hardware (L4D2 tier0 __control87: FSTCW after FLDCW gave 0x7f natively, 0x3f here)
                return '%s = (uint16_t)(%s | 0x40);' % (rd(out), rd(a[0]))
            return '%s = %s;' % (rd(out), rd(a[0]))
        if m == 'LOAD':
            if out.size == 10: return '%s = ld80(MEM(%s));' % (rd(out), rd(a[1]))
            if LEAN and out.sp == 'r' and out.off == 0x284 and self.cur_txt.startswith('RET'): return 'RETADDR(M4(%s));' % rd(a[1])
            return '%s = M%d(%s);' % (rd(out), out.size, rd(a[1]))
        if m.startswith('AT_'):
            return '%s = rt_at_%s%d(MEM(%s), %s);' % (rd(out), m[3:].lower(), out.size, rd(a[0]), ', '.join(rd(x) for x in a[1:]))
        if m == 'STORE':
            if a[2].size == 10: return 'st80(MEM(%s), %s);' % (rd(a[1]), rd(a[2]))
            if ctype(a[2].size) is None: raise Unsup('size%d' % a[2].size)
            return 'M%d(%s) = %s;' % (a[2].size, rd(a[1]), rd(a[2]))
        if m in ('INT_AND', 'INT_OR', 'INT_XOR') and out.size == 16:
            return '%s = u128_%s(%s, %s);' % (rd(out), m[4:].lower(), rd(a[0]), rd(a[1]))
        if out is not None and out.size == 16 and m != 'CALLOTHER':
            if m == 'INT_ZEXT' and a[0].size in T: return '%s = u128_lo(%s);' % (rd(out), rd(a[0]))
            if m == 'INT_NEGATE' and a[0].size == 16:   # PANDN etc.
                return '%s = u128_xor(%s, u128_ones());' % (rd(out), rd(a[0]))
            # PMOVMSKB: Ghidra spells it as 16 shifts of the whole register (bit k*8+7 of each byte)
            if m in ('INT_RIGHT', 'INT_LEFT') and a[0].size == 16:
                return '%s = u128_%s(%s, (unsigned)(%s));' % (rd(out), 'shr128' if m == 'INT_RIGHT' else 'shl128', rd(a[0]), rd(a[1]))
            raise Unsup(m + '16')
        if m in ('INT_ADD', 'INT_SUB', 'INT_MULT', 'INT_AND', 'INT_OR', 'INT_XOR'):
            c = {'INT_ADD': '+', 'INT_SUB': '-', 'INT_MULT': '*', 'INT_AND': '&', 'INT_OR': '|', 'INT_XOR': '^'}[m]
            return '%s = (%s)(%s %s %s);' % (rd(out), T[out.size], rd(a[0]), c, rd(a[1]))
        if m in ('INT_EQUAL', 'INT_NOTEQUAL', 'INT_LESS', 'INT_LESSEQUAL'):
            if a[0].size not in T: raise Unsup(m + str(a[0].size))
            c = {'INT_EQUAL': '==', 'INT_NOTEQUAL': '!=', 'INT_LESS': '<', 'INT_LESSEQUAL': '<='}[m]
            return '%s = %s %s %s;' % (rd(out), rd(a[0]), c, rd(a[1]))
        if m in ('INT_SLESS', 'INT_SLESSEQUAL'):
            s = STYPE[a[0].size]
            return '%s = (%s)%s %s (%s)%s;' % (rd(out), s, rd(a[0]), '<' if m == 'INT_SLESS' else '<=', s, rd(a[1]))
        if m == 'INT_ZEXT':
            if a[0].size not in T: raise Unsup('zext%d' % a[0].size)
            return '%s = (%s)%s;' % (rd(out), T[out.size], rd(a[0]))
        if m == 'INT_SEXT':
            return '%s = (%s)(%s)%s;' % (rd(out), T[out.size], STYPE[a[0].size], rd(a[0]))
        if m == 'INT_CARRY':
            return '%s = (%s)(%s + %s) < %s;' % (rd(out), T[a[0].size], rd(a[0]), rd(a[1]), rd(a[0]))
        if m in ('INT_SCARRY', 'INT_SBORROW'):
            return '%s = %s%d(%s, %s);' % (rd(out), m[4:], a[0].size, rd(a[0]), rd(a[1]))
        if m == 'INT_SRIGHT' and BREAK == 'sar': m = 'INT_RIGHT'      # deliberate bug, see --break
        if m in ('INT_LEFT', 'INT_RIGHT', 'INT_SRIGHT'):
            return '%s = %s%d(%s, %s);' % (rd(out), {'INT_LEFT': 'SHL', 'INT_RIGHT': 'SHR', 'INT_SRIGHT': 'SAR'}[m],
                                           out.size, rd(a[0]), rd(a[1]))
        if m == 'INT_NEGATE': return '%s = (%s)~%s;' % (rd(out), T[out.size], rd(a[0]))
        if m == 'INT_2COMP': return '%s = (%s)(0 - %s);' % (rd(out), T[out.size], rd(a[0]))
        if m in ('INT_DIV', 'INT_REM', 'INT_SDIV', 'INT_SREM'):
            return '%s = %s%d(c, %s, %s);' % (rd(out), m[4:], out.size, rd(a[0]), rd(a[1]))
        if m == 'SUBPIECE':
            sh = a[1].off * 8
            if a[0].size == 16: return '%s = (%s)u128_shr(%s, %d);' % (rd(out), T[out.size], rd(a[0]), sh)
            if a[0].size not in T: raise Unsup('subpiece%d' % a[0].size)
            return '%s = (%s)(%s >> %d);' % (rd(out), T[out.size], rd(a[0]), sh)
        if m == 'POPCOUNT':
            return '%s = (%s)__builtin_popcountll(%s);' % (rd(out), T[out.size], rd(a[0]))
        if m == 'LZCOUNT':   # leading zeros in a[0]'s own width (all bits when 0)
            bits = 8 * a[0].size
            return '%s = (%s)(%s ? __builtin_clzll((uint64_t)%s) - %d : %d);' % (rd(out), T[out.size], rd(a[0]), rd(a[0]), 64 - bits, bits)
        if m == 'BOOL_NEGATE': return '%s = !%s;' % (rd(out), rd(a[0]))
        if m in ('BOOL_OR', 'BOOL_AND', 'BOOL_XOR'):
            c = {'BOOL_OR': '|', 'BOOL_AND': '&', 'BOOL_XOR': '^'}[m]
            return '%s = (%s %s %s) & 1;' % (rd(out), rd(a[0]), c, rd(a[1]))
        # ---- floating point
        if m in ('FLOAT_ADD', 'FLOAT_SUB', 'FLOAT_MULT', 'FLOAT_DIV'):
            c = {'FLOAT_ADD': '+', 'FLOAT_SUB': '-', 'FLOAT_MULT': '*', 'FLOAT_DIV': '/'}[m]
            return self.wfl(out, '%s %s %s' % (self.fl(a[0]), c, self.fl(a[1])))
        if m == 'FLOAT_NEG': return self.wfl(out, '-%s' % self.fl(a[0]))
        if m == 'FLOAT_ABS': return self.wfl(out, 'fabs(%s)' % self.fl(a[0]))
        if m == 'FLOAT_SQRT': return self.wfl(out, 'sqrt(%s)' % self.fl(a[0]))
        if m == 'ROUND':
            # rounding mode: x87 control word for x87 instructions (the classic
            # "fldcw truncate; fistp" float-to-int), MXCSR for SSE ones
            rc = 'R2(0x10a0) >> 10' if self.cur_txt.startswith('F') else 'R4(0x1094) >> 13'
            # Ghidra's CVTPS2PI / CVTPD2PI are only ROUND (float to float): the MMX register must
            # get the rounded int32 (L4D2's Miles MP3 decoder packed float bits with PACKSSDW: every
            # sample saturated, the game's music was a loud square wave)
            if self.cur_txt.startswith(('CVTPS2PI', 'CVTPD2PI')) and out.size == 4:
                return '%s = (uint32_t)TRUNC4(rt_round(%s, %s));' % (rd(out), rc, self.fl(a[0]))
            return self.wfl(out, 'rt_round(%s, %s)' % (rc, self.fl(a[0])))
        if m == 'FLOAT2FLOAT': return self.wfl(out, self.fl(a[0]))
        if m == 'INT2FLOAT': return self.wfl(out, '(%s)%s' % (STYPE[a[0].size], rd(a[0])))
        # x87 FPREM (fmod): Ghidra writes trunc(a/b) as a float-to-float TRUNC into a 10-byte value
        # The whole remainder is computed at once, so C2 (bit 10, "reduction incomplete") must
        # read 0 afterwards; Ghidra leaves the status word alone, and a C2 left set by an earlier
        # compare made fmod's "FPREM; FSTSW AX; SAHF; JP again" spin forever (L4D2 server 2685feb6).
        if m == 'TRUNC' and out.size == 10:
            return self.wfl(out, '__builtin_trunc(%s)' % self.fl(a[0])) + ' R2(0x10a2) = (uint16_t)(R2(0x10a2) & 0xfbffu);'
        # CVTPS2DQ / CVTPD2DQ round by MXCSR (Ghidra writes trunc, which is CVTT*'s behaviour)
        if m == 'TRUNC' and self.cur_txt.startswith(('CVTPS2DQ', 'CVTPD2DQ')):
            return '%s = (%s)TRUNC%d(rt_round(R4(0x1094) >> 13, %s));' % (rd(out), T[out.size], out.size, self.fl(a[0]))
        if m == 'TRUNC': return '%s = (%s)TRUNC%d(%s);' % (rd(out), T[out.size], out.size, self.fl(a[0]))
        if m == 'FLOAT_NAN': return '%s = isnan(%s);' % (rd(out), self.fl(a[0]))
        if m in ('FLOAT_EQUAL', 'FLOAT_NOTEQUAL', 'FLOAT_LESS', 'FLOAT_LESSEQUAL'):
            c = {'FLOAT_EQUAL': '==', 'FLOAT_NOTEQUAL': '!=', 'FLOAT_LESS': '<', 'FLOAT_LESSEQUAL': '<='}[m]
            return '%s = %s %s %s;' % (rd(out), self.fl(a[0]), c, self.fl(a[1]))
        # ---- control flow
        if m in ('BRANCH', 'CBRANCH'):
            t = a[0]
            if t.sp == 'c':
                rel = t.off - (1 << (8 * t.size)) if t.off >> (8 * t.size - 1) else t.off
                j = idx + rel
                self.plabels.add((addr, j))
                go = 'goto P_%x_%d;' % (addr, j)
            else:
                go = self.jump(t.off)
            return go if m == 'BRANCH' else 'if (%s) { %s }' % (rd(a[1]), go)
        # promoted registers (see promote): written back to c->r before anything that may read
        # them there (calls, returns, jumps out), read again after anything that may change them
        S, R = self.store(self.cur_d), self.reload()
        # --x87: slots written back before a call = what the callee may read (MIN) + what this
        # function reads after it; reloaded = what it reads after it
        xs, xa, xsh = self.xafter.get((self.cur_ii, idx), (0xff, 0xff, False)) if X87 else (0xff, 0xff, False)
        if m == 'CALL':
            t = a[0].off
            S, R = self.store(self.cur_d, self.f_call(t), xs), self.reload(xa)
            cl = ('f_%08x(c);' % t) if t in self.entries else 'call_ind(c, 0x%xu);' % t
            if xsh: return self.shift_call(S, cl, R) + ' RETCHK(0x%xu);' % nxt
            return S + cl + R + ' RETCHK(0x%xu);' % nxt
        if m == 'CALLIND':
            # INT n: Ghidra models it as "call the interrupt vector, then return"; the resumed
            # code finishes this function itself, so there is no return address to check
            if self.cur_txt.startswith('INT'): return S + 'call_ind(c, %s);' % rd(a[0]) + R
            S, R = self.store(self.cur_d, FKEEP if LEAN else FALL, xs), self.reload(xa)
            if xsh: return self.shift_call(S, 'call_ind(c, %s);' % rd(a[0]), R) + ' RETCHK(0x%xu);' % nxt
            return S + 'call_ind(c, %s);' % rd(a[0]) + R + ' RETCHK(0x%xu);' % nxt
        if m == 'BRANCHIND':
            S = self.store(self.cur_d, self.f_ret())
            tg = self.switches.get(addr)
            if not tg: return '{ %sjmp_ind(c, %s); return; }' % (S, rd(a[0]))
            s = 'switch (%s) {' % rd(a[0])
            for t in sorted(set(tg)):
                s += ' case 0x%xu: %s' % (t, self.jump(t))
            return s + ' default: %sjmp_ind(c, %s); return; }' % (S, rd(a[0]))
        if m == 'RETURN': return self.store(self.cur_d, self.f_ret(), self.xret) + 'return;'
        if m == 'CALLOTHER':
            n = self.userops.get(a[0].off, 'op%d' % a[0].off)
            if out is not None and out.size == 8 and n in ('packssdw', 'paddusw', 'paddsw', 'psubusw', 'pmulhw', 'psllw'): n += '_64'   # MMX register form
            args = ''.join(', ' + rd(x) for x in a[1:])
            if n == 'swi': call = 'co_swi(c, 0x%xu%s)' % (addr, args)
            else: call = 'co_%s(c%s)' % (n, args)
            if self.is_pure(m, a) and out is not None: return '%s = %s;' % (rd(out), call)
            if out is None: return S + call + ';' + R
            if not R: return S + '%s = %s;' % (rd(out), call)
            return S + '{ %s t_ = %s;%s %s = t_; }' % (ctype(out.size), call, R, rd(out))
        raise Unsup(m)

    def jump(self, t):
        if t in self.addrs:
            self.labels.add(t)
            # A backward jump (a loop) gets a compiler barrier: with the registers in C locals a
            # spin loop like "wait until another thread sets this byte" (0x7ed930, a job wait in
            # level 1) had no memory access but that load, the compiler read it once and the game
            # hung (2026-12-05). The barrier makes every pass read guest memory again.
            if PROMOTE and t <= self.cur_addr: return '{ FGM_LOOP_BARRIER goto L_%x; }' % t
            return 'goto L_%x;' % t
        S = self.store(self.cur_d, self.f_tail(t))
        if t in self.entries: return '{ %sf_%08x(c); return; }' % (S, t)
        return '{ %sjmp_ind(c, 0x%xu); return; }' % (S, t)

    # ---- registers held in C locals ---------------------------------------
    # Every register access used to go to c->r (memory). The compiler cannot keep those in host
    # registers: c is handed to every callee, so any guest store might change it as far as it
    # knows. Here the general registers, the flag bytes, the x87 slots and the x87 TOP field are
    # C locals inside each function: read from c->r at entry and after every call, written back
    # (only those that may have changed since) before calls, returns and jumps out.
    # A register accessed in a way a local cannot express (a 16-bit access to bytes 2-3, an
    # access spanning two registers) stays in c->r for that whole function.
    # Trace builds (FGM_TRACE: rt_trace reads c->r before every instruction) need --nopromote.
    def promote(self, f):
        self.pmap, self.slots, self.top = {}, [], 'c->top'
        if not PROMOTE: return
        # 0x10ac: the x87 last-instruction pointer Ghidra writes at every x87 instruction
        regions = [(o, 4, 'g') for o in list(range(0, 0x20, 4)) + ([] if X87 else [0x10ac])] + [(o, 1, 'f') for o in range(FLAG_LO, FLAG_HI + 1)] + \
                  [(0x1100 + 16 * k, 10, 'x') for k in range(8)]
        acc, bad, used_top = {}, set(), False
        for addr, ln, txt, ops in f.ins:
            for m, out, a in ops:
                if m == 'COPY' and out is not None and out.sp == 'r' and out.size == 10 and a[0].sp == 'r' and \
                        (out.off, a[0].off) in ((0x1170, 0x1160), (0x1160, 0x1170)): used_top = True
                if m == 'COPY' and a and a[0].sp == 'r' and a[0].off == 0x10a2 and a[0].size == 2: used_top = True
                for v in ([out] if out is not None else []) + list(a):
                    if v.sp != 'r': continue
                    for ro, rs, kind in regions:
                        if v.off >= ro + rs or v.off + v.size <= ro: continue
                        k, ok = v.off - ro, v.off + v.size <= ro + rs and v.off >= ro
                        if ok and kind == 'g': ok = (k, v.size) in ((0, 4), (0, 2), (0, 1), (1, 1), (2, 1), (3, 1))
                        if ok and kind == 'x': ok = k == 0 and v.size == 10
                        if ok: acc.setdefault(ro, set()).add((v.off, v.size))
                        else: bad.add(ro)
        kinds = {ro: kind for ro, rs, kind in regions}
        for ro in sorted(acc):
            if ro in bad: continue
            kind = kinds[ro]
            self.slots.append((ro, kind))
            for off, size in acc[ro]:
                if kind == 'g':
                    self.pmap[(off, size)] = 'r_%x.%s' % (ro, {4: 'd', 2: 'w', 1: 'b[%d]' % (off - ro)}[size])
                else:
                    self.pmap[(off, size)] = ('fl_%x' if kind == 'f' else 's_%x') % ro
        if used_top: self.slots.append(('top', 't')); self.top = 'top_'
        self.sbit = {s[0]: 1 << i for i, s in enumerate(self.slots)}

    def wbits(self, m, out, a):
        """slots an op writes"""
        b = 0
        if out is not None and out.sp == 'r':
            for (ro, kind) in self.slots:
                if kind == 't': continue
                rs = {'g': 4, 'f': 1, 'x': 10}[kind]
                if out.off < ro + rs and ro < out.off + out.size: b |= self.sbit[ro]
            if self.top == 'top_' and m == 'COPY' and out.size == 10 and a[0].sp == 'r' and \
                    (out.off, a[0].off) in ((0x1170, 0x1160), (0x1160, 0x1170)): b |= self.sbit['top']
        return b

    def slot_decl(self):
        d = []
        for ro, kind in self.slots:
            if kind == 'g': d.append('GReg r_%x = { .d = R4(0x%x) };' % (ro, ro))
            elif kind == 'f': d.append('uint8_t fl_%x = R1(0x%x);' % (ro, ro))
            elif kind == 'x':
                # --x87: a slot nothing reads before writing it starts as 0 (no load)
                if self.xentry >> ((ro - 0x1100) // 16) & 1: d.append('double s_%x = R10(0x%x);' % (ro, ro))
                else: d.append('double s_%x = 0.0;' % ro)
            else: d.append('uint32_t top_ = c->top;')
        return d

    def store(self, dirty, fmask=FALL, xmask=0xff):
        s = ''
        for ro, kind in self.slots:
            if not dirty & self.sbit[ro]: continue
            if kind == 'f' and not fmask >> (ro - FLAG_LO) & 1: continue
            if kind == 'x' and not xmask >> ((ro - 0x1100) // 16) & 1: continue
            if kind == 'g': s += 'R4(0x%x) = r_%x.d; ' % (ro, ro)
            elif kind == 'f': s += 'R1(0x%x) = fl_%x; ' % (ro, ro)
            elif kind == 'x': s += 'R10(0x%x) = s_%x; ' % (ro, ro)
            else: s += 'c->top = top_; '
        return s

    def shift_call(self, S, cl, R):
        """--x87 "shift" call site: x87 values held across a call to a normal function. The callee
        writes back only ST0, so the held values are kept here (hs_) and moved down by its net push
        d_ (c->top before - after): 0 = nothing changes, 1 = a float result in ST0 and the rest one
        lower. Anything else (not expected): every slot from c->r."""
        def sv(k):
            ro = 0x1100 + 16 * k
            return ('s_%x' % ro) if (ro, 'x') in self.slots else 'R10(0x%x)' % ro
        hold = ' '.join('hs_[%d] = %s;' % (k, sv(k)) for k in range(7))
        mv = ' '.join('%s = hs_[%d];' % (sv(k), k - 1) for k in range(7, 0, -1))
        if (0x1100, 'x') in self.slots: mv += ' s_1100 = R10(0x1100);'
        full = ''.join(' s_%x = R10(0x%x);' % (ro, ro) for ro, kind in self.slots if kind == 'x')
        return ('{ double hs_[7]; %s %s uint32_t t0_ = c->top; %s%s uint32_t d_ = (t0_ - c->top) & 7u; '
                'if (d_ == 1u) { %s } else if (d_) {%s } }' % (S, hold, cl, R, mv, full))

    def reload(self, xmask=0xff):
        s = ''
        for ro, kind in self.slots:
            if kind == 'g': s += ' r_%x.d = R4(0x%x);' % (ro, ro)
            elif kind == 'f': s += ' fl_%x = R1(0x%x);' % (ro, ro)
            elif kind == 'x':
                if xmask >> ((ro - 0x1100) // 16) & 1: s += ' s_%x = R10(0x%x);' % (ro, ro)
            else: s += ' top_ = c->top;'
        return s

    def dirty_flow(self, f):
        """per op: slots that may differ from c->r just before it (written since entry or the last
        call); self.dop[(ii, oi)], self.dft[ii] = after the instruction (its fall-through)"""
        self.dop, self.dft = {}, {}
        if not self.slots: return
        idx = {ins[0]: i for i, ins in enumerate(f.ins)}
        n = len(f.ins)
        din = [0] * n
        allw = []
        for addr, ln, txt, ops in f.ins:
            w = 0
            for m, out, a in ops: w |= self.wbits(m, out, a)
            allw.append(w)
        def walk(ii, record):
            addr, ln, txt, ops = f.ins[ii]
            inner = any(m in ('BRANCH', 'CBRANCH') and a[0].sp == 'c' for m, out, a in ops)
            d = din[ii] | (allw[ii] if inner else 0)
            outs = []
            term = False
            for oi, (m, out, a) in enumerate(ops):
                if record: self.dop[(ii, oi)] = d
                if m in ('BRANCH', 'CBRANCH') and a[0].sp != 'c' and a[0].off in idx: outs.append((idx[a[0].off], d))
                if m == 'BRANCHIND':
                    for t in self.switches.get(addr, ()):
                        if t in idx: outs.append((idx[t], d))
                # a call writes the registers back, so nothing is dirty after it; but not inside an
                # instruction with branches of its own: the ops after this one may be another branch
                # (CPUID: one CALLOTHER per leaf), which this call never ran before (tier0 crash,
                # stale EDI after co_cpuid_Version_info, 2026-12-10)
                if m in ('CALL', 'CALLIND', 'CALLOTHER') and not inner and not (self.is_pure(m, a) and out is not None):
                    d = 0
                    if X87 and self.xafter.get((ii, oi), (0, 0, False))[2]:
                        for ro, kind in self.slots:
                            if kind == 'x': d |= self.sbit[ro]
                d |= self.wbits(m, out, a)
                term = m in ('BRANCH', 'RETURN', 'BRANCHIND') and not (m == 'BRANCH' and a[0].sp == 'c')
            if inner: d |= allw[ii]
            if record: self.dft[ii] = d
            if not term and addr + ln in idx: outs.append((idx[addr + ln], d))
            return outs
        changed = True
        while changed:
            changed = False
            for ii in range(n):
                for j, d in walk(ii, False):
                    if din[j] | d != din[j]: din[j] |= d; changed = True
        for ii in range(n): walk(ii, True)

    # ---- dead flag / dead temp removal ----------------------------------
    def dce(self, f, targets, summary=None):
        # Flag liveness over the whole function (bit k = flag byte FLAG_LO + k). A flag write that
        # no path reads before it is overwritten is dropped. Assumptions: a CALL clobbers the flags
        # and the callee does not read them; RETURN and jumps out of the function keep every flag
        # (hand-written code may hand flags to its caller). Instructions with branches inside their
        # own p-code (REP, shifts by CL...) are left alone and read every flag.
        ALL = (1 << (FLAG_HI - FLAG_LO + 1)) - 1
        def bits(v):
            if v is None or v.sp != 'r' or v.off > FLAG_HI or v.off + v.size <= FLAG_LO: return 0
            b = 0
            for o in range(max(v.off, FLAG_LO), min(v.off + v.size, FLAG_HI + 1)): b |= 1 << (o - FLAG_LO)
            return b
        idx = {ins[0]: i for i, ins in enumerate(f.ins)}
        inner = [any(m in ('BRANCH', 'CBRANCH') and a[0].sp == 'c' for m, out, a in ops) for addr, ln, txt, ops in f.ins]
        live_in = [0] * len(f.ins)
        # summary = (flags live at RETURN, at jumps out): only report, change nothing
        fret = summary[0] if summary else self.f_ret()
        tails, needs, needind = set(), set(), set()
        def tgt(t):
            if t in idx: return live_in[idx[t]]
            if summary: tails.add(t); return summary[1]
            return self.f_tail(t)
        def scan(ii, mark):
            addr, ln, txt, ops = f.ins[ii]
            if inner[ii]:
                if not LEAN or any(m in ('CALL', 'CALLIND', 'BRANCHIND') for m, out, a in ops): return ALL
                # its writes may be skipped (count 0): nothing is killed, every flag it may read is live
                live = tgt(addr + ln)
                for m, out, a in ops:
                    if m == 'RETURN': live |= fret
                    elif m in ('BRANCH', 'CBRANCH') and a[0].sp != 'c': live |= tgt(a[0].off)
                    for v in a: live |= bits(v)
                return live
            live = tgt(addr + ln)              # fall-through (dropped below if the last op does not fall through)
            # --lean: an op whose temp nothing live uses reads nothing. A shift by a constant that is
            # not 0 always writes its flags (Ghidra spells "count 0 keeps the old flag" as a read of it).
            # A flag the instruction itself wrote before the read counts: ROL r,1 is CF = msb; r = r << 1 | CF
            used = set()
            noread = LEAN and bool(SHIFT_IMM.match(txt)) and not SHIFT_0.search(txt)
            own = []
            if noread:
                w = 0
                for m, out, a in ops: own.append(w); w |= bits(out)
            for oi in range(len(ops) - 1, -1, -1):
                m, out, a = ops[oi]
                if m == 'RETURN': live = fret
                elif m == 'BRANCHIND':
                    live = fret
                    for t in self.switches.get(addr, ()): live |= tgt(t)
                elif m == 'BRANCH': live = tgt(a[0].off)
                elif m == 'CBRANCH': live |= tgt(a[0].off) | bits(a[1])
                elif m in ('CALL', 'CALLIND'):
                    if summary and live & FARITH and not txt.startswith('INT'):
                        if m == 'CALL' and a[0].off in self.entries: needs.add(a[0].off)
                        else: needind.add(addr)
                    live = ALL if txt.startswith('INT') and not LEAN else (0 if not LEAN else FKEEP if m == 'CALLIND' or summary else self.f_call(a[0].off))
                    for v in a[1:]: live |= bits(v)
                else:
                    ob = bits(out)
                    if ob and out.size == 1 and not (live & ob) and m != 'CALLOTHER':
                        if mark is not None: mark.add((ii, oi))
                        continue                 # dropped: its inputs are not read
                    if LEAN:
                        if out is not None and out.sp == 'u':
                            hit = any(out.off < o + s and o < out.off + out.size for o, s in used)
                            if not hit and m not in ('LOAD', 'CALLOTHER') and not m.startswith('AT_'): continue
                            used = {(o, s) for o, s in used if not (out.off <= o and o + s <= out.off + out.size)}
                        for v in a:
                            if v.sp == 'u': used.add((v.off, v.size))
                    live &= ~ob
                    for v in a: live |= bits(v) & own[oi] if noread else bits(v)
                if LEAN and m in ('CALL', 'CALLIND', 'CBRANCH', 'BRANCHIND', 'RETURN'):
                    for v in a:
                        if v.sp == 'u': used.add((v.off, v.size))
            return live
        changed = True
        while changed:
            changed = False
            for ii in range(len(f.ins) - 1, -1, -1):
                v = scan(ii, None)
                if v != live_in[ii]: live_in[ii] = v; changed = True
        if summary:
            needs.clear(); needind.clear()
            for ii in range(len(f.ins)): scan(ii, None)
            return (live_in[idx[f.entry]] if f.entry in idx else ALL), tails, needs, needind
        dead = set()
        for ii in range(len(f.ins)): scan(ii, dead)
        for ii, (addr, ln, txt, ops) in enumerate(f.ins):
            if any(m in ('BRANCH', 'CBRANCH') and a[0].sp == 'c' for m, out, a in ops):
                keep = [o for oi, o in enumerate(ops) if (ii, oi) not in dead] if False else ops
                continue
            used = set()
            new = []
            for oi in range(len(ops) - 1, -1, -1):
                m, out, a = ops[oi]
                drop = (ii, oi) in dead
                if not drop and out is not None and out.sp == 'u' and m not in CTRL and m != 'LOAD' and not m.startswith('AT_') \
                        and not any(out.off < o + s and o < out.off + out.size for o, s in used):
                    drop = True
                if drop: continue
                if out is not None and out.sp == 'u':
                    used = {(o, s) for o, s in used if not (out.off <= o and o + s <= out.off + out.size)}
                for v in a:
                    if v.sp == 'u': used.add((v.off, v.size))
                new.append(ops[oi])
            new.reverse()
            f.ins[ii][3] = new

    # ---- one function ----------------------------------------------------
    def function(self, f):
        self.addrs = {i[0] for i in f.ins}
        self.labels, self.plabels = set(), set()
        targets = set()
        for addr, ln, txt, ops in f.ins:
            for m, out, a in ops:
                if m in ('BRANCH', 'CBRANCH') and a[0].sp == 'm': targets.add(a[0].off)
            targets.update(self.switches.get(addr, ()))
        self.rf = f.entry in self.retflags
        if self.flagdce: self.dce(f, targets)
        if X87:
            normal = self.xE.get(f.entry, 0xff) == 0
            self.xentry, self.xafter = self.x87_live(f, normal, True)
            self.xret = X87[1] if normal else 0xff
        self.promote(f)
        self.dirty_flow(f)
        ALLD = (1 << len(self.slots)) - 1
        # unique temps: scalars, or byte clusters when sizes overlap
        us = set()
        for addr, ln, txt, ops in f.ins:
            for m, out, a in ops:
                for v in ([out] if out is not None else []) + a:
                    if v.sp == 'u': us.add((v.off, v.size))
        self.uscalar, self.ucluster, decl = set(), {}, []
        cl = []
        for off, size in sorted(us):
            if cl and off < cl[-1][1]:
                cl[-1][1] = max(cl[-1][1], off + size); cl[-1][2].append((off, size))
            else:
                cl.append([off, off + size, [(off, size)]])
        for base, end, mem in cl:
            if len(mem) == 1 and ctype(mem[0][1]):
                self.uscalar.add(mem[0]); decl.append('%s u%x_%d;' % (ctype(mem[0][1]), mem[0][0], mem[0][1]))
            else:
                for k in mem: self.ucluster[k] = base
                decl.append('uint8_t ub%x[%d];' % (base, max(end - base, 16)))
        body = []
        n = len(f.ins)
        for ii, (addr, ln, txt, ops) in enumerate(f.ins):
            lines, term = [], False
            self.cur_txt = txt
            self.cur_addr = addr
            self.cur_ii = ii
            for oi, o in enumerate(ops):
                self.cur_d = self.dop.get((ii, oi), ALLD)
                try:
                    s = self.op(f, addr, oi, o, addr + ln)
                except Unsup as e:
                    self.unsup[str(e)] += 1
                    s = 'UNSUP(c, 0x%xu); /* %s */' % (addr, e)
                except KeyError as e:
                    self.unsup['key_' + o[0]] += 1
                    s = 'UNSUP(c, 0x%xu); /* %s %s */' % (addr, o[0], e)
                lines.append((oi, s))
                term = o[0] in ('BRANCH', 'RETURN', 'BRANCHIND') and not (o[0] == 'BRANCH' and o[2][0].sp == 'c')
            body.append((addr, txt, lines, len(ops)))
            nxt = addr + ln
            if not term and (ii + 1 >= n or f.ins[ii + 1][0] != nxt):
                self.cur_d = self.dft.get(ii, ALLD)
                body.append((None, None, [(-1, self.jump(nxt))], 0))
        out = []
        if HOOKABLE and f.entry not in OVERRIDES:
            # --hookable (L4D2VR's MinHook detours): hk_ADDR = guest address of a detour written over
            # this function's entry at run time (0 = none); f_ADDR_orig is the body, which the
            # detour's trampoline reaches (the host maps trampolines back to it)
            out += ['uint32_t hk_%08x;' % f.entry, 'void f_%08x_orig(Cpu *c);' % f.entry,
                    'void f_%08x(Cpu *c) { uint32_t t_ = __atomic_load_n(&hk_%08x, __ATOMIC_RELAXED); '
                    'if (__builtin_expect(t_ != 0, 0)) { call_ind(c, t_); return; } f_%08x_orig(c); }' % ((f.entry,) * 3),
                    'void f_%08x_orig(Cpu *restrict c) {' % f.entry]
        elif f.entry in OVERRIDES:
            # the host may replace this function at run time (see fgm/overrides.txt)
            # f_ADDR_orig stays callable so a host override can wrap the original (logging, checks)
            out += ['void (*ov_%08x)(Cpu *c);' % f.entry, 'void f_%08x_orig(Cpu *c);' % f.entry,
                    'void f_%08x(Cpu *c) { if (ov_%08x) ov_%08x(c); else f_%08x_orig(c); }' % ((f.entry,) * 4),
                    'void f_%08x_orig(Cpu *restrict c) {' % f.entry]
        else:
            # restrict: guest memory (MB + address) never overlaps the register file in *c, so the
            # compiler may keep registers in host registers across guest stores (FGM_FN_ENTRY: cpu.h)
            out.append('void f_%08x(Cpu *restrict c) {' % f.entry)
        out.append('  FGM_FN_ENTRY')
        for i in range(0, len(decl), 8): out.append('  ' + ' '.join(decl[i:i + 8]))
        sd = self.slot_decl()
        for i in range(0, len(sd), 6): out.append('  ' + ' '.join(sd[i:i + 6]))
        # instructions are emitted in address order; the entry is not always the lowest one
        if f.ins[0][0] != f.entry:
            if f.entry not in self.addrs: raise SystemExit('entry %x has no instruction' % f.entry)
            self.labels.add(f.entry)
            out.append('  goto L_%x;' % f.entry)
        for addr, txt, lines, nops in body:
            if addr is None:
                out.append('  ' + lines[0][1]); continue
            pl = {j for a, j in self.plabels if a == addr}
            out.append(('L_%x: ;' % addr if addr in self.labels else '') + '  TR(0x%xu); /* %s */' % (addr, txt.replace('*/', '* /')))
            for oi, s in lines:
                if oi in pl: out.append('P_%x_%d: ;' % (addr, oi))
                out.append('  ' + s)
            if nops in pl: out.append('P_%x_%d: ;' % (addr, nops))
        out.append('}')
        return '\n'.join(out)


def lean_prep(f, userops):
    for ins in f.ins:
        ops = ins[3]
        if ops and ops[0][0] == 'CALLOTHER' and userops.get(ops[0][2][0].off) == 'LOCK':
            if ops[-1][0] != 'CALLOTHER' or userops.get(ops[-1][2][0].off) != 'UNLOCK': raise SystemExit('LOCK without UNLOCK at %x' % ins[0])
            ins[3] = atomize(ins[2], ops)


def flag_solve(g, fns):
    """which flags each function reads at its entry (g.elive) and which functions' flags some
    caller reads after they return (g.retflags). One liveness run per assumption, then a fixpoint."""
    S = {}
    for f in fns:
        base, tails, n0, i0 = g.dce(f, None, (FKEEP, FKEEP))
        big, nt, it = base, n0, i0
        if tails: big, _, nt, it = g.dce(f, None, (FKEEP, FALL))
        _, _, nr, ir = g.dce(f, None, (FALL, FALL))
        S[f.entry] = (base, big, {t for t in tails if t in g.entries}, n0, i0, nt, it, nr, ir)
    el = {e: s[0] for e, s in S.items()}
    ch = True
    while ch:
        ch = False
        for e, s in S.items():
            v = el[e]
            for t in s[2]: v |= el.get(t, FKEEP) & (s[1] & ~s[0])
            if v != el[e]: el[e] = v; ch = True
    rf, todo, ind = set(), [], set()
    for e, s in S.items():
        through = any(el.get(t, FKEEP) & FARITH for t in s[2])
        todo += s[5] if through else s[3]
        ind |= s[6] if through else s[4]
    while todo:
        e = todo.pop()
        if e in rf: continue
        rf.add(e)
        if e in S: todo += list(S[e][7]) + list(S[e][2]); ind |= S[e][8]
    g.elive, g.retflags = el, rf
    print('lean: %d functions, %d read flags at entry, %d return flags, %d indirect calls with flags read after' %
          (len(S), sum(1 for v in el.values() if v & FARITH), len(rf), len(ind)))
    print('  return flags: ' + ' '.join('%x' % e for e in sorted(rf)[:40]))
    print('  indirect: ' + ' '.join('%x' % a for a in sorted(ind)[:40]))


def main():
    pdir, funcs, indirect, outdir = sys.argv[1:5]
    only, flagdce = None, True
    args = sys.argv[5:]
    while args:
        a = args.pop(0)
        if a == '--only': only = {int(x, 16) for x in args.pop(0).split(',')}
        elif a == '--noflagdce': flagdce = False
        elif a == '--nopromote':
            global PROMOTE
            PROMOTE = False
        elif a == '--reloc':
            global RELOC_SITES, RELOC_DELTA
            rp = args.pop(0)
            RELOC_SITES, RELOC_DELTA = load_relocs(rp, int(args.pop(0), 16))
            IMPORTS.update(load_imports(rp))
            print('relocation sites: %d, delta %+#x' % (len(RELOC_SITES), RELOC_DELTA))
        elif a == '--table':          # name of the address -> function table (one per module)
            global TABLE
            TABLE = args.pop(0)
        elif a == '--overrides':
            for line in open(args.pop(0)):
                line = line.split('#')[0].strip()
                if line: OVERRIDES.add(int(line, 16))
        elif a == '--patched':        # lines: <imm32 address> <original value> (hex, # comments)
            for line in open(args.pop(0)):
                p = line.split('#')[0].split()
                if len(p) >= 2: PATCHED[int(p[0], 16)] = int(p[1], 16)
        elif a == '--hookable':
            global HOOKABLE
            HOOKABLE = True
        elif a == '--lean':
            global LEAN
            LEAN = True
        elif a == '--break':
            global BREAK
            BREAK = args.pop(0)
        elif a == '--x87':            # MIN,MOUT slot masks (hex), the same for every module; see X87
            global X87
            X87 = tuple(int(x, 16) for x in args.pop(0).split(','))
        elif a == '--x87report':      # only check the masks over this module, write nothing
            global X87REPORT
            X87REPORT = True
    os.makedirs(outdir, exist_ok=True)
    entries = {}
    for line in list(open(funcs))[1:]:
        p = line.rstrip('\n').split('\t')
        entries[int(p[0], 16)] = p[1]
    switches = {}
    for line in list(open(indirect))[1:]:
        p = line.rstrip('\n').split('\t')
        if p[2] == 'jmp' and len(p) > 3 and p[3]:
            # targets like EXTERNAL:000000ee are import thunks: left to jmp_ind at run time
            tg = [int(x, 16) for x in p[3].split(';') if ':' not in x]
            if tg: switches[int(p[0], 16)] = tg
    userops = {}
    for line in open(os.path.join(pdir, 'userops.tsv')):
        i, nme = line.rstrip('\n').split('\t')
        userops[int(i)] = nme
    g = Gen(entries, switches, userops, flagdce)
    done, fi, buf, nops = [], 0, [], 0

    def flush():
        nonlocal fi, buf
        if not buf: return
        with open(os.path.join(outdir, 'gen_%03d.c' % fi), 'w', newline='\n') as w:
            w.write('#define FGM_GEN 1\n#include "cpu.h"\n#include "gen.h"\n\n' +'\n\n'.join(buf) + '\n')
        fi += 1; buf = []

    def functions(sub=None):
        for f in parse(os.path.join(pdir, 'pcode.txt'), only if sub is None else (sub if only is None else sub & only)):
            if not f.ins: continue
            if LEAN: lean_prep(f, userops)
            yield f
    if X87:
        g.x87_solve(functions)
        if X87REPORT:
            for f in functions(): g.x87_live(f, g.xE.get(f.entry, 0xff) == 0, True)
            print('x87: ' + ', '.join('%s %d' % kv for kv in sorted(XSTATS.items())))
            for k, v in XEX.items(): print('  %s: %s' % (k, ' '.join(v[:60])))
            return
        ATOMIZED.clear(); RELOC_FIXED[0] = PATCHED_FIXED[0] = 0
    if LEAN:
        flag_solve(g, functions())
        ATOMIZED.clear(); RELOC_FIXED[0] = PATCHED_FIXED[0] = 0

    for f in functions():
        buf.append(g.function(f)); done.append(f.entry)
        nops += sum(len(i[3]) for i in f.ins)
        if len(buf) >= PER: flush()
    flush()
    with open(os.path.join(outdir, 'gen.h'), 'w', newline='\n') as w:
        proto = entries if only is None else {e: 0 for e in done}
        w.write('#pragma once\n' + ''.join('void f_%08x(Cpu *c);\n' % e for e in sorted(proto)))
        if HOOKABLE:
            w.write(''.join('extern uint32_t hk_%08x; void f_%08x_orig(Cpu *c);\n' % (e, e) for e in sorted(proto) if e not in OVERRIDES))
    with open(os.path.join(outdir, 'gen_table.c'), 'w', newline='\n') as w:
        count = 'gen_count' if TABLE == 'gen_table' else TABLE + '_count'
        w.write('#include "cpu.h"\n#include "gen.h"\nconst FnEnt %s[] = {\n' % TABLE)
        w.write(''.join('  {0x%xu, f_%08x},\n' % (e, e) for e in sorted(done)))
        w.write('};\nconst unsigned %s = %d;\n' % (count, len(done)))
        if HOOKABLE:   # entry -> detour slot + original body, for the host's hook tracking
            hk = [e for e in sorted(done) if e not in OVERRIDES]
            w.write('const HookEnt %s_hooks[] = {\n' % TABLE)
            w.write(''.join('  {0x%xu, &hk_%08x, f_%08x_orig},\n' % (e, e, e) for e in hk))
            w.write('};\nconst unsigned %s_hooks_count = %d;\n' % (TABLE, len(hk)))
    # gen files left from an earlier run that made more of them would be built and linked too
    for name in os.listdir(outdir):
        m = re.fullmatch(r'gen_(\d{3})\.c', name)
        if m and int(m.group(1)) >= fi:
            os.remove(os.path.join(outdir, name)); print('removed stale', name)
    print('functions=%d files=%d ops_emitted=%d' % (len(done), fi, nops))
    if LEAN: print('atomics: ' + ', '.join('%s %d' % x for x in ATOMIZED.most_common()))
    if RELOC_SITES: print('relocated operands: %d' % RELOC_FIXED[0])
    if PATCHED: print('live immediates: %d of %d' % (PATCHED_FIXED[0], len(PATCHED)))
    for k, v in g.unsup.most_common(40): print('  unsupported %-20s %d' % (k, v))
    if X87:
        print('x87: ' + ', '.join('%s %d' % kv for kv in sorted(XSTATS.items())))
        for k, v in XEX.items(): print('  %s: %s' % (k, ' '.join(v[:60])))


main()
