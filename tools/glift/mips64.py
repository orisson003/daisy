"""mips64.py: mips64el (n64) Linux code -> LLVM IR over linux/mp_cpu.h (docs/LINUX.md 1c, tools/glift/core.py).

MIPS64 release 2, the level Debian's mips64el is built for: the integer set with HI/LO, the release 2 bit-field,
rotate and byte-swap instructions, unaligned loads and stores (lwl/lwr/ldl/ldr and the stores), ll/sc and lld/scd,
the FPU in 64-bit mode (FR=1: 32 64-bit registers) with FCSR's eight condition codes, and rdhwr for the thread
pointer. Every branch and jump has a delay slot: the slot's instruction is decoded with the branch as one Insn of
eight bytes, whose IR reads the branch's operands, runs the slot, then branches (a "likely" branch runs its slot only
when taken). A fault in the slot is reported at the branch, as the kernel reports it (EPC at the branch, BD set):
running the pair again from the branch is the same as running the slot again.

Floating point follows the MIPS rules where they differ from the host's: the default NaN is the legacy one
(0x7ff7ffffffffffff, 0x7fbfffff: Debian's mips64el uses the legacy NaN encoding), a conversion to an integer that is
invalid (NaN, out of range) gives the largest positive value, madd/msub/nmadd/nmsub round the product before the sum
(release 2 does not fuse them), and FCSR's rounding mode and flags are the host's (linux/mp_fp.c).

What leaves the program: syscall (v0 the number, a0-a5 the arguments; the result in v0 with a3 the error flag,
linux/la_rt.c) and rdhwr $29 (UserLocal, the thread pointer the program set with set_thread_area). Calls through a
register put the target in t9 ($25) first, and position-independent code computes $gp from it: nothing here depends on
that, it is the program's own."""
import struct

try:
    from . import core
except ImportError:
    import core

NAME, PFX, MIN = 'mips64el', 'mp', 4
OFF_R, OFF_PC, OFF_HI, OFF_LO, OFF_TP, OFF_FCSR, OFF_F, OFF_RES, CPU_SIZE = 0, 256, 264, 272, 280, 288, 296, 552, 576
REGS = {f'r{i}': (OFF_R + 8 * i, 'i64') for i in range(1, 32)}
REGS.update(hi=(OFF_HI, 'i64'), lo=(OFF_LO, 'i64'))
DATA = core.DATA
PAIRS = True       # a branch and its delay slot decode as one instruction (core.sweep keeps the pair)
ALIGN = 4          # every instruction is a word on a word boundary (core.sweep restarts only there)
HWCAP = 0          # AT_HWCAP on mips (MSA, ...): none of the optional units
HWCAP2 = 0
NAN_D, NAN_S = 0x7ff7ffffffffffff, 0x7fbfffff
FR = lambda n: OFF_F + 8 * n

DECL = [f'declare {t} @llvm.{n}.{s}({", ".join([t] * a)})' for n, a in (('sqrt', 1), ('rint', 1), ('trunc', 1), ('floor', 1),
        ('ceil', 1), ('roundeven', 1), ('fabs', 1)) for t, s in (('double', 'f64'), ('float', 'f32'))] + \
       [f'declare {t} @llvm.{n}.{t}({t}, i1)' for n in ('ctlz', 'cttz') for t in ('i64', 'i32')] + \
       [f'declare {t} @llvm.fshr.{t}({t}, {t}, {t})' for t in ('i64', 'i32')] + \
       [f'declare {i} @llvm.fptosi.sat.{i}.{f}({t})' for i in ('i64', 'i32') for t, f in (('double', 'f64'), ('float', 'f32'))] + \
       [f'declare {{ {t}, i1 }} @llvm.{o}.with.overflow.{t}({t}, {t})' for o in ('sadd', 'ssub') for t in ('i64', 'i32')] + \
       ['declare i64 @mp_fcsr(ptr, i32, i64)', 'declare i64 @mp_unaligned(i32, i64, i64)', 'declare i64 @la_cntvct()']


