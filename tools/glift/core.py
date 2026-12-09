"""core.py: the frame the riscv64 and ppc64le lifts share (tools/glift, docs/LINUX.md 1b).

The same design as the arm64 route (tools/a64lift/la64.py), for instruction sets whose semantics are written here
instead of vendored: an ISA module (rv64.py, ppc64.py) decodes machine words into Insn records and emits LLVM IR for
each one over a register file in memory (linux/rv_cpu.h, linux/pp_cpu.h); this file decides regions and entry points,
keeps the registers in SSA values inside a region, writes back what changed, and leaves every region by a guaranteed
tail call. Nothing is decoded or translated at run time: an address with no lifted code stops the program by name
(la_nocode), an instruction the ISA module does not cover stops at that instruction by name (la_unlifted).

A region is one LLVM function from a start (the program's entry, a symbol, a call target, a pointer to code found in
data or in the code itself) to the next. It enters through a switch on la_cpu.pc over its entry points: its start, the
targets of branches from other regions, return addresses, every instruction of a region with a computed jump (a jump
table may land anywhere), and, for precise signals, every instruction that can fault and the one after it (a handler
retries it or skips it). Registers are loaded into SSA values once at the top; before each instruction that can fault
the registers written since the last such point and the instruction's pc go back to la_cpu (dirty-flow analysis below),
so a fault's signal frame holds the program's state at the faulting instruction. Loop back-edges test lx_sig_flag so
an asynchronous signal is taken promptly."""
import struct

LA_BASE = 0x10000000000          # 1 TB, the base of every Linux route (tools/elf2mac.py LX_BASE)
DATA = ('<data>',)
M64 = (1 << 64) - 1

# PRECISE: registers and pc in la_cpu before every instruction that can fault; BACKEDGE: a signal check on every loop
# branch. Both on in every build; the selftest turns each off once to show what it is for
PRECISE, BACKEDGE = True, True
# WINDOW: the program is 32-bit and lives in the 32-bit Linux layer's 4 GB window (linux/lx32.h): every address is an
# offset from pe2_mem, and the signal flag is that layer's (lx32_sig_flag). Set by the front end's caller.
WINDOW = False

# kinds of instruction (Insn.kind) and what control does after the instruction's own IR
#   seq     falls through                      jump    direct, unconditional          cond    direct, emit -> i1
#   call    direct, the ISA wrote the link     ccall   direct call taken when emit's i1 is true (link written always)
#   ijump   computed jump, emit -> i64 target  icall   computed call                  ret     return, emit -> target
#   cijump/cicall/cret: the same, emit -> (i1, i64)
#   sys     the system call instruction (la_svc)
#   trap    always traps, emit -> signal       ctrap   traps when emit's i1 is true, emit -> (i1, signal)
#   bad     not lifted: la_unlifted with Insn.why
CALLS = ('call', 'icall', 'ccall', 'cicall')
INDIRECT = ('ijump', 'icall', 'ret', 'cijump', 'cicall', 'cret')


class Insn:
    __slots__ = ('addr', 'size', 'name', 'f', 'kind', 'target', 'mem', 'why')

    def __init__(self, addr, size, name, kind='seq', target=None, mem=False, why=None, **f):
        self.addr, self.size, self.name, self.kind, self.target, self.mem, self.why, self.f = addr, size, name, kind, target, mem, why, f

    def __repr__(self):
        return f'Insn({self.addr:#x} {self.name} {self.kind} {self.f})'


def k(v):
    """an i64 constant as LLVM reads it (two's complement for the top half)"""
    v &= M64
    return str(v - (1 << 64) if v >> 63 else v)


def ir_str(s):
    return ''.join(c if 0x20 <= ord(c) < 0x7f and c not in '"\\' else f'\\{ord(c) & 0xff:02X}' for c in s.encode('ascii', 'replace').decode())


class Ctx:
    """the IR of one instruction, written by the ISA module's emit; the frame adds flushes and control around it"""

    def __init__(self, isa, insn, counter):
        self.isa, self.insn, self.n, self.buf = isa, insn, counter, []
        self.reads, self.writes = set(), set()
        self.pc, self.next = insn.addr, insn.addr + insn.size

    def t(self):
        self.n[0] += 1
        return f'%t{self.n[0]}'

    def label(self, what='B'):
        self.n[0] += 1
        return f'{what}{self.n[0]}'

    def e(self, line):
        self.buf.append('  ' + line)

    def v(self, expr):
        t = self.t(); self.e(f'{t} = {expr}'); return t

    def g(self, r):
        """the value of a register the frame keeps in SSA (isa.REGS)"""
        self.reads.add(r)
        return self.v(f'load {self.isa.REGS[r][1]}, ptr %r_{r}')

    def s(self, r, val):
        self.writes.add(r)
        self.e(f'store {self.isa.REGS[r][1]} {val}, ptr %r_{r}')

    def cl(self, ty, off):
        """a field of the register file that lives in memory only (floating-point and vector registers)"""
        p = self.v(f'getelementptr i8, ptr %cpu, i64 {off}')
        return self.v(f'load {ty}, ptr {p}, align 1')

    def cs(self, ty, off, val):
        p = self.v(f'getelementptr i8, ptr %cpu, i64 {off}')
        self.e(f'store {ty} {val}, ptr {p}, align 1')

    def ld(self, ty, a):
        return self.v(f'load {ty}, ptr {self.ptr(a)}, align 1')

    def st(self, ty, a, val):
        self.e(f'store {ty} {val}, ptr {self.ptr(a)}, align 1')

    def ptr(self, a):
        if not WINDOW: return self.v(f'inttoptr i64 {a} to ptr')
        # a 32-bit program's address is an offset into its 4 GB window (pe2_mem, the 32-bit Linux layer's): its low
        # 32 bits, whatever the register's upper half holds (MIPS keeps 32-bit values sign-extended)
        m = self.v('load ptr, ptr @pe2_mem, align 8, !invariant.load !1')
        return self.v(f'getelementptr i8, ptr {m}, i64 {self.v(f"and i64 {a}, 4294967295")}')

    def call(self, rty, fn, args):
        a = ', '.join(args)
        if rty == 'void':
            self.e(f'call void @{fn}({a})'); return None
        return self.v(f'call {rty} @{fn}({a})')

    # small helpers the ISA modules share
    def sext(self, ty, v, to='i64'):
        return self.v(f'sext {ty} {v} to {to}')

    def zext(self, ty, v, to='i64'):
        return self.v(f'zext {ty} {v} to {to}')

    def trunc(self, v, ty, frm='i64'):
        return self.v(f'trunc {frm} {v} to {ty}')

    def sel(self, c, ty, a, b):
        return self.v(f'select i1 {c}, {ty} {a}, {ty} {b}')


def runs(insns):
    """first addresses of each run of code (after data, or after a gap)"""
    out, prev = set(), None
    for a, mn, ins in insns:
        if mn not in DATA and (prev is None or prev[1] in DATA or a != prev[0] + prev[2].size): out.add(a)
        prev = (a, mn, ins)
    return out


def plan(insns, seeds, entry, extra_starts=()):
    """regions and entry points, as la64.plan: regions start at the entry, seeds, call targets and runs of code"""
    code = [t for t in insns if t[1] not in DATA]
    at = {a for a, _, _ in code}
    starts = {entry} | {s for s in seeds if s in at} | {s for s in extra_starts if s in at} | runs(insns)
    rets, cross = set(), []
    for a, mn, ins in code:
        nx = a + ins.size
        if ins.kind in ('call', 'ccall') and ins.target in at: starts.add(ins.target)
        if ins.kind in CALLS or ins.kind == 'sys': rets.add(nx)
        if ins.kind == 'sys': rets.add(a)                                 # SA_RESTART runs it again from itself
        if PRECISE and ins.mem: rets.update((a, nx))                      # a fault handler retries it or skips it
        if ins.kind in ('trap', 'ctrap'): rets.update((a, nx))
        if ins.target is not None and ins.kind not in ('call',): cross.append((a, ins.target))
    order = sorted(starts)
    regions, kk, cur, region_of = [], 0, None, {}
    for t in code:
        while kk < len(order) and order[kk] <= t[0]:
            cur = (order[kk], []); regions.append(cur); kk += 1
        if cur is None: continue
        cur[1].append(t); region_of[t[0]] = cur[0]
    regions = [r for r in regions if r[1]]
    entries = {r[0] for r in regions} | {a for a in rets if a in region_of}
    for a, t in cross:
        if t in region_of and region_of.get(a) != region_of[t]: entries.add(t)
    # a fall-through into another region lands on an entry too: normally the next region starts there, but where
    # decodes overlap (a MIPS branch with its delay slot, and the slot decoded on its own as a start) the instruction
    # after the pair is the second of the next region
    for a, mn, ins in code:
        if ins.kind in ('jump', 'ijump', 'ret', 'trap', 'bad'): continue          # these never fall through
        nx = a + ins.size
        if nx in region_of and region_of.get(a) != region_of[nx]: entries.add(nx)
    for st, body in regions:
        if any(ins.kind in ('ijump', 'cijump') for _, _, ins in body):
            entries.update(a for a, _, _ in body)    # a jump table can land on any instruction of its region
    return regions, entries