def sx(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


def I(addr, name, kind='seq', size=4, **f):
    return core.Insn(addr, size, name, kind, **f)


# ---------------------------------------------------------------- decode
SPECIAL = {0: 'sll', 2: 'srl', 3: 'sra', 4: 'sllv', 6: 'srlv', 7: 'srav', 10: 'movz', 11: 'movn', 15: 'sync', 16: 'mfhi',
           17: 'mthi', 18: 'mflo', 19: 'mtlo', 20: 'dsllv', 22: 'dsrlv', 23: 'dsrav', 24: 'mult', 25: 'multu', 26: 'div',
           27: 'divu', 28: 'dmult', 29: 'dmultu', 30: 'ddiv', 31: 'ddivu', 32: 'add', 33: 'addu', 34: 'sub', 35: 'subu',
           36: 'and', 37: 'or', 38: 'xor', 39: 'nor', 42: 'slt', 43: 'sltu', 44: 'dadd', 45: 'daddu', 46: 'dsub', 47: 'dsubu',
           56: 'dsll', 58: 'dsrl', 59: 'dsra', 60: 'dsll32', 62: 'dsrl32', 63: 'dsra32'}
TRAPS = {48: 'tge', 49: 'tgeu', 50: 'tlt', 51: 'tltu', 52: 'teq', 54: 'tne'}
LOADS = {32: ('lb', 'i8', 1), 33: ('lh', 'i16', 1), 35: ('lw', 'i32', 1), 36: ('lbu', 'i8', 0), 37: ('lhu', 'i16', 0),
         39: ('lwu', 'i32', 0), 55: ('ld', 'i64', 1)}
STORES = {40: ('sb', 'i8'), 41: ('sh', 'i16'), 43: ('sw', 'i32'), 63: ('sd', 'i64')}
UNAL = {34: 'lwl', 38: 'lwr', 26: 'ldl', 27: 'ldr', 42: 'swl', 46: 'swr', 44: 'sdl', 45: 'sdr'}
IMM = {8: 'addi', 9: 'addiu', 10: 'slti', 11: 'sltiu', 12: 'andi', 13: 'ori', 14: 'xori', 15: 'lui', 24: 'daddi', 25: 'daddiu'}
FFUN = {0: 'add', 1: 'sub', 2: 'mul', 3: 'div', 4: 'sqrt', 5: 'abs', 6: 'mov', 7: 'neg', 8: 'round.l', 9: 'trunc.l',
        10: 'ceil.l', 11: 'floor.l', 12: 'round.w', 13: 'trunc.w', 14: 'ceil.w', 15: 'floor.w', 18: 'movz', 19: 'movn',
        21: 'recip', 22: 'rsqrt', 32: 'cvt.s', 33: 'cvt.d', 36: 'cvt.w', 37: 'cvt.l'}


def decode(b, o, addr):
    if o + 4 > len(b): return None
    w, = struct.unpack_from('<I', b, o)
    ins = decode32(w, addr)
    if ins is None or not ins.f.get('delay'): return ins
    # a branch or jump: its delay slot is the next word, decoded with it
    if o + 8 > len(b): return None
    ds = decode32(struct.unpack_from('<I', b, o + 4)[0], addr + 4)
    if ds is None or ds.f.get('delay') or ds.kind != 'seq':
        return I(addr, ins.name, 'bad', size=8, why=f'mips64el {ins.name} with {"a branch" if ds and ds.f.get("delay") else "no instruction"} in its delay slot')
    ins.size = 8; ins.f['ds'] = ds; ins.mem = ds.mem
    return ins


def decode32(w, addr):
    op = w >> 26
    rs, rt, rd, sa, fn = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63
    imm = sx(w & 0xffff, 16)
    br = lambda: (addr + 4 + (imm << 2)) & core.M64
    if op == 0:
        if fn == 8: return I(addr, 'jr', 'ret' if rs == 31 else 'ijump', rs=rs, delay=1)
        if fn == 9: return I(addr, 'jalr', 'icall', rs=rs, rd=rd, delay=1)
        if fn == 12: return I(addr, 'syscall', 'sys')
        if fn == 13: return I(addr, 'break', 'trap', code=(w >> 16) & 0x3ff)
        if fn in TRAPS: return I(addr, TRAPS[fn], 'ctrap', rs=rs, rt=rt, code=(w >> 6) & 0x3ff)
        if fn == 1: return I(addr, 'movt' if rt & 1 else 'movf', rd=rd, rs=rs, cc=rt >> 2)
        n = SPECIAL.get(fn)
        if n is None: return None
        if n == 'srl' and rs == 1: n = 'rotr'
        if n == 'srlv' and sa == 1: n = 'rotrv'
        if n == 'dsrl' and rs == 1: n = 'drotr'
        if n == 'dsrl32' and rs == 1: n = 'drotr32'
        if n == 'dsrlv' and sa == 1: n = 'drotrv'
        return I(addr, n, rs=rs, rt=rt, rd=rd, sa=sa)
    if op == 1:
        if rt in (0, 1, 2, 3):
            n = ('bltz', 'bgez', 'bltzl', 'bgezl')[rt]
            return I(addr, n, 'cond', target=br(), rs=rs, likely=rt >= 2, delay=1)
        if rt in (16, 17, 18, 19):
            n = ('bltzal', 'bgezal', 'bltzall', 'bgezall')[rt - 16]
            if rt == 17 and rs == 0: return I(addr, 'bal', 'call', target=br(), delay=1)
            return I(addr, n, 'ccall', target=br(), rs=rs, likely=rt >= 18, delay=1)
        if rt in (8, 9, 10, 11, 12, 14):
            return I(addr, {8: 'tgei', 9: 'tgeiu', 10: 'tlti', 11: 'tltiu', 12: 'teqi', 14: 'tnei'}[rt], 'ctrap', rs=rs, imm=imm, code=0)
        if rt == 31: return I(addr, 'synci')
        return None
    if op in (2, 3):
        # the 256 MB region of the delay slot, at the file's own addresses (the image moved by _BIAS)
        o = (addr - _BIAS) & core.M64
        t = ((((o + 4) & ~0x0fffffff) | ((w & 0x03ffffff) << 2)) + _BIAS) & core.M64
        return I(addr, 'j' if op == 2 else 'jal', 'jump' if op == 2 else 'call', target=t, delay=1)
    if op in (4, 5, 20, 21):
        n = {4: 'beq', 5: 'bne', 20: 'beql', 21: 'bnel'}[op]
        if op == 4 and rs == 0 and rt == 0: return I(addr, 'b', 'jump', target=br(), delay=1)
        return I(addr, n, 'cond', target=br(), rs=rs, rt=rt, likely=op >= 20, delay=1)
    if op in (6, 7, 22, 23):
        if rt: return None
        n = {6: 'blez', 7: 'bgtz', 22: 'blezl', 23: 'bgtzl'}[op]
        return I(addr, n, 'cond', target=br(), rs=rs, likely=op >= 20, delay=1)
    if op in IMM: return I(addr, IMM[op], rs=rs, rt=rt, imm=imm, uimm=w & 0xffff)
    if op in LOADS: return I(addr, LOADS[op][0], mem=True, rs=rs, rt=rt, imm=imm)
    if op in STORES: return I(addr, STORES[op][0], mem=True, rs=rs, rt=rt, imm=imm)
    if op in UNAL: return I(addr, UNAL[op], mem=True, rs=rs, rt=rt, imm=imm)
    if op in (48, 52): return I(addr, 'll' if op == 48 else 'lld', mem=True, rs=rs, rt=rt, imm=imm)
    if op in (56, 60): return I(addr, 'sc' if op == 56 else 'scd', mem=True, rs=rs, rt=rt, imm=imm)
    if op in (49, 53): return I(addr, 'lwc1' if op == 49 else 'ldc1', mem=True, rs=rs, ft=rt, imm=imm)
    if op in (57, 61): return I(addr, 'swc1' if op == 57 else 'sdc1', mem=True, rs=rs, ft=rt, imm=imm)
    if op in (47, 51): return I(addr, 'cache' if op == 47 else 'pref')
    if op == 28:
        n = {0: 'madd', 1: 'maddu', 2: 'mul', 4: 'msub', 5: 'msubu', 32: 'clz', 33: 'clo', 36: 'dclz', 37: 'dclo'}.get(fn)
        return I(addr, n, rs=rs, rt=rt, rd=rd) if n else None
    if op == 31:
        if fn in (0, 1, 2, 3): return I(addr, ('ext', 'dextm', 'dextu', 'dext')[fn], rs=rs, rt=rt, msbd=rd, lsb=sa)
        if fn in (4, 5, 6, 7): return I(addr, ('ins', 'dinsm', 'dinsu', 'dins')[fn - 4], rs=rs, rt=rt, msb=rd, lsb=sa)
        if fn == 32 and sa in (2, 16, 24): return I(addr, {2: 'wsbh', 16: 'seb', 24: 'seh'}[sa], rt=rt, rd=rd)
        if fn == 36 and sa in (2, 5): return I(addr, {2: 'dsbh', 5: 'dshd'}[sa], rt=rt, rd=rd)
        if fn == 59: return I(addr, 'rdhwr', rt=rt, hw=rd)
        return None
    if op == 17: return decode_cop1(w, addr, rs, rt, rd, sa, fn, imm)
    if op == 19:
        base, idx, fs, fd = rs, rt, rd, sa
        if fn in (0, 1, 5): return I(addr, {0: 'lwxc1', 1: 'ldxc1', 5: 'luxc1'}[fn], mem=True, rs=base, ri=idx, ft=fd)
        if fn in (8, 9, 13): return I(addr, {8: 'swxc1', 9: 'sdxc1', 13: 'suxc1'}[fn], mem=True, rs=base, ri=idx, ft=fs)
        if fn == 15: return I(addr, 'prefx')
        if fn >> 3 in (4, 5, 6, 7) and fn & 7 in (0, 1):
            n = ('madd', 'msub', 'nmadd', 'nmsub')[(fn >> 3) - 4] + ('.s', '.d')[fn & 1]
            return I(addr, n, fr=rs, ft=rt, fs=rd, fd=sa, d=fn & 1)
        return None
    return None


def decode_cop1(w, addr, fmt, ft, fs, fd, fn, imm):
    if fmt in (0, 1, 2, 3, 4, 5, 6, 7):
        return I(addr, ('mfc1', 'dmfc1', 'cfc1', 'mfhc1', 'mtc1', 'dmtc1', 'ctc1', 'mthc1')[fmt], rt=ft, fs=fs)
    if fmt == 8:
        tf, likely, cc = ft & 1, (ft >> 1) & 1, ft >> 2
        return I(addr, 'bc1' + ('t' if tf else 'f') + ('l' if likely else ''), 'cond', target=(addr + 4 + (imm << 2)) & core.M64,
                 tf=tf, cc=cc, likely=bool(likely), delay=1)
    if fmt in (16, 17):
        sfx = '.s' if fmt == 16 else '.d'
        if fn >= 48: return I(addr, 'c.' + str(fn & 15) + sfx, ft=ft, fs=fs, cc=fd >> 2, cond=fn & 15, d=fmt == 17)
        if fn == 17: return I(addr, ('movt' if ft & 1 else 'movf') + sfx, fs=fs, fd=fd, cc=ft >> 2, tf=ft & 1, d=fmt == 17)
        n = FFUN.get(fn)
        if n is None or (n == 'cvt.s' and fmt == 16) or (n == 'cvt.d' and fmt == 17): return None
        return I(addr, n + sfx, ft=ft, fs=fs, fd=fd, d=fmt == 17, src=fmt)
    if fmt in (20, 21) and fn in (32, 33):
        return I(addr, ('cvt.s', 'cvt.d')[fn - 32] + ('.w' if fmt == 20 else '.l'), fs=fs, fd=fd, src=fmt, d=fn == 33)
    return None


# ---------------------------------------------------------------- semantics
def R(c, r): return '0' if r == 0 else c.g(f'r{r}')


def W(c, r, v):
    if r: c.s(f'r{r}', v)


def s32(c, v):
    """the low 32 bits sign-extended (every 32-bit operation's result on MIPS64)"""
    return c.sext('i32', c.trunc(v, 'i32'))


SEM = {}


def sem(*names):
    def d(fn):
        for x in names: SEM[x] = fn
        return fn
    return d


def look(n):
    return SEM.get(n) or SEM.get(n.rsplit('.', 1)[0] + '.*') or SEM.get(n.split('.')[0] + '.*')


def emit(c, ins):
    if ins.f.get('delay'): return branch(c, ins)
    h = look(ins.name)
    if h is None: raise core.Unlifted(f'mips64el {ins.name} has no semantics here')
    return h(c, ins, ins.f)


def run_slot(c, ins):
    ds = ins.f['ds']
    h = look(ds.name)
    if h is None: raise core.Unlifted(f'mips64el {ds.name} (in a delay slot) has no semantics here')
    h(c, ds, ds.f)


BRP = {'bltz': 'slt', 'bltzl': 'slt', 'bltzal': 'slt', 'bltzall': 'slt', 'bgez': 'sge', 'bgezl': 'sge', 'bgezal': 'sge',
       'bgezall': 'sge', 'blez': 'sle', 'blezl': 'sle', 'bgtz': 'sgt', 'bgtzl': 'sgt'}


def branch(c, ins):
    """the branch's own operands first, then the delay slot (only when taken, for a likely branch), then the transfer"""
    f, n = ins.f, ins.name
    # the return address: in window mode (o32) a 32-bit value, kept sign-extended like every other (a MIPS64 processor
    # writes ra so in 32-bit code); zero-extended, ld.so's lazy resolver found no map for a stub above 2 GB (0xe0...)
    link = core.k(((ins.addr + 8) & 0xffffffff ^ 0x80000000) - 0x80000000 if core.WINDOW else ins.addr + 8)
    cnd = tgt = None
    if n in ('jr', 'jalr'):
        tgt = R(c, f['rs'])
        if n == 'jalr': W(c, f['rd'], link)
    elif n in ('j', 'jal', 'b', 'bal'):
        if n in ('jal', 'bal'): W(c, 31, link)
    else:
        if n.startswith('bc1'):
            fc = c.trunc(c.call('i64', 'mp_fcsr', ['ptr %cpu', 'i32 0', 'i64 0']), 'i32')
            bit = 23 if f['cc'] == 0 else 24 + f['cc']
            b = c.trunc(c.v(f'lshr i32 {fc}, {bit}'), 'i1', 'i32')
            cnd = b if f['tf'] else c.v(f'xor i1 {b}, true')
        elif n.startswith(('beq', 'bne')):
            cnd = c.v(f'icmp {"eq" if n.startswith("beq") else "ne"} i64 {R(c, f["rs"])}, {R(c, f["rt"])}')
        else:
            p = BRP[n]
            cnd = c.v(f'icmp {p} i64 {R(c, f["rs"])}, 0')
            if n in ('bltzal', 'bgezal', 'bltzall', 'bgezall'): W(c, 31, link)
    if f.get('likely'):
        doit, join = c.label('D'), c.label('J')
        c.e(f'br i1 {cnd}, label %{doit}, label %{join}')
        c.buf.append(f'{doit}:')
        run_slot(c, ins)
        c.e(f'br label %{join}')
        c.buf.append(f'{join}:')
    else:
        run_slot(c, ins)
    if ins.kind in ('ret', 'ijump', 'icall'): return tgt
    return cnd


@sem('sll', 'srl', 'sra', 'rotr')
def _shift32(c, ins, f):
    v = c.trunc(R(c, f['rt']), 'i32')
    n = ins.name
    if n == 'rotr': r = c.v(f'call i32 @llvm.fshr.i32(i32 {v}, i32 {v}, i32 {f["sa"]})')
    else: r = c.v(f'{ {"sll": "shl", "srl": "lshr", "sra": "ashr"}[n]} i32 {v}, {f["sa"]}')
    W(c, f['rd'], c.sext('i32', r))


@sem('sllv', 'srlv', 'srav', 'rotrv')
def _shiftv32(c, ins, f):
    v = c.trunc(R(c, f['rt']), 'i32'); s = c.v(f'and i32 {c.trunc(R(c, f["rs"]), "i32")}, 31')
    n = ins.name
    if n == 'rotrv': r = c.v(f'call i32 @llvm.fshr.i32(i32 {v}, i32 {v}, i32 {s})')
    else: r = c.v(f'{ {"sllv": "shl", "srlv": "lshr", "srav": "ashr"}[n]} i32 {v}, {s}')
    W(c, f['rd'], c.sext('i32', r))


@sem('dsll', 'dsrl', 'dsra', 'dsll32', 'dsrl32', 'dsra32', 'drotr', 'drotr32')
def _dshift(c, ins, f):
    v = R(c, f['rt']); n = ins.name
    amt = f['sa'] + (32 if n.endswith('32') else 0)
    base = n[:-2] if n.endswith('32') else n
    if base == 'drotr': r = c.v(f'call i64 @llvm.fshr.i64(i64 {v}, i64 {v}, i64 {amt})')
    else: r = c.v(f'{ {"dsll": "shl", "dsrl": "lshr", "dsra": "ashr"}[base]} i64 {v}, {amt}')
    W(c, f['rd'], r)


@sem('dsllv', 'dsrlv', 'dsrav', 'drotrv')
def _dshiftv(c, ins, f):
    v = R(c, f['rt']); s = c.v(f'and i64 {R(c, f["rs"])}, 63'); n = ins.name
    if n == 'drotrv': r = c.v(f'call i64 @llvm.fshr.i64(i64 {v}, i64 {v}, i64 {s})')
    else: r = c.v(f'{ {"dsllv": "shl", "dsrlv": "lshr", "dsrav": "ashr"}[n]} i64 {v}, {s}')
    W(c, f['rd'], r)


@sem('movz', 'movn')
def _movz(c, ins, f):
    z = c.v(f'icmp {"eq" if ins.name == "movz" else "ne"} i64 {R(c, f["rt"])}, 0')
    W(c, f['rd'], c.sel(z, 'i64', R(c, f['rs']), R(c, f['rd'])))


@sem('mfhi', 'mflo')
def _mfhi(c, ins, f): W(c, f['rd'], c.g('hi' if ins.name == 'mfhi' else 'lo'))


@sem('mthi', 'mtlo')
def _mthi(c, ins, f): c.s('hi' if ins.name == 'mthi' else 'lo', R(c, f['rs']))


@sem('mult', 'multu', 'madd', 'maddu', 'msub', 'msubu')
def _mult(c, ins, f):
    n = ins.name; e = 'zext' if n.endswith('u') else 'sext'
    a = c.v(f'{e} i32 {c.trunc(R(c, f["rs"]), "i32")} to i64'); b = c.v(f'{e} i32 {c.trunc(R(c, f["rt"]), "i32")} to i64')
    p = c.v(f'mul i64 {a}, {b}')
    if n.startswith(('madd', 'msub')):
        acc = c.v(f'or i64 {c.v(f"shl i64 {c.g("hi")}, 32")}, {c.zext("i32", c.trunc(c.g("lo"), "i32"))}')
        p = c.v(f'{"add" if n.startswith("madd") else "sub"} i64 {acc}, {p}')
    c.s('lo', s32(c, p)); c.s('hi', s32(c, c.v(f'lshr i64 {p}, 32')))


@sem('dmult', 'dmultu')
def _dmult(c, ins, f):
    e = 'zext' if ins.name.endswith('u') else 'sext'
    p = c.v(f'mul i128 {c.v(f"{e} i64 {R(c, f["rs"])} to i128")}, {c.v(f"{e} i64 {R(c, f["rt"])} to i128")}')
    c.s('lo', c.trunc(p, 'i64', 'i128')); c.s('hi', c.trunc(c.v(f'lshr i128 {p}, 64'), 'i64', 'i128'))


@sem('div', 'divu', 'ddiv', 'ddivu')
def _div(c, ins, f):
    """the quotient in LO, the remainder in HI; by zero (unpredictable on MIPS: compilers put a teq before) and the
    overflowing MIN / -1 never reach the host's divide"""
    n = ins.name; w = not n.startswith('dd'); sg = not n.endswith('u'); ty = 'i32' if w else 'i64'
    a, b = R(c, f['rs']), R(c, f['rt'])
    if w: a, b = c.trunc(a, 'i32'), c.trunc(b, 'i32')
    z = c.v(f'icmp eq {ty} {b}, 0'); bad = z
    if sg:
        mn = str(-(1 << 31)) if w else core.k(1 << 63)
        bad = c.v(f'or i1 {z}, {c.v(f"and i1 {c.v(f"icmp eq {ty} {a}, {mn}")}, {c.v(f"icmp eq {ty} {b}, -1")}")}')
    bb = c.sel(bad, ty, '1', b)
    q = c.sel(bad, ty, a, c.v(f'{"sdiv" if sg else "udiv"} {ty} {a}, {bb}'))
    r = c.sel(bad, ty, '0', c.v(f'{"srem" if sg else "urem"} {ty} {a}, {bb}'))
    c.s('lo', c.sext('i32', q) if w else q); c.s('hi', c.sext('i32', r) if w else r)


@sem('mul')
def _mul(c, ins, f):
    W(c, f['rd'], s32(c, c.v(f'mul i64 {R(c, f["rs"])}, {R(c, f["rt"])}')))


@sem('add', 'addu', 'sub', 'subu', 'dadd', 'daddu', 'dsub', 'dsubu')
def _addsub(c, ins, f):
    n = ins.name; d = n.startswith('d'); op = 'add' if 'add' in n else 'sub'
    a, b = R(c, f['rs']), R(c, f['rt'])
    r = c.v(f'{op} i64 {a}, {b}')
    v = r if d else s32(c, r)
    if not n.endswith('u'):
        # the trapping forms: an overflowing result is not written (the trap is SIGFPE at the instruction)
        ty = 'i64' if d else 'i32'
        x, y = (a, b) if d else (c.trunc(a, 'i32'), c.trunc(b, 'i32'))
        ov = c.v(f'extractvalue {{ {ty}, i1 }} {c.v(f"call {{ {ty}, i1 }} @llvm.s{op}.with.overflow.{ty}({ty} {x}, {ty} {y})")}, 1')
        W(c, f['rd'], c.sel(ov, 'i64', R(c, f['rd']), v))
        raise_on(c, ins, ov)
        return
    W(c, f['rd'], v)


def raise_on(c, ins, cond):
    """an integer overflow trap inside a straight-line instruction: a call that does not return when cond holds"""
    yes, no = c.label('O'), c.label('N')
    c.e(f'br i1 {cond}, label %{yes}, label %{no}')
    c.buf.append(f'{yes}:')
    c.e(f'call void @la_trap(ptr %cpu, i64 {core.k(ins.addr)}, i32 8)')
    c.e('unreachable')
    c.buf.append(f'{no}:')


@sem('and', 'or', 'xor', 'nor', 'slt', 'sltu')
def _logic(c, ins, f):
    a, b = R(c, f['rs']), R(c, f['rt']); n = ins.name
    if n in ('slt', 'sltu'): v = c.zext('i1', c.v(f'icmp {"slt" if n == "slt" else "ult"} i64 {a}, {b}'))
    else:
        v = c.v(f'{"or" if n == "nor" else n} i64 {a}, {b}')
        if n == 'nor': v = c.v(f'xor i64 {v}, -1')
    W(c, f['rd'], v)


@sem('addi', 'addiu', 'daddi', 'daddiu', 'slti', 'sltiu', 'andi', 'ori', 'xori', 'lui')
def _imm(c, ins, f):
    n = ins.name; a = R(c, f['rs'])
    if n == 'lui':
        W(c, f['rt'], core.k(sx(f['uimm'] << 16, 32))); return
    if n in ('andi', 'ori', 'xori'): W(c, f['rt'], c.v(f'{n[:-1]} i64 {a}, {f["uimm"]}')); return
    if n == 'slti': W(c, f['rt'], c.zext('i1', c.v(f'icmp slt i64 {a}, {f["imm"]}'))); return
    if n == 'sltiu': W(c, f['rt'], c.zext('i1', c.v(f'icmp ult i64 {a}, {core.k(f["imm"])}'))); return
    d = n.startswith('d')
    r = c.v(f'add i64 {a}, {f["imm"]}')
    v = r if d else s32(c, r)
    if n in ('addi', 'daddi'):
        ty = 'i64' if d else 'i32'; x = a if d else c.trunc(a, 'i32')
        ov = c.v(f'extractvalue {{ {ty}, i1 }} {c.v(f"call {{ {ty}, i1 }} @llvm.sadd.with.overflow.{ty}({ty} {x}, {ty} {f["imm"]})")}, 1')
        W(c, f['rt'], c.sel(ov, 'i64', R(c, f['rt']), v)); raise_on(c, ins, ov); return
    W(c, f['rt'], v)


def ea(c, f):
    if 'ri' in f: return c.v(f'add i64 {R(c, f["rs"])}, {R(c, f["ri"])}')
    return c.v(f'add i64 {R(c, f["rs"])}, {f["imm"]}')


@sem(*[v[0] for v in LOADS.values()])
def _load(c, ins, f):
    ty, sg = {v[0]: (v[1], v[2]) for v in LOADS.values()}[ins.name]
    v = c.ld(ty, ea(c, f))
    W(c, f['rt'], v if ty == 'i64' else c.v(f'{"sext" if sg else "zext"} {ty} {v} to i64'))


@sem(*[v[0] for v in STORES.values()])
def _store(c, ins, f):
    ty = {v[0]: v[1] for v in STORES.values()}[ins.name]
    v = R(c, f['rt'])
    c.st(ty, ea(c, f), v if ty == 'i64' else c.trunc(v, ty))


@sem(*UNAL.values())
def _unal(c, ins, f):
    """lwl/lwr/ldl/ldr and the stores, little-endian: linux/mp_fp.c merges the bytes (a load) or writes the bytes the
    instruction names (a store) at their address"""
    code = {'lwl': 0, 'lwr': 1, 'ldl': 2, 'ldr': 3, 'swl': 4, 'swr': 5, 'sdl': 6, 'sdr': 7}[ins.name]
    r = c.call('i64', 'mp_unaligned', [f'i32 {code}', f'i64 {ea(c, f)}', f'i64 {R(c, f["rt"])}'])
    if code < 4: W(c, f['rt'], r)


@sem('ll', 'lld')
def _ll(c, ins, f):
    a = ea(c, f); ty = 'i32' if ins.name == 'll' else 'i64'
    v = c.v(f'load atomic {ty}, ptr {c.ptr(a)} seq_cst, align {4 if ty == "i32" else 8}')
    v64 = v if ty == 'i64' else c.sext('i32', v)
    c.cs('i64', OFF_RES, a); c.cs('i64', OFF_RES + 8, v64); c.cs('i64', OFF_RES + 16, '4' if ty == 'i32' else '8')
    W(c, f['rt'], v64)


@sem('sc', 'scd')
def _sc(c, ins, f):
    """the reservation is the address, size and value ll read: sc succeeds (rt = 1) when memory still holds that value"""
    a = ea(c, f); ty = 'i32' if ins.name == 'sc' else 'i64'; al = 4 if ty == 'i32' else 8
    ra, rv, rl = c.cl('i64', OFF_RES), c.cl('i64', OFF_RES + 8), c.cl('i64', OFF_RES + 16)
    same = c.v(f'and i1 {c.v(f"icmp eq i64 {ra}, {a}")}, {c.v(f"icmp eq i64 {rl}, {al}")}')
    doit, skip, done = c.label('D'), c.label('K'), c.label('J')
    c.e(f'br i1 {same}, label %{doit}, label %{skip}')
    c.buf.append(f'{doit}:')
    nv = R(c, f['rt'])
    old = rv if ty == 'i64' else c.trunc(rv, ty)
    new = nv if ty == 'i64' else c.trunc(nv, ty)
    ok = c.v(f'extractvalue {{ {ty}, i1 }} {c.v(f"cmpxchg ptr {c.ptr(a)}, {ty} {old}, {ty} {new} seq_cst seq_cst, align {al}")}, 1')
    c.e(f'br label %{done}')
    c.buf.append(f'{skip}:')
    c.e(f'br label %{done}')
    c.buf.append(f'{done}:')
    r = c.v(f'phi i1 [ {ok}, %{doit} ], [ false, %{skip} ]')
    c.cs('i64', OFF_RES, '-1')
    W(c, f['rt'], c.zext('i1', r))


@sem('sync')
def _sync(c, ins, f): c.e('fence seq_cst')


@sem('synci', 'cache', 'pref', 'prefx')
def _nop(c, ins, f): pass


@sem('syscall')
def _syscall(c, ins, f): return None


@sem('break')
def _break(c, ins, f):
    return 8 if f['code'] in (6, 7) else 5         # the kernel's BRK_OVERFLOW and BRK_DIVZERO are SIGFPE


@sem('tge', 'tgeu', 'tlt', 'tltu', 'teq', 'tne', 'tgei', 'tgeiu', 'tlti', 'tltiu', 'teqi', 'tnei')
def _trap(c, ins, f):
    a = R(c, f['rs']); b = R(c, f['rt']) if 'rt' in f else core.k(f['imm'])
    p = {'tge': 'sge', 'tgeu': 'uge', 'tlt': 'slt', 'tltu': 'ult', 'teq': 'eq', 'tne': 'ne', 'tgei': 'sge', 'tgeiu': 'uge',
         'tlti': 'slt', 'tltiu': 'ult', 'teqi': 'eq', 'tnei': 'ne'}[ins.name]
    return c.v(f'icmp {p} i64 {a}, {b}'), (8 if f['code'] in (6, 7) else 5)


@sem('clz', 'clo', 'dclz', 'dclo')
def _clz(c, ins, f):
    n = ins.name; a = R(c, f['rs'])
    if n in ('clz', 'clo'):
        x = c.trunc(a, 'i32')
        if n == 'clo': x = c.v(f'xor i32 {x}, -1')
        v = c.zext('i32', c.v(f'call i32 @llvm.ctlz.i32(i32 {x}, i1 false)'))
    else:
        x = a if n == 'dclz' else c.v(f'xor i64 {a}, -1')
        v = c.v(f'call i64 @llvm.ctlz.i64(i64 {x}, i1 false)')
    W(c, f['rd'], v)


@sem('ext', 'dext', 'dextm', 'dextu')
def _ext(c, ins, f):
    n = ins.name; pos = f['lsb'] + (32 if n == 'dextu' else 0)
    size = f['msbd'] + 1 + (32 if n == 'dextm' else 0)
    v = c.v(f'and i64 {c.v(f"lshr i64 {R(c, f["rs"])}, {pos}")}, {core.k((1 << size) - 1)}')
    W(c, f['rt'], s32(c, v) if n == 'ext' else v)


@sem('ins', 'dins', 'dinsm', 'dinsu')
def _ins(c, ins, f):
    n = ins.name; pos = f['lsb'] + (32 if n == 'dinsu' else 0)
    msb = f['msb'] + (32 if n in ('dinsm', 'dinsu') else 0)
    size = msb - pos + 1
    if size <= 0: raise core.Unlifted(f'mips64el {n} with an empty field')
    m = ((1 << size) - 1) << pos
    v = c.v(f'or i64 {c.v(f"and i64 {R(c, f["rt"])}, {core.k(~m)}")}, {c.v(f"and i64 {c.v(f"shl i64 {R(c, f["rs"])}, {pos}")}, {core.k(m)}")}')
    W(c, f['rt'], s32(c, v) if n == 'ins' else v)


@sem('wsbh', 'seb', 'seh', 'dsbh', 'dshd')
def _bshfl(c, ins, f):
    n = ins.name; a = R(c, f['rt'])
    if n == 'seb': v = c.sext('i8', c.trunc(a, 'i8'))
    elif n == 'seh': v = c.sext('i16', c.trunc(a, 'i16'))
    elif n == 'wsbh':
        x = c.trunc(a, 'i32')
        y = c.v(f'or i32 {c.v(f"and i32 {c.v(f"shl i32 {x}, 8")}, -16711936")}, {c.v(f"and i32 {c.v(f"lshr i32 {x}, 8")}, 16711935")}')
        v = c.sext('i32', y)
    elif n == 'dsbh':
        v = c.v(f'or i64 {c.v(f"and i64 {c.v(f"shl i64 {a}, 8")}, {core.k(0xff00ff00ff00ff00)}")}, {c.v(f"and i64 {c.v(f"lshr i64 {a}, 8")}, {core.k(0x00ff00ff00ff00ff)}")}')
    else:
        v = c.v(f'call i64 @llvm.fshr.i64(i64 {a}, i64 {a}, i64 32)')
        v = c.v(f'or i64 {c.v(f"and i64 {c.v(f"shl i64 {v}, 16")}, {core.k(0xffff0000ffff0000)}")}, {c.v(f"and i64 {c.v(f"lshr i64 {v}, 16")}, {core.k(0x0000ffff0000ffff)}")}')
    W(c, f['rd'], v)


@sem('rdhwr')
def _rdhwr(c, ins, f):
    hw = f['hw']
    if hw == 29: v = c.cl('i64', OFF_TP)                 # UserLocal: the thread pointer
    elif hw == 2: v = c.call('i64', 'la_cntvct', [])     # the cycle counter
    elif hw == 3: v = '1'                                # its resolution
    elif hw == 0: v = '0'                                # the CPU number
    elif hw == 1: v = '32'                               # SYNCI_Step
    else: raise core.Unlifted(f'mips64el rdhwr ${hw}')
    W(c, f['rt'], v)


@sem('movf', 'movt')
def _movcf(c, ins, f):
    cc = fcc(c, f['cc'])
    t = cc if ins.name == 'movt' else c.v(f'xor i1 {cc}, true')
    W(c, f['rd'], c.sel(t, 'i64', R(c, f['rs']), R(c, f['rd'])))


# -- the FPU
def fcc(c, cc):
    fc = c.trunc(c.call('i64', 'mp_fcsr', ['ptr %cpu', 'i32 0', 'i64 0']), 'i32')
    return c.trunc(c.v(f'lshr i32 {fc}, {23 if cc == 0 else 24 + cc}'), 'i1', 'i32')


def fget(c, r, d):
    raw = c.cl('i64', FR(r))
    if d: return c.v(f'bitcast i64 {raw} to double')
    return c.v(f'bitcast i32 {c.trunc(raw, "i32")} to float')


def fset(c, r, v, d):
    if d: c.cs('double', FR(r), v)
    else: c.cs('i64', FR(r), c.zext('i32', c.v(f'bitcast float {v} to i32')))


def dnan(c, v, d):
    ty = 'double' if d else 'float'
    n = c.v(f'fcmp uno {ty} {v}, {v}')
    return c.sel(n, ty, c.v(f'bitcast {"i64" if d else "i32"} {NAN_D if d else NAN_S} to {ty}'), v)


@sem('lwc1', 'ldc1', 'lwxc1', 'ldxc1', 'luxc1')
def _fload(c, ins, f):
    a = ea(c, f)
    if ins.name == 'luxc1': a = c.v(f'and i64 {a}, -8')
    if ins.name in ('ldc1', 'ldxc1', 'luxc1'): c.cs('i64', FR(f['ft']), c.ld('i64', a))
    else: c.cs('i64', FR(f['ft']), c.zext('i32', c.ld('i32', a)))


@sem('swc1', 'sdc1', 'swxc1', 'sdxc1', 'suxc1')
def _fstore(c, ins, f):
    a = ea(c, f)
    if ins.name == 'suxc1': a = c.v(f'and i64 {a}, -8')
    raw = c.cl('i64', FR(f['ft']))
    c.st('i64', a, raw) if ins.name in ('sdc1', 'sdxc1', 'suxc1') else c.st('i32', a, c.trunc(raw, 'i32'))


@sem('mfc1', 'dmfc1', 'mfhc1', 'mtc1', 'dmtc1', 'mthc1', 'cfc1', 'ctc1')
def _fmove(c, ins, f):
    n, fs, rt = ins.name, f['fs'], f['rt']
    raw = c.cl('i64', FR(fs)) if n in ('mfc1', 'dmfc1', 'mfhc1', 'mthc1', 'mtc1') else None
    if n == 'mfc1': W(c, rt, c.sext('i32', c.trunc(raw, 'i32')))
    elif n == 'dmfc1': W(c, rt, raw)
    elif n == 'mfhc1': W(c, rt, c.sext('i32', c.trunc(c.v(f'lshr i64 {raw}, 32'), 'i32')))
    elif n == 'mtc1': c.cs('i64', FR(fs), c.v(f'or i64 {c.v(f"and i64 {raw}, -4294967296")}, {c.zext("i32", c.trunc(R(c, rt), "i32"))}'))
    elif n == 'dmtc1': c.cs('i64', FR(fs), R(c, rt))
    elif n == 'mthc1': c.cs('i64', FR(fs), c.v(f'or i64 {c.v(f"and i64 {raw}, 4294967295")}, {c.v(f"shl i64 {R(c, rt)}, 32")}'))
    elif n == 'cfc1':
        # FCSR, or FIR (fs 0: 64-bit FPU with single, double, word and long formats)
        v = c.call('i64', 'mp_fcsr', ['ptr %cpu', 'i32 0', 'i64 0']) if fs == 31 else ('0' if fs != 0 else str(0x00730000))
        W(c, rt, c.sext('i32', c.trunc(v, 'i32')) if fs == 31 else v)
    else:
        if fs != 31: raise core.Unlifted(f'mips64el ctc1 to ${fs}')
        c.call('i64', 'mp_fcsr', ['ptr %cpu', 'i32 1', f'i64 {R(c, rt)}'])


@sem('add.*', 'sub.*', 'mul.*', 'div.*', 'sqrt.*', 'abs.*', 'mov.*', 'neg.*', 'recip.*', 'rsqrt.*')
def _farith(c, ins, f):
    d = f['d']; ty = 'double' if d else 'float'; n = ins.name.split('.')[0]
    a = fget(c, f['fs'], d)
    if n == 'mov': c.cs('i64', FR(f['fd']), c.cl('i64', FR(f['fs']))); return
    if n in ('abs', 'neg'):
        # sign operations on the bits (release 2's abs and neg of a NaN do not trap here)
        it = 'i64' if d else 'i32'; sb = core.k(1 << 63) if d else str(-(1 << 31))
        b = c.v(f'bitcast {ty} {a} to {it}')
        r = c.v(f'and {it} {b}, {c.v(f"xor {it} {sb}, -1")}') if n == 'abs' else c.v(f'xor {it} {b}, {sb}')
        fset(c, f['fd'], c.v(f'bitcast {it} {r} to {ty}'), d); return
    if n == 'sqrt': r = c.v(f'call {ty} @llvm.sqrt.{"f64" if d else "f32"}({ty} {a})')
    elif n == 'recip': r = c.v(f'fdiv {ty} 1.0, {a}')
    elif n == 'rsqrt': r = c.v(f'fdiv {ty} 1.0, {c.v(f"call {ty} @llvm.sqrt.{"f64" if d else "f32"}({ty} {a})")}')
    else: r = c.v(f'f{n} {ty} {a}, {fget(c, f["ft"], d)}')
    fset(c, f['fd'], dnan(c, r, d), d)


@sem('madd.*', 'msub.*', 'nmadd.*', 'nmsub.*')
def _fmadd(c, ins, f):
    """release 2: the product rounded, then the sum rounded (not fused)"""
    d = f['d']; ty = 'double' if d else 'float'; n = ins.name.split('.')[0]
    p = c.v(f'fmul {ty} {fget(c, f["fs"], d)}, {fget(c, f["ft"], d)}')
    r = c.v(f'{"fadd" if n in ("madd", "nmadd") else "fsub"} {ty} {p}, {fget(c, f["fr"], d)}')
    if n.startswith('n'): r = c.v(f'fneg {ty} {r}')
    fset(c, f['fd'], dnan(c, r, d), d)


@sem('c.*')
def _fcmp(c, ins, f):
    """c.cond.fmt: FCSR's condition code cc = (unordered and bit 0) or (equal and bit 1) or (less and bit 2)"""
    d = f['d']; ty = 'double' if d else 'float'; cond = f['cond']
    a, b = fget(c, f['fs'], d), fget(c, f['ft'], d)
    parts = []
    if cond & 1: parts.append(c.v(f'fcmp uno {ty} {a}, {b}'))
    if cond & 2: parts.append(c.v(f'fcmp oeq {ty} {a}, {b}'))
    if cond & 4: parts.append(c.v(f'fcmp olt {ty} {a}, {b}'))
    v = 'false'
    for p in parts: v = p if v == 'false' else c.v(f'or i1 {v}, {p}')
    if v == 'false': v = c.v('icmp ne i64 0, 0')
    bit = 23 if f['cc'] == 0 else 24 + f['cc']
    c.call('i64', 'mp_fcsr', ['ptr %cpu', f'i32 {2 + bit}', f'i64 {c.zext("i1", v)}'])


@sem('movf.*', 'movt.*', 'movz.*', 'movn.*')
def _fmovc(c, ins, f):
    n = ins.name.split('.')[0]
    if n in ('movf', 'movt'):
        cc = fcc(c, f['cc']); t = cc if n == 'movt' else c.v(f'xor i1 {cc}, true')
    else:
        t = c.v(f'icmp {"eq" if n == "movz" else "ne"} i64 {R(c, f["ft"])}, 0')
    c.cs('i64', FR(f['fd']), c.sel(t, 'i64', c.cl('i64', FR(f['fs'])), c.cl('i64', FR(f['fd']))))


ROUND = {'round': 'roundeven', 'trunc': 'trunc', 'ceil': 'ceil', 'floor': 'floor', 'cvt': 'rint'}


@sem('round.*', 'trunc.*', 'ceil.*', 'floor.*', 'cvt.w.s', 'cvt.w.d', 'cvt.l.s', 'cvt.l.d')
def _fcvti(c, ins, f):
    """to an integer: rounded, then converted; an invalid one (NaN, out of range) gives the largest positive value,
    as release 2 does with the invalid trap off"""
    parts = ins.name.split('.'); op, it = parts[0], parts[1]
    d = f['d']; ty = 'double' if d else 'float'; fs = 'f64' if d else 'f32'
    a = fget(c, f['fs'], d)
    r = c.v(f'call {ty} @llvm.{ROUND[op]}.{fs}({ty} {a})')
    bits = 'i32' if it == 'w' else 'i64'; lim = 2.0 ** (31 if it == 'w' else 63)
    v = c.v(f'call {bits} @llvm.fptosi.sat.{bits}.{fs}({ty} {r})')
    lo_ok = c.v(f'fcmp oge {ty} {r}, -{lim:.1f}')
    hi_ok = c.v(f'fcmp olt {ty} {r}, {lim:.1f}')
    ok = c.v(f'and i1 {lo_ok}, {hi_ok}')
    mx = '2147483647' if it == 'w' else '9223372036854775807'
    v = c.sel(ok, bits, v, mx)
    c.cs('i64', FR(f['fd']), c.zext('i32', v) if bits == 'i32' else v)


@sem('cvt.s.d', 'cvt.d.s', 'cvt.s.w', 'cvt.d.w', 'cvt.s.l', 'cvt.d.l')
def _fcvtf(c, ins, f):
    n = ins.name
    if n == 'cvt.s.d': fset(c, f['fd'], dnan(c, c.v(f'fptrunc double {fget(c, f["fs"], True)} to float'), False), False); return
    if n == 'cvt.d.s': fset(c, f['fd'], dnan(c, c.v(f'fpext float {fget(c, f["fs"], False)} to double'), True), True); return
    raw = c.cl('i64', FR(f['fs']))
    iv = raw if n.endswith('.l') else c.sext('i32', c.trunc(raw, 'i32'))
    d = n.startswith('cvt.d')
    fset(c, f['fd'], c.v(f'sitofp i64 {iv} to {"double" if d else "float"}'), d)


# ---------------------------------------------------------------- the frame's interface
STARTS = set()
_FILES = []        # (bias, bytes, [(vaddr, offset, filesz)], moved _gp) of every file disassemble read (code_pointers)
_BIAS = 0          # the move of the file being decoded (j and jal name a target in their own 256 MB region of it)


def disassemble(path, bias):
    global _BIAS
    _BIAS = bias
    data = open(path, 'rb').read()
    got = next((sh[3] for sh in core.shdrs(data)[0] if sh[1] == 1 and core.shdrs(data)[1](sh[0]) == '.got'), None)
    _FILES.append((bias, data, [(va, off, fs) for t, off, va, fs, fl in core.load_segments(data) if t == 1],
                   got + 0x7ff0 + bias if got is not None else None))
    segs, etype, entry, loads = core.exec_ranges(data)
    starts = core.fde_starts(data) | {v for v, _ in core.symbol_starts(data)} | {entry}
    # the stub sections, and every word of data that holds a code address: MIPS code reaches a function by loading its
    # address from the GOT (a local function, as ld.so's _dl_start_final, has no symbol in a stripped file and is
    # called only that way)
    starts |= core.stub_starts(data) | {v for v in core.data_code_words(data) if not v & 3}
    STARTS.update(x + bias for x in starts)
    # Absolute addresses in code are not moved: Debian's mips64el code is position-independent (abicalls: addresses
    # come from the GOT, which is data and moves with the image, and $gp from t9); non-PIC code builds an address
    # with a lui/daddiu/dsll chain (%highest ... %lo) no single instruction shows, so a fixed-address program written
    # that way stops at the first such address (la_nocode or a fault naming it)
    return core.sweep(sys_mod, data, bias, restarts=starts)


def _word(a, n):
    """the n-byte little-endian word at (moved) address a of a file disassemble read, as that file holds it, with the
    file's move: (value, bias), or None"""
    for bias, data, segs, _ in reversed(_FILES):     # the latest file read at an address is the one being lifted
        for va, off, fs in segs:
            if va + bias <= a and a + n <= va + bias + fs:
                return int.from_bytes(data[off + a - va - bias:off + a - va - bias + n], 'little'), bias
    return None


def _gp_of(a):
    """$gp in the file holding (moved) address a: its GOT's address + 0x7ff0 (the ABI's _gp), moved; None without a GOT"""
    for bias, data, segs, gp in reversed(_FILES):
        if gp is not None and any(va + bias <= a < va + bias + fs for va, off, fs in segs): return gp
    return None


def code_pointers(insns, at):
    """code addresses computed in the code: lui + daddiu/addiu on the same register, and a GOT word plus an offset.
    Position-independent MIPS code reaches a local function as `ld/lw t9, %got_page(f)($gp)` then `daddiu t9, t9,
    %got_ofst(f)`: the GOT word is a page address, not the function, so neither the data scan nor the symbols name it
    (ld.so's start-up calls two functions that way). $gp is the file's _gp (its GOT + 0x7ff0: every prologue computes
    that same value, from t9 or from a bal's return address; a leaf function may build it in another register with the
    same lui, daddu t9, daddiu), and the GOT word is the file's, moved with the file."""
    out, hi, gpr, stage = set(), {}, {28}, {}
    stores = ('sd', 'sw', 'sh', 'sb', 'swl', 'swr', 'sdl', 'sdr', 'sc', 'scd', 'sdc1', 'swc1')
    for a, n, i in insns:
        if n in DATA: continue
        f = i.f
        for x in ([i] + ([f['ds']] if 'ds' in f else [])):
            g = x.f; nm = x.name
            if nm == 'lui':
                hi[g['rt']] = sx(g['uimm'] << 16, 32) & core.M64; stage[g['rt']] = {'lui'}
                if g['rt'] != 28: gpr.discard(g['rt'])
                continue
            if nm in ('daddu', 'addu') and g.get('rd') in stage and g.get('rs') == g.get('rd') and g.get('rt') in (25, 31):
                st = stage[g['rd']]; st.add('pc'); hi.pop(g['rd'], None)
                if st == {'lui', 'pc', 'lo'}: gpr.add(g['rd']); del stage[g['rd']]
                continue
            if nm in ('daddiu', 'addiu') and g.get('rt') in stage and g.get('rs') == g.get('rt'):
                st = stage[g['rt']]; st.add('lo')
                if st == {'lui', 'pc', 'lo'}: gpr.add(g['rt']); del stage[g['rt']]; hi.pop(g['rt'], None); continue
            if nm in ('ld', 'lw') and g.get('rs') in gpr:
                gp = _gp_of(a)
                w = _word((gp + g['imm']) & core.M64, 8 if nm == 'ld' else 4) if gp is not None else None
                if g['rt'] != 28: gpr.discard(g['rt']); stage.pop(g['rt'], None)
                if w:                                        # a page word of 0 is the first 64 KB of the file
                    v = (w[0] + w[1]) & core.M64
                    hi[g['rt']] = v
                    if v in at: out.add(v)
                else: hi.pop(g.get('rt'), None)
                continue
            if nm in ('daddiu', 'addiu') and g.get('rs') in hi:
                v = (hi[g['rs']] + g['imm']) & core.M64
                if v in at: out.add(v)
                hi.pop(g['rt'], None); continue
            if nm not in stores:
                for r in ('rd', 'rt'):
                    if r in g:
                        hi.pop(g[r], None); stage.pop(g[r], None)
                        if g[r] != 28: gpr.discard(g[r])
                        break
    return out


def lift(insns, seeds, entry, arch, shard=40000, tab='la_entries'):
    return core.lift(sys_mod, insns, seeds, entry, arch, shard=shard, tab=tab, extra_starts=STARTS)


def image(e, data):
    """a fixed-address program moves with its data's pointers (core.image); a position-independent one relocates
    itself (MIPS has REL relocations and an implicit local GOT, which its own start-up code applies against the
    address it finds itself at), so nothing is written: its data's pointers only seed code addresses, moved"""
    bias, lo, size, img, seeds, problems = core.image(e, data, -1, -1)
    problems.pop('RELR relocations (the program applies them itself)', None)
    if e.type == 2 and bias:
        # the GOT's page entries (%got_page: an address rounded to 64 KB, the low 16 bits added by the code) can lie past
        # the program's end or before its start, where core.image's scan (addresses inside the program) leaves them;
        # every GOT word within 64 KB of the program moves with it
        hi_ = lo + size
        for s in e.shdrs:
            if s.get('name') != '.got' or s['type'] != 1: continue
            for a in range(s['addr'] - lo, s['addr'] - lo + s['size'] - 7, 8):
                v = struct.unpack_from('<Q', img, a)[0]
                if v and lo - 0x10000 <= v < hi_ + 0x10000 and not lo <= v < hi_:
                    struct.pack_into('<Q', img, a, v + bias)
    if e.type == 3:
        xr = [(p['vaddr'], p['vaddr'] + p['memsz']) for p in e.phdrs if p['type'] == 1 and p['flags'] & 1]
        for p in e.phdrs:
            if p['type'] != 1 or p['flags'] & 1: continue
            for a in range(p['vaddr'] - lo + (-(p['vaddr'] - lo) & 7), p['vaddr'] - lo + p['filesz'] - 7, 8):
                v = struct.unpack_from('<Q', img, a)[0]
                if any(x <= v < y for x, y in xr): seeds.add(v + bias)
    return bias, lo, size, img, seeds, problems


def cflags(arch):
    return []


import sys as _sys
sys_mod = _sys.modules[__name__]