class Region:
    def __init__(self, isa, st, body, entries, starts, region_start_of):
        self.isa, self.st, self.body, self.entries, self.starts = isa, st, body, entries, starts
        self.region_start_of = region_start_of
        self.inside = {a for a, _, _ in body}
        self.counter = [0]
        self.unlifted = []
        self.calls = set()

    def target_fn(self, t):
        """the function a transfer to t tail-calls: t's region when t is an entry of one, else la_go"""
        r = self.region_start_of.get(t)
        if r is not None and t in self.entries:
            self.calls.add(r); return f'R_{r:x}'
        return 'la_go'

    def text(self):
        isa = self.isa
        ctxs = []
        for a, mn, ins in self.body:
            c = Ctx(isa, ins, self.counter)
            if ins.kind == 'bad':
                res = None; self.unlifted.append((a, ins.why or ins.name))
            else:
                try:
                    res = isa.emit(c, ins)
                except Unlifted as ex:
                    c = Ctx(isa, ins, self.counter); ins = Insn(a, ins.size, ins.name, 'bad', why=str(ex), mem=False)
                    res = None; self.unlifted.append((a, str(ex)))
            ctxs.append((ins, c, res))
        # dirty flow: registers written since the last point where la_cpu was made whole
        idx = {ins.addr: k for k, (ins, _, _) in enumerate(ctxs)}
        din = [set() for _ in ctxs]
        changed = True
        while changed:
            changed = False
            for k_, (ins, c, res) in enumerate(ctxs):
                out = self._dout(ins, c, din[k_])
                for s in self._succ(ins):
                    j = idx.get(s)
                    if j is not None and not out <= din[j]:
                        din[j] |= out; changed = True
        used = set()
        for ins, c, _ in ctxs: used |= c.reads | c.writes
        used = sorted(used)
        L = [f'define void @R_{self.st:x}(ptr %cpu) {{', 'entry:']
        for r in used:
            off, ty = isa.REGS[r]
            L += [f'  %r_{r} = alloca {ty}', f'  %a_{r} = getelementptr i8, ptr %cpu, i64 {off}',
                  f'  %i_{r} = load {ty}, ptr %a_{r}', f'  store {ty} %i_{r}, ptr %r_{r}']
        L += [f'  %pc0p = getelementptr i8, ptr %cpu, i64 {isa.OFF_PC}', '  %pc0 = load i64, ptr %pc0p']
        ent = sorted(a for a in self.inside if a in self.entries)
        L.append('  switch i64 %pc0, label %nocode [' + ' '.join(f'i64 {k(a)}, label %L{a:x}' for a in ent) + ']')
        L += ['nocode:', '  call void @la_nocode(ptr %cpu, i64 %pc0)', '  unreachable']
        for k_, (ins, c, res) in enumerate(ctxs):
            L += self._insn(ins, c, res, din[k_], used)
        L.append('}')
        return '\n'.join(L) + '\n'

    def _dout(self, ins, c, din):
        if ins.kind == 'sys': return set()
        base = set() if (PRECISE and ins.mem) else set(din)
        return base | c.writes

    def _succ(self, ins):
        nx = ins.addr + ins.size
        k_ = ins.kind
        if k_ in ('seq', 'sys', 'ctrap'): return [nx]
        if k_ == 'cond': return [ins.target, nx]
        if k_ == 'jump': return [ins.target]
        if k_ in ('ccall', 'cijump', 'cicall', 'cret'): return [nx]
        return []

    def _flush(self, regs, used):
        out = []
        for r in sorted(regs):
            if r not in used: continue
            off, ty = self.isa.REGS[r]
            self.counter[0] += 1; n = self.counter[0]
            out += [f'  %f{n} = load {ty}, ptr %r_{r}', f'  %fp{n} = getelementptr i8, ptr %cpu, i64 {off}',
                    f'  store {ty} %f{n}, ptr %fp{n}']
        return out

    def _setpc(self, v):
        self.counter[0] += 1; n = self.counter[0]
        return [f'  %pp{n} = getelementptr i8, ptr %cpu, i64 {self.isa.OFF_PC}', f'  store i64 {v}, ptr %pp{n}']

    def _exit(self, dirty, used, tgt, const=True):
        """leave the region for tgt (a constant address, or an i64 value when const is False)"""
        out = self._flush(dirty, used) + self._setpc(k(tgt) if const else tgt)
        fn = self.target_fn(tgt) if const else 'la_go'
        return out + [f'  musttail call void @{fn}(ptr %cpu)', '  ret void']

    def _edge(self, src, t, dirty, used):
        """a label that goes to t: inside (with a loop's signal check) or out of the region"""
        self.counter[0] += 1; n = self.counter[0]
        lab = f'E{n}'
        if t in self.inside:
            if BACKEDGE and t <= src:
                return lab, [f'{lab}:', f'  %sf{n} = load volatile i32, ptr @{"lx32_sig_flag" if WINDOW else "lx_sig_flag"}', f'  %sz{n} = icmp ne i32 %sf{n}, 0',
                             f'  br i1 %sz{n}, label %S{n}, label %L{t:x}, !prof !0', f'S{n}:'] + self._exit(dirty, used, t)
            return f'L{t:x}', []
        return lab, [f'{lab}:'] + self._exit(dirty, used, t)

    def _insn(self, ins, c, res, din, used):
        a, nx = ins.addr, ins.addr + ins.size
        L = [f'L{a:x}:']
        if ins.kind == 'bad':
            s = ins.why or ins.name
            L += self._flush(din, used)
            L += [f'  call void @la_unlifted(ptr %cpu, i64 {k(a)}, ptr @.u{a:x})', '  unreachable']
            self.strings = getattr(self, 'strings', []) + [f'@.u{a:x} = private constant [{len(s.encode()) + 1} x i8] c"{ir_str(s)}\\00"']
            return L
        if PRECISE and ins.mem:
            L += self._flush(din, used) + self._setpc(k(a))
        L += c.buf
        dout = (set() if (PRECISE and ins.mem) else set(din)) | c.writes
        kd = ins.kind
        if kd == 'seq':
            lab, extra = self._edge(a, nx, dout, used) if nx in self.inside else (None, None)
            if nx in self.inside: L += [f'  br label %{lab}'] + extra
            else: L += self._exit(dout, used, nx)
        elif kd == 'jump':
            lab, extra = self._edge(a, ins.target, dout, used)
            L += [f'  br label %{lab}'] + extra
        elif kd == 'cond':
            lt, et = self._edge(a, ins.target, dout, used)
            lf, ef = self._edge(a, nx, dout, used)
            L += [f'  br i1 {res}, label %{lt}, label %{lf}'] + et + ef
        elif kd == 'call':
            L += self._exit(dout, used, ins.target)
        elif kd == 'ccall':
            self.counter[0] += 1; n = self.counter[0]
            lf, ef = self._edge(a, nx, dout, used)
            L += [f'  br i1 {res}, label %C{n}, label %{lf}', f'C{n}:'] + self._exit(dout, used, ins.target) + ef
        elif kd in ('ijump', 'icall', 'ret'):
            L += self._exit(dout, used, res, const=False)
        elif kd in ('cijump', 'cicall', 'cret'):
            cnd, tv = res
            self.counter[0] += 1; n = self.counter[0]
            lf, ef = self._edge(a, nx, dout, used)
            L += [f'  br i1 {cnd}, label %C{n}, label %{lf}', f'C{n}:'] + self._exit(dout, used, tv, const=False) + ef
        elif kd == 'sys':
            self.counter[0] += 1; n = self.counter[0]
            L += self._flush(dout | set(din), used)
            L += [f'  %sv{n} = call i32 @la_svc(ptr %cpu, i64 {k(nx)})', f'  %sc{n} = icmp ne i32 %sv{n}, 0',
                  f'  br i1 %sc{n}, label %X{n}, label %Y{n}', f'X{n}:', '  musttail call void @la_go(ptr %cpu)', '  ret void',
                  f'Y{n}:']
            for r in used:
                off, ty = self.isa.REGS[r]
                L += [f'  %y{n}_{r}p = getelementptr i8, ptr %cpu, i64 {off}', f'  %y{n}_{r} = load {ty}, ptr %y{n}_{r}p',
                      f'  store {ty} %y{n}_{r}, ptr %r_{r}']
            if nx in self.inside:
                lab, extra = self._edge(a, nx, set(), used); L += [f'  br label %{lab}'] + extra
            else: L += self._exit(set(), used, nx)
        elif kd == 'trap':
            L += self._flush(dout, used) + [f'  call void @la_trap(ptr %cpu, i64 {k(a)}, i32 {res})', '  unreachable']
        elif kd == 'ctrap':
            cnd, sig = res
            self.counter[0] += 1; n = self.counter[0]
            lf, ef = self._edge(a, nx, dout, used)
            L += [f'  br i1 {cnd}, label %T{n}, label %{lf}', f'T{n}:'] + self._flush(dout, used) + \
                 [f'  call void @la_trap(ptr %cpu, i64 {k(a)}, i32 {sig})', '  unreachable'] + ef
        else:
            raise AssertionError(kd)
        return L


class Unlifted(Exception):
    """an instruction the ISA module decodes but does not lift: it stops there by name"""


RT_DECL = ['declare void @la_go(ptr)', 'declare i32 @la_svc(ptr, i64)', 'declare void @la_trap(ptr, i64, i32)',
           'declare void @la_unlifted(ptr, i64, ptr)', 'declare void @la_nocode(ptr, i64)']


def module_head(isa, arch):
    triple = 'arm64-apple-macosx14.4.0' if arch == 'arm64' else 'x86_64-apple-macosx14.4.0'
    # lx_sig_flag (linux/la_rt.c): some thread may have a deliverable signal; !0: a loop's check is rarely taken.
    # Everything a module defines is its own (internal) or a region (R_<address>, unique per unit's addresses)
    flag = 'lx32_sig_flag' if WINDOW else 'lx_sig_flag'
    return (f'target triple = "{triple}"\n' + '\n'.join(RT_DECL + isa.DECL) + '\n@lx_sig_flag = external global i32\n'.replace('lx_sig_flag', flag)
            + ('@pe2_mem = external global ptr\n!1 = !{}\n' if WINDOW else '') + '!0 = !{!"branch_weights", i32 1, i32 4000}\n')


def lift(isa, insns, seeds, entry, arch, shard=40000, tab='la_entries', extra_starts=()):
    """the IR: [(name, text)] shards, plus the table of entries (@<tab>, its length @<tab>_n) and what was not lifted"""
    regions, entries = plan(insns, seeds, entry, extra_starts)
    starts = {st for st, _ in regions}
    region_start_of = {}
    for st, body in regions:
        for a, _, _ in body: region_start_of[a] = st
    head = module_head(isa, arch)
    shards, cur, curn, unl, nins = [], [], 0, [], 0
    for st, body in regions:
        g = Region(isa, st, body, entries, starts, region_start_of)
        txt = g.text() + '\n'.join(getattr(g, 'strings', [])) + '\n'
        cur.append((st, txt, g.calls)); unl += g.unlifted; nins += len(body); curn += len(body)
        if curn >= shard: shards.append(cur); cur, curn = [], 0
    if cur: shards.append(cur)
    out = []
    for kk, fns in enumerate(shards):
        defined = {st for st, _, _ in fns}
        called = set().union(*(c for _, _, c in fns)) - defined
        ext = '\n'.join(f'declare void @R_{n:x}(ptr)' for n in sorted(called))
        out.append((f'{isa.PFX}{kk}.ll', head + ext + '\n' + '\n'.join(t for _, t, _ in fns)))
    ent = sorted(a for a in entries if a in region_start_of)
    rows = ',\n  '.join(f'{{ i64, ptr }} {{ i64 {k(a)}, ptr @R_{region_start_of[a]:x} }}' for a in ent)
    decls = '\n'.join(f'declare void @R_{st:x}(ptr)' for st, _ in regions)
    out.append((f'{tab}.ll', f'target triple = "{"arm64" if arch == "arm64" else "x86_64"}-apple-macosx14.4.0"\n' + decls +
                f'\n@{tab} = constant [{len(ent)} x {{ i64, ptr }}] [\n  {rows}\n]\n@{tab}_n = constant i64 {len(ent)}\n'))
    span = (min(a for a, _, _ in insns), max(a + i.size for a, _, i in insns)) if insns else (0, 0)
    return out, dict(regions=len(regions), entries=len(ent), instructions=nins, unlifted=unl, span=span)


# ---------------------------------------------------------------- the image
def image(e, data, rel_relative, rel_irelative):
    """the program laid out at its run-time address: (bias, lo, size, img, seeds, problems), as la64.image: a
    position-independent program's RELATIVE relocations are written at the new base (the program's own start-up code
    applying them again gets the same value), a fixed-address one moves with every aligned quadword of its data that
    holds an address inside it (never the tail of a string)"""
    loads = [p for p in e.phdrs if p['type'] == 1]
    lo = min(p['vaddr'] for p in loads) & ~0xfff
    hi = (max(p['vaddr'] + p['memsz'] for p in loads) + 0xfff) & ~0xfff
    bias = LA_BASE - lo
    img = bytearray(hi - lo)
    for p in loads:
        r = p['vaddr'] - lo; img[r:r + p['filesz']] = data[p['offset']:p['offset'] + p['filesz']]
    xr = [(p['vaddr'] - lo, p['vaddr'] - lo + p['memsz']) for p in loads if p['flags'] & 1]
    incode = lambda v: any(a <= v - LA_BASE < b for a, b in xr)
    seeds, problems = set(), {}
    if e.type == 3:
        rela = []
        for tag, sz in ((7, 8), (23, 2)):     # DT_RELA/DT_RELASZ, DT_JMPREL/DT_PLTRELSZ
            if tag in e.dyn and sz in e.dyn:
                o = e.off(e.dyn[tag][0])
                if o is not None: rela += [struct.unpack_from('<QQq', data, o + 24 * kk) for kk in range(e.dyn[sz][0] // 24)]
        for off, info, add in rela:
            t = info & 0xffffffff
            if t == rel_relative:
                struct.pack_into('<Q', img, off - lo, (add + bias) & M64)
                if incode(add + bias): seeds.add(add + bias)
            elif t == rel_irelative:
                if incode(add + bias): seeds.add(add + bias)
            elif t:
                problems.setdefault(f'relocation type {t}', []).append(off)
        if 36 in e.dyn:
            problems.setdefault('RELR relocations (the program applies them itself)', []).append(e.dyn[36][0])
    else:
        for p in loads:
            if p['flags'] & 1: continue
            a0, a1 = p['vaddr'] - lo, p['vaddr'] - lo + p['filesz']
            for a in range(a0 + (-a0 & 7), a1 - 7, 8):
                v = struct.unpack_from('<Q', img, a)[0]
                if not lo <= v < hi: continue
                if a and 0x20 <= img[a - 1] < 0x7f:
                    bs = v.to_bytes(8, 'little').rstrip(b'\0')
                    if bs and all(0x20 <= c < 0x7f for c in bs): continue
                struct.pack_into('<Q', img, a, v + bias)
                if incode(v + bias): seeds.add(v + bias)
    for s in e.symbols('.symtab'):
        nm, val, sz, typ, bind, shn = s
        if typ == 2 and val and shn and incode(val + bias): seeds.add(val + bias)
    return bias, lo, len(img), img, seeds, problems


def is32(data): return data[4] == 1


def shdrs(data):
    """the section headers of an ELF32 or ELF64 file as (name, type, flags, addr, offset, size, link, info, align,
    entsize), and a function giving a section's name"""
    if is32(data):
        shoff, = struct.unpack_from('<I', data, 32)
        shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 46)
        sh = [struct.unpack_from('<IIIIIIIIII', data, shoff + kk * shentsize) for kk in range(shnum if shoff else 0)]
    else:
        shoff, = struct.unpack_from('<Q', data, 40)
        shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 58)
        sh = [struct.unpack_from('<IIQQQQIIQQ', data, shoff + kk * shentsize) for kk in range(shnum if shoff else 0)]
    so = sh[shstrndx][4] if sh else 0
    return sh, (lambda x: data[so + x:data.index(b'\0', so + x)].decode())


def exec_ranges(data):
    """the executable PT_LOAD segments of an ELF64 (or ELF32) file: [(vaddr, file bytes)], and its type and entry"""
    if data[:4] != b'\x7fELF' or data[4] not in (1, 2): raise SystemExit('glift: not an ELF')
    etype, = struct.unpack_from('<H', data, 16)
    if is32(data):
        entry, phoff = struct.unpack_from('<II', data, 24)
        phentsize, phnum = struct.unpack_from('<HH', data, 42)
    else:
        entry, phoff = struct.unpack_from('<QQ', data, 24)
        phentsize, phnum = struct.unpack_from('<HH', data, 54)
    segs, loads = [], []
    for kk in range(phnum):
        o = phoff + kk * phentsize
        if is32(data):
            ptype, off, vaddr, _, filesz, memsz, flags, _ = struct.unpack_from('<IIIIIIII', data, o)
        else:
            ptype, flags, off, vaddr, _, filesz, memsz, _ = struct.unpack_from('<IIQQQQQQ', data, o)
        if ptype == 1:
            loads.append((vaddr, memsz))
            if flags & 1: segs.append((vaddr, data[off:off + filesz]))
    return segs, etype, entry, loads


def load_segments(data):
    """the program headers of an ELF32 or ELF64 file as (type, offset, vaddr, filesz, flags)"""
    if is32(data):
        phoff, = struct.unpack_from('<I', data, 28); phentsize, phnum = struct.unpack_from('<HH', data, 42)
        ph = [struct.unpack_from('<IIIIIIII', data, phoff + kk * phentsize) for kk in range(phnum)]
        return [(t, off, va, fs, fl) for t, off, va, _, fs, _, fl, _ in ph]
    phoff, = struct.unpack_from('<Q', data, 32); phentsize, phnum = struct.unpack_from('<HH', data, 54)
    ph = [struct.unpack_from('<IIQQQQQQ', data, phoff + kk * phentsize) for kk in range(phnum)]
    return [(t, off, va, fs, fl) for t, fl, off, va, _, fs, _, _ in ph]


def data_code_words(data):
    """every pointer-sized word of the file's data (its PT_LOAD segments that are not executable) whose value is the
    address of one of its executable segments (file addresses): what a GOT, an init array or a table of functions
    holds, and what a loaded pointer can reach"""
    w, fmt = (4, '<I') if is32(data) else (8, '<Q')
    ph = load_segments(data)
    code = [(va, va + fs) for t, off, va, fs, fl in ph if t == 1 and fl & 1]
    out = set()
    for t, off, va, fs, fl in ph:
        if t != 1 or fl & 1: continue
        for o in range(off + (-va % w), off + fs - w + 1, w):
            v, = struct.unpack_from(fmt, data, o)
            if any(x <= v < y for x, y in code): out.add(v)
    return out


# sections of linker-made stubs that a loaded pointer, not a decoded call, reaches: riscv64's .plt (PLT0 and one
# 16-byte stub per import, entered through a GOT slot), ppc64's .glink (lazy-binding stubs the .plt slots point at
# until ld.so resolves them), MIPS's .MIPS.stubs and the x86-style .iplt/.plt.sec
STUB_SECTIONS = ('.plt', '.glink', '.iplt', '.plt.sec', '.MIPS.stubs')


def stub_starts(data, step=4):
    """every step-aligned address in the executable stub sections (file addresses): each is a place a slot in the GOT
    or the PLT may hold, so each is a region start"""
    try:
        sh, name = shdrs(data)
        return {s[3] + o for s in sh if s[1] == 1 and s[2] & 4 and name(s[0]) in STUB_SECTIONS for o in range(0, s[5], step)}
    except (struct.error, IndexError, ValueError):
        return set()


def fde_starts(data):
    """the start of every function the .eh_frame section describes (file addresses), for region starts and for a
    decoder that must not run on from one function into the next across padding"""
    try:
        sh, name = shdrs(data)
        eh = next((s for s in sh if name(s[0]) == '.eh_frame'), None)
    except (struct.error, IndexError, ValueError):
        return set()
    if not eh: return set()
    base, off, size = eh[3], eh[4], eh[5]
    out, o, cies = set(), 0, {}
    b = data[off:off + size]

    def uleb(p):
        v = s = 0
        while True:
            c = b[p]; p += 1; v |= (c & 0x7f) << s; s += 7
            if not c & 0x80: return v, p

    def ptr(p, enc):
        fmt = enc & 0x0f
        if fmt == 0x0b: v = struct.unpack_from('<i', b, p)[0]; n = 4
        elif fmt == 0x03: v = struct.unpack_from('<I', b, p)[0]; n = 4
        elif fmt == 0x00 and is32(data): v = struct.unpack_from('<I', b, p)[0]; n = 4      # absptr: the address size
        elif fmt in (0x00, 0x04, 0x0c): v = struct.unpack_from('<Q', b, p)[0]; n = 8
        else: return None, p
        if enc & 0x70 == 0x10: v += base + p
        return v & M64, p + n
    while o + 4 <= len(b):
        ln, = struct.unpack_from('<I', b, o)
        if ln == 0: break
        if ln == 0xffffffff: break
        cid, = struct.unpack_from('<I', b, o + 4)
        body = o + 8
        try:
            if cid == 0:
                ver = b[body]; p = body + 1
                aug = b[p:b.index(b'\0', p)].decode(errors='replace'); p += len(aug) + 1
                _, p = uleb(p); _, p = uleb(p)              # code and data alignment (data: sleb, same length)
                if ver == 1: p += 1
                else: _, p = uleb(p)
                enc = 0
                if aug.startswith('z'):
                    _, p = uleb(p)
                    for ch in aug[1:]:
                        if ch == 'R': enc = b[p]; p += 1
                        elif ch == 'P': pe = b[p]; p += 1; _, p = ptr(p, pe)
                        elif ch == 'L': p += 1
                cies[o] = enc
            else:
                cie = o + 4 - cid
                enc = cies.get(cie, 0x1b)
                v, _ = ptr(body, enc)
                if v: out.add(v)
        except (IndexError, ValueError, struct.error):
            pass
        o += 4 + ln
    return out


def symbol_starts(data):
    """function symbols of the file (.symtab and .dynsym), file addresses"""
    out = set()
    try:
        sh, _ = shdrs(data)
        for s in sh:
            if s[1] not in (2, 11): continue
            off, size, ent = s[4], s[5], s[9] or (16 if is32(data) else 24)
            for kk in range(size // ent):
                if is32(data): nm, val, sz, info, other, shn = struct.unpack_from('<IIIBBH', data, off + kk * ent)
                else: nm, info, other, shn, val, sz = struct.unpack_from('<IBBHQQ', data, off + kk * ent)
                if info & 0xf == 2 and shn and val: out.add((val, other))
    except (struct.error, IndexError):
        pass
    return out


def code_ranges(data):
    """the code of an ELF file: its executable sections (.init, .plt, .text, .fini...) when it has section headers,
    else its executable PT_LOAD segments. The segments also hold the ELF header, symbol tables and read-only data
    (on riscv64 and ppc64le the first PT_LOAD is both), which decoded as instructions would only be noise."""
    segs, _, _, _ = exec_ranges(data)
    try:
        out = []
        for nm, typ, flags, addr, off, size, *_ in shdrs(data)[0]:
            if typ == 1 and flags & 4 and flags & 2 and size: out.append((addr, data[off:off + size]))   # PROGBITS, EXECINSTR, ALLOC
        if out: return sorted(out)
    except (struct.error, IndexError, ValueError):
        pass
    return segs


def sweep(isa, data, bias, restarts=()):
    """(address, name, Insn) for the executable segments, decoded in order from each segment's start; decoding
    restarts at every address in restarts (function starts, branch targets) so a stretch of data or padding cannot carry
    a variable-length decode out of step past them. Addresses are the moved ones (file address + bias)."""
    out = []
    # a restart that is not on an instruction boundary (a data word holding an odd value that happens to point into
    # the code) would carry the decode out of step for the rest of the segment: only the ISA's alignment restarts
    al = getattr(isa, 'ALIGN', 1)
    for vaddr, b in code_ranges(data):
        rs = sorted(r - vaddr for r in restarts if vaddr <= r < vaddr + len(b) and r % al == 0)
        o, ri, n = 0, 0, len(b)
        while o < n:
            while ri < len(rs) and rs[ri] < o: ri += 1
            ins = isa.decode(b, o, vaddr + o + bias)
            if ins is None:
                out.append((vaddr + o + bias, DATA[0], Insn(vaddr + o + bias, isa.MIN, DATA[0], 'bad', why='not an instruction')))
                o += isa.MIN; continue
            if ri < len(rs) and o < rs[ri] < o + ins.size and getattr(isa, 'PAIRS', False) and ins.kind != 'bad':
                # a branch and its delay slot are one instruction: a start inside it (a data word that names the
                # slot) does not break the pair; the slot is also decoded on its own there, for a jump that lands on it
                out.append((ins.addr, ins.name, ins))
                while ri < len(rs) and rs[ri] < o + ins.size:
                    one = isa.decode(b, rs[ri], vaddr + rs[ri] + bias) if rs[ri] > o else None
                    if one is not None and one.size <= o + ins.size - rs[ri]: out.append((one.addr, one.name, one))
                    ri += 1
                o += ins.size; continue
            if ri < len(rs) and o < rs[ri] < o + ins.size:
                # the instruction would cover a known start: what precedes the start is padding or data
                out.append((vaddr + o + bias, DATA[0], Insn(vaddr + o + bias, rs[ri] - o, DATA[0], 'bad', why='not an instruction')))
                o = rs[ri]; continue
            out.append((ins.addr, ins.name, ins))
            o += ins.size
    return out
