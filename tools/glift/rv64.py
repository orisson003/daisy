"""rv64.py: riscv64 Linux code -> LLVM IR over linux/rv_cpu.h (docs/LINUX.md 1b, tools/glift/core.py).

RV64GC (I, M, A, F, D, C, Zicsr, Zifencei) plus Zba, Zbb, Zbs and Zicond, decoded from the machine words here. The
program's own conventions (LP64D: a0-a7, fa0-fa7, ra, sp, tp as the thread pointer, gp) stay inside the lifted code;
only ecall (the Linux layer, linux/la_rt.c) and a few CSRs (linux/rv_fp.c: fflags, frm, fcsr, time, cycle, instret)
leave it. Floating point follows the RISC-V rules, not the host's: a NaN result is the canonical NaN, single values
live NaN-boxed in the 64-bit registers (an unboxed one reads as the canonical NaN), fmin/fmax prefer the number and
order -0 below +0, and a conversion to an integer saturates (NaN to the largest value). An instruction with a static
rounding mode other than the dynamic one computes in a helper that sets the host's rounding for it.

A fixed-address program moves to the route's base (core.image); its absolute addresses built with lui (the medlow
code model) move with it when the lui's value falls inside the program, which is the only way a lui can name it."""
import struct

try:
    from . import core
except ImportError:
    import core

NAME, PFX, MIN = 'riscv64', 'rv', 2
OFF_X, OFF_PC, OFF_FRM, OFF_FFLAGS, OFF_F, OFF_RES, CPU_SIZE = 0, 256, 264, 268, 272, 528, 560
REGS = {f'x{i}': (OFF_X + 8 * i, 'i64') for i in range(1, 32)}
# AT_HWCAP on riscv64: one bit per base letter (the kernel's COMPAT_HWCAP_ISA_*); the Z extensions are told by the
# riscv_hwprobe system call (linux/la_rt.c answers it from RV_HWPROBE_EXT below)
ALIGN = 2          # instructions are 2 or 4 bytes on a 2-byte boundary (core.sweep restarts only there)
HWCAP = sum(1 << (ord(ch) - ord('A')) for ch in 'IMAFDC')
HWCAP2 = 0
RV_HWPROBE_EXT = (1 << 0) | (1 << 1) | (1 << 3) | (1 << 4) | (1 << 5) | (1 << 35)   # FD, C, Zba, Zbb, Zbs, Zicond
DATA = core.DATA
CANON_S, CANON_D = 0x7fc00000, 0x7ff8000000000000

DECL = [f'declare {t} @llvm.{n}.{s}({", ".join([t] * a)})' for n, a in (('fma', 3), ('sqrt', 1), ('rint', 1), ('trunc', 1),
        ('floor', 1), ('ceil', 1), ('round', 1), ('roundeven', 1)) for t, s in (('double', 'f64'), ('float', 'f32'))] + \
       [f'declare {t} @llvm.{n}.{t}({t}, i1)' for n in ('ctlz', 'cttz') for t in ('i64', 'i32')] + \
       [f'declare {t} @llvm.ctpop.{t}({t})' for t in ('i64', 'i32')] + \
       [f'declare {t} @llvm.{n}.{t}({t}, {t}, {t})' for n in ('fshl', 'fshr') for t in ('i64', 'i32')] + \
       ['declare i64 @llvm.bswap.i64(i64)'] + \
       [f'declare {i} @llvm.fpto{s}i.sat.{i}.{f}({t})' for s in ('s', 'u') for i in ('i64', 'i32') for t, f in (('double', 'f64'), ('float', 'f32'))] + \
       ['declare i64 @rv_csr(ptr, i32, i32, i64)', 'declare double @rv_fop_d(i32, i32, double, double, double)',
        'declare float @rv_fop_s(i32, i32, float, float, float)', 'declare i64 @rv_fclass(i64, i32)',
        'declare double @rv_cvt_d(i32, i32, i64)', 'declare float @rv_cvt_s(i32, i32, i64)']


def sx(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


# ---------------------------------------------------------------- decode
LOADS = {0: ('lb', 'i8', 1), 1: ('lh', 'i16', 1), 2: ('lw', 'i32', 1), 3: ('ld', 'i64', 1), 4: ('lbu', 'i8', 0), 5: ('lhu', 'i16', 0), 6: ('lwu', 'i32', 0)}
STORES = {0: ('sb', 'i8'), 1: ('sh', 'i16'), 2: ('sw', 'i32'), 3: ('sd', 'i64')}
BRANCH = {0: 'beq', 1: 'bne', 4: 'blt', 5: 'bge', 6: 'bltu', 7: 'bgeu'}
OPIMM = {0: 'addi', 2: 'slti', 3: 'sltiu', 4: 'xori', 6: 'ori', 7: 'andi'}
OP = {(0, 0): 'add', (0, 0x20): 'sub', (1, 0): 'sll', (2, 0): 'slt', (3, 0): 'sltu', (4, 0): 'xor', (5, 0): 'srl', (5, 0x20): 'sra',
      (6, 0): 'or', (7, 0): 'and',
      (0, 1): 'mul', (1, 1): 'mulh', (2, 1): 'mulhsu', (3, 1): 'mulhu', (4, 1): 'div', (5, 1): 'divu', (6, 1): 'rem', (7, 1): 'remu',
      (2, 0x10): 'sh1add', (4, 0x10): 'sh2add', (6, 0x10): 'sh3add', (7, 0x20): 'andn', (6, 0x20): 'orn', (4, 0x20): 'xnor',
      (6, 5): 'max', (7, 5): 'maxu', (4, 5): 'min', (5, 5): 'minu', (1, 0x30): 'rol', (5, 0x30): 'ror',
      (1, 0x24): 'bclr', (5, 0x24): 'bext', (1, 0x34): 'binv', (1, 0x14): 'bset', (5, 7): 'czero.eqz', (7, 7): 'czero.nez'}
OPW = {(0, 0): 'addw', (0, 0x20): 'subw', (1, 0): 'sllw', (5, 0): 'srlw', (5, 0x20): 'sraw',
       (0, 1): 'mulw', (4, 1): 'divw', (5, 1): 'divuw', (6, 1): 'remw', (7, 1): 'remuw',
       (0, 4): 'add.uw', (2, 0x10): 'sh1add.uw', (4, 0x10): 'sh2add.uw', (6, 0x10): 'sh3add.uw',
       (1, 0x30): 'rolw', (5, 0x30): 'rorw'}
AMO = {0: 'amoadd', 1: 'amoswap', 4: 'amoxor', 0xc: 'amoand', 8: 'amoor', 0x10: 'amomin', 0x14: 'amomax', 0x18: 'amominu', 0x1c: 'amomaxu'}
CSR_OK = {1, 2, 3, 0xc00, 0xc01, 0xc02}


def I(addr, size, name, kind='seq', **f):
    return core.Insn(addr, size, name, kind, **f)


def decode(b, o, addr):
    if o + 2 > len(b): return None
    h, = struct.unpack_from('<H', b, o)
    if h & 3 != 3: return decode_c(h, addr)
    if o + 4 > len(b): return None
    w, = struct.unpack_from('<I', b, o)
    return decode32(w, addr)


def decode32(w, addr):
    op = w & 0x7f
    rd, f3, rs1, rs2, f7 = (w >> 7) & 31, (w >> 12) & 7, (w >> 15) & 31, (w >> 20) & 31, w >> 25
    ii = sx(w >> 20, 12)
    si = sx(((w >> 25) << 5) | ((w >> 7) & 31), 12)
    if op == 0x37: return I(addr, 4, 'lui', rd=rd, imm=sx(w & 0xfffff000, 32))
    if op == 0x17: return I(addr, 4, 'auipc', rd=rd, imm=sx(w & 0xfffff000, 32))
    if op == 0x6f:
        imm = sx(((w >> 31) << 20) | (((w >> 12) & 0xff) << 12) | (((w >> 20) & 1) << 11) | (((w >> 21) & 0x3ff) << 1), 21)
        t = (addr + imm) & core.M64
        return I(addr, 4, 'jal', 'call' if rd else 'jump', target=t, rd=rd)
    if op == 0x67 and f3 == 0:
        kind = 'ret' if (rd == 0 and rs1 in (1, 5) and ii == 0) else 'ijump' if rd == 0 else 'icall'
        return I(addr, 4, 'jalr', kind, rd=rd, rs1=rs1, imm=ii)
    if op == 0x63 and f3 in BRANCH:
        imm = sx(((w >> 31) << 12) | (((w >> 7) & 1) << 11) | (((w >> 25) & 0x3f) << 5) | (((w >> 8) & 0xf) << 1), 13)
        return I(addr, 4, BRANCH[f3], 'cond', target=(addr + imm) & core.M64, rs1=rs1, rs2=rs2)
    if op == 0x03 and f3 in LOADS: return I(addr, 4, LOADS[f3][0], mem=True, rd=rd, rs1=rs1, imm=ii)
    if op == 0x23 and f3 in STORES: return I(addr, 4, STORES[f3][0], mem=True, rs1=rs1, rs2=rs2, imm=si)
    if op == 0x13:
        if f3 in OPIMM: return I(addr, 4, OPIMM[f3], rd=rd, rs1=rs1, imm=ii)
        sh, f6 = (w >> 20) & 63, w >> 26
        if f3 == 1:
            if f6 == 0: return I(addr, 4, 'slli', rd=rd, rs1=rs1, sh=sh)
            if f6 == 0x12: return I(addr, 4, 'bclri', rd=rd, rs1=rs1, sh=sh)
            if f6 == 0x1a: return I(addr, 4, 'binvi', rd=rd, rs1=rs1, sh=sh)
            if f6 == 0x0a: return I(addr, 4, 'bseti', rd=rd, rs1=rs1, sh=sh)
            if w >> 20 == 0x600: return I(addr, 4, 'clz', rd=rd, rs1=rs1)
            if w >> 20 == 0x601: return I(addr, 4, 'ctz', rd=rd, rs1=rs1)
            if w >> 20 == 0x602: return I(addr, 4, 'cpop', rd=rd, rs1=rs1)
            if w >> 20 == 0x604: return I(addr, 4, 'sext.b', rd=rd, rs1=rs1)
            if w >> 20 == 0x605: return I(addr, 4, 'sext.h', rd=rd, rs1=rs1)
        if f3 == 5:
            if f6 == 0: return I(addr, 4, 'srli', rd=rd, rs1=rs1, sh=sh)
            if f6 == 0x10: return I(addr, 4, 'srai', rd=rd, rs1=rs1, sh=sh)
            if f6 == 0x18: return I(addr, 4, 'rori', rd=rd, rs1=rs1, sh=sh)
            if f6 == 0x12: return I(addr, 4, 'bexti', rd=rd, rs1=rs1, sh=sh)
            if w >> 20 == 0x287: return I(addr, 4, 'orc.b', rd=rd, rs1=rs1)
            if w >> 20 == 0x6b8: return I(addr, 4, 'rev8', rd=rd, rs1=rs1)
        return None
    if op == 0x1b:
        if f3 == 0: return I(addr, 4, 'addiw', rd=rd, rs1=rs1, imm=ii)
        sh = (w >> 20) & 31
        if f3 == 1 and f7 == 0: return I(addr, 4, 'slliw', rd=rd, rs1=rs1, sh=sh)
        if f3 == 1 and (w >> 26) == 2: return I(addr, 4, 'slli.uw', rd=rd, rs1=rs1, sh=(w >> 20) & 63)
        if f3 == 1 and w >> 20 == 0x600: return I(addr, 4, 'clzw', rd=rd, rs1=rs1)
        if f3 == 1 and w >> 20 == 0x601: return I(addr, 4, 'ctzw', rd=rd, rs1=rs1)
        if f3 == 1 and w >> 20 == 0x602: return I(addr, 4, 'cpopw', rd=rd, rs1=rs1)
        if f3 == 5 and f7 == 0: return I(addr, 4, 'srliw', rd=rd, rs1=rs1, sh=sh)
        if f3 == 5 and f7 == 0x20: return I(addr, 4, 'sraiw', rd=rd, rs1=rs1, sh=sh)
        if f3 == 5 and f7 == 0x30: return I(addr, 4, 'roriw', rd=rd, rs1=rs1, sh=sh)
        return None
    if op == 0x33:
        n = OP.get((f3, f7))
        return I(addr, 4, n, rd=rd, rs1=rs1, rs2=rs2) if n else None
    if op == 0x3b:
        if f7 == 4 and f3 == 4 and rs2 == 0: return I(addr, 4, 'zext.h', rd=rd, rs1=rs1)
        n = OPW.get((f3, f7))
        return I(addr, 4, n, rd=rd, rs1=rs1, rs2=rs2) if n else None
    if op == 0x0f:
        if f3 == 1: return I(addr, 4, 'fence.i')
        if f3 == 0: return I(addr, 4, 'fence')
        return None
    if op == 0x73:
        if w == 0x00000073: return I(addr, 4, 'ecall', 'sys')
        if w == 0x00100073: return I(addr, 4, 'ebreak', 'trap')
        if w == 0xc0001073: return I(addr, 4, 'unimp', 'trap')
        if f3 in (1, 2, 3, 5, 6, 7):
            csr = w >> 20
            return I(addr, 4, ('csrrw', 'csrrs', 'csrrc')[(f3 & 3) - 1] + ('i' if f3 & 4 else ''), rd=rd, rs1=rs1, csr=csr)
        return None
    if op == 0x2f and f3 in (2, 3):
        f5 = w >> 27; ty = 'i32' if f3 == 2 else 'i64'; sfx = '.w' if f3 == 2 else '.d'
        if f5 == 2 and rs2 == 0: return I(addr, 4, 'lr' + sfx, mem=True, rd=rd, rs1=rs1, ty=ty)
        if f5 == 3: return I(addr, 4, 'sc' + sfx, mem=True, rd=rd, rs1=rs1, rs2=rs2, ty=ty)
        if f5 in AMO: return I(addr, 4, AMO[f5] + sfx, mem=True, rd=rd, rs1=rs1, rs2=rs2, ty=ty, op=AMO[f5])
        return None
    # floating point
    if op == 0x07 and f3 in (2, 3): return I(addr, 4, 'flw' if f3 == 2 else 'fld', mem=True, rd=rd, rs1=rs1, imm=ii)
    if op == 0x27 and f3 in (2, 3): return I(addr, 4, 'fsw' if f3 == 2 else 'fsd', mem=True, rs1=rs1, rs2=rs2, imm=si)
    if op in (0x43, 0x47, 0x4b, 0x4f):
        fmt = (w >> 25) & 3
        if fmt not in (0, 1): return None
        n = {0x43: 'fmadd', 0x47: 'fmsub', 0x4b: 'fnmsub', 0x4f: 'fnmadd'}[op]
        return I(addr, 4, n + ('.s' if fmt == 0 else '.d'), rd=rd, rs1=rs1, rs2=rs2, rs3=w >> 27, rm=f3, d=fmt == 1)
    if op == 0x53:
        f5, fmt = w >> 27, (w >> 25) & 3
        if fmt not in (0, 1): return None
        d = fmt == 1; sf = '.d' if d else '.s'
        base = dict(rd=rd, rs1=rs1, rs2=rs2, rm=f3, d=d)
        if f5 in (0, 1, 2, 3): return I(addr, 4, ('fadd', 'fsub', 'fmul', 'fdiv')[f5] + sf, **base)
        if f5 == 0xb and rs2 == 0: return I(addr, 4, 'fsqrt' + sf, **base)
        if f5 == 4 and f3 in (0, 1, 2): return I(addr, 4, ('fsgnj', 'fsgnjn', 'fsgnjx')[f3] + sf, **base)
        if f5 == 5 and f3 in (0, 1): return I(addr, 4, ('fmin', 'fmax')[f3] + sf, **base)
        if f5 == 0x14 and f3 in (0, 1, 2): return I(addr, 4, ('fle', 'flt', 'feq')[f3] + sf, **base)
        if f5 == 0x08 and rs2 == (0 if d else 1): return I(addr, 4, 'fcvt.d.s' if d else 'fcvt.s.d', **base)
        if f5 == 0x18 and rs2 < 4: return I(addr, 4, 'fcvt.' + ('w', 'wu', 'l', 'lu')[rs2] + sf, **base)
        if f5 == 0x1a and rs2 < 4: return I(addr, 4, 'fcvt' + sf + '.' + ('w', 'wu', 'l', 'lu')[rs2], **base)
        if f5 == 0x1c and rs2 == 0 and f3 == 0: return I(addr, 4, 'fmv.x.d' if d else 'fmv.x.w', **base)
        if f5 == 0x1c and rs2 == 0 and f3 == 1: return I(addr, 4, 'fclass' + sf, **base)
        if f5 == 0x1e and rs2 == 0 and f3 == 0: return I(addr, 4, 'fmv.d.x' if d else 'fmv.w.x', **base)
        return None
    return None


def decode_c(h, addr):
    """the compressed forms, as the 32-bit instruction each one stands for"""
    q, f3 = h & 3, h >> 13
    r = lambda x: 8 + (x & 7)
    rd = (h >> 7) & 31; rs2 = (h >> 2) & 31
    if h == 0: return I(addr, 2, 'unimp', 'trap')                          # c.unimp: an illegal instruction by design
    if q == 0:
        rdp, rs1p = r(h >> 2), r(h >> 7)
        if f3 == 0:
            imm = (((h >> 7) & 0xf) << 6) | (((h >> 11) & 3) << 4) | (((h >> 5) & 1) << 3) | (((h >> 6) & 1) << 2)
            return I(addr, 2, 'addi', rd=rdp, rs1=2, imm=imm) if imm else None   # c.addi4spn
        uw = (((h >> 10) & 7) << 3) | (((h >> 6) & 1) << 2) | (((h >> 5) & 1) << 6)
        ud = (((h >> 10) & 7) << 3) | (((h >> 5) & 3) << 6)
        if f3 == 1: return I(addr, 2, 'fld', mem=True, rd=rdp, rs1=rs1p, imm=ud)
        if f3 == 2: return I(addr, 2, 'lw', mem=True, rd=rdp, rs1=rs1p, imm=uw)
        if f3 == 3: return I(addr, 2, 'ld', mem=True, rd=rdp, rs1=rs1p, imm=ud)
        if f3 == 5: return I(addr, 2, 'fsd', mem=True, rs1=rs1p, rs2=rdp, imm=ud)
        if f3 == 6: return I(addr, 2, 'sw', mem=True, rs1=rs1p, rs2=rdp, imm=uw)
        if f3 == 7: return I(addr, 2, 'sd', mem=True, rs1=rs1p, rs2=rdp, imm=ud)
        return None
    if q == 1:
        i6 = sx((((h >> 12) & 1) << 5) | ((h >> 2) & 31), 6)
        if f3 == 0: return I(addr, 2, 'addi', rd=rd, rs1=rd, imm=i6)       # c.addi / c.nop
        if f3 == 1: return I(addr, 2, 'addiw', rd=rd, rs1=rd, imm=i6) if rd else None
        if f3 == 2: return I(addr, 2, 'addi', rd=rd, rs1=0, imm=i6)        # c.li
        if f3 == 3:
            if rd == 2:
                imm = sx((((h >> 12) & 1) << 9) | (((h >> 3) & 3) << 7) | (((h >> 5) & 1) << 6) | (((h >> 2) & 1) << 5) | (((h >> 6) & 1) << 4), 10)
                return I(addr, 2, 'addi', rd=2, rs1=2, imm=imm) if imm else None   # c.addi16sp
            return I(addr, 2, 'lui', rd=rd, imm=i6 << 12) if i6 else None
        if f3 == 4:
            f2, rdp = (h >> 10) & 3, r(h >> 7)
            sh = (((h >> 12) & 1) << 5) | ((h >> 2) & 31)
            if f2 == 0: return I(addr, 2, 'srli', rd=rdp, rs1=rdp, sh=sh)
            if f2 == 1: return I(addr, 2, 'srai', rd=rdp, rs1=rdp, sh=sh)
            if f2 == 2: return I(addr, 2, 'andi', rd=rdp, rs1=rdp, imm=i6)
            s2 = r(h >> 2); o2 = (h >> 5) & 3
            if (h >> 12) & 1 == 0: return I(addr, 2, ('sub', 'xor', 'or', 'and')[o2], rd=rdp, rs1=rdp, rs2=s2)
            if o2 < 2: return I(addr, 2, ('subw', 'addw')[o2], rd=rdp, rs1=rdp, rs2=s2)
            return None
        if f3 == 5:
            imm = sx((((h >> 12) & 1) << 11) | (((h >> 8) & 1) << 10) | (((h >> 9) & 3) << 8) | (((h >> 6) & 1) << 7) |
                     (((h >> 7) & 1) << 6) | (((h >> 2) & 1) << 5) | (((h >> 11) & 1) << 4) | (((h >> 3) & 7) << 1), 12)
            return I(addr, 2, 'jal', 'jump', target=(addr + imm) & core.M64, rd=0)
        imm = sx((((h >> 12) & 1) << 8) | (((h >> 5) & 3) << 6) | (((h >> 2) & 1) << 5) | (((h >> 10) & 3) << 3) | (((h >> 3) & 3) << 1), 9)
        return I(addr, 2, 'beq' if f3 == 6 else 'bne', 'cond', target=(addr + imm) & core.M64, rs1=r(h >> 7), rs2=0)
    # q == 2
    if f3 == 0:
        sh = (((h >> 12) & 1) << 5) | ((h >> 2) & 31)
        return I(addr, 2, 'slli', rd=rd, rs1=rd, sh=sh)
    if f3 in (1, 3):
        imm = (((h >> 12) & 1) << 5) | (((h >> 5) & 3) << 3) | (((h >> 2) & 7) << 6)
        if f3 == 1: return I(addr, 2, 'fld', mem=True, rd=rd, rs1=2, imm=imm)
        return I(addr, 2, 'ld', mem=True, rd=rd, rs1=2, imm=imm) if rd else None
    if f3 == 2:
        imm = (((h >> 12) & 1) << 5) | (((h >> 4) & 7) << 2) | (((h >> 2) & 3) << 6)
        return I(addr, 2, 'lw', mem=True, rd=rd, rs1=2, imm=imm) if rd else None
    if f3 == 4:
        bit = (h >> 12) & 1
        if not bit and rs2 == 0:
            if not rd: return None
            return I(addr, 2, 'jalr', 'ret' if rd in (1, 5) else 'ijump', rd=0, rs1=rd, imm=0)       # c.jr
        if not bit: return I(addr, 2, 'add', rd=rd, rs1=0, rs2=rs2)                                  # c.mv
        if rd == 0 and rs2 == 0: return I(addr, 2, 'ebreak', 'trap')
        if rs2 == 0: return I(addr, 2, 'jalr', 'icall', rd=1, rs1=rd, imm=0)                        # c.jalr
        return I(addr, 2, 'add', rd=rd, rs1=rd, rs2=rs2)
    if f3 in (5, 7):
        imm = (((h >> 10) & 7) << 3) | (((h >> 7) & 7) << 6)
        return I(addr, 2, 'fsd' if f3 == 5 else 'sd', mem=True, rs1=2, rs2=rs2, imm=imm)
    if f3 == 6:
        imm = (((h >> 9) & 15) << 2) | (((h >> 7) & 3) << 6)
        return I(addr, 2, 'sw', mem=True, rs1=2, rs2=rs2, imm=imm)
    return None


# ---------------------------------------------------------------- semantics
def X(c, r):
    return '0' if r == 0 else c.g(f'x{r}')


def W(c, r, v):
    if r: c.s(f'x{r}', v)


def w32(c, v):
    """the low 32 bits of v, sign-extended to 64 (every *W result)"""
    return c.sext('i32', c.trunc(v, 'i32'))


def fget(c, r, d):
    """an f register as double, or as float through its NaN box"""
    raw = c.cl('i64', OFF_F + 8 * r)
    if d: return c.v(f'bitcast i64 {raw} to double')
    hi = c.v(f'lshr i64 {raw}, 32')
    ok = c.v(f'icmp eq i64 {hi}, 4294967295')
    lo = c.trunc(raw, 'i32')
    v = c.sel(ok, 'i32', lo, str(CANON_S))
    return c.v(f'bitcast i32 {v} to float')


def fset(c, r, v, d):
    if d: c.cs('double', OFF_F + 8 * r, v); return
    b = c.zext('i32', c.v(f'bitcast float {v} to i32'))
    c.cs('i64', OFF_F + 8 * r, c.v(f'or i64 {b}, -4294967296'))


def canon(c, v, d):
    ty = 'double' if d else 'float'
    n = c.v(f'fcmp uno {ty} {v}, {v}')
    cn = c.v(f'bitcast {"i64" if d else "i32"} {CANON_D if d else CANON_S} to {ty}')
    return c.sel(n, ty, cn, v)


ROUND = {0: 'roundeven', 1: 'trunc', 2: 'floor', 3: 'ceil', 4: 'round'}


def emit(c, ins):
    f, n = ins.f, ins.name
    h = SEM.get(n) or SEM.get(n.rsplit('.', 1)[0] + '.*')
    if h is None: raise core.Unlifted(f'riscv64 {n} has no semantics here')
    return h(c, ins, f)


SEM = {}


def sem(*names):
    def d(fn):
        for x in names: SEM[x] = fn
        return fn
    return d


@sem('lui')
def _lui(c, ins, f):
    v = f['imm'] & core.M64
    mv = f.get('move')
    if mv and mv[0] <= v < mv[1]: v += mv[2]      # an absolute address inside the moved program
    W(c, f['rd'], core.k(v))


@sem('auipc')
def _auipc(c, ins, f): W(c, f['rd'], core.k(ins.addr + f['imm']))


@sem('jal')
def _jal(c, ins, f): W(c, f['rd'], core.k(ins.addr + ins.size))


@sem('jalr')
def _jalr(c, ins, f):
    t = c.v(f'and i64 {c.v(f"add i64 {X(c, f["rs1"])}, {f["imm"]}")}, -2')
    W(c, f['rd'], core.k(ins.addr + ins.size))
    return t


@sem('beq', 'bne', 'blt', 'bge', 'bltu', 'bgeu')
def _br(c, ins, f):
    p = {'beq': 'eq', 'bne': 'ne', 'blt': 'slt', 'bge': 'sge', 'bltu': 'ult', 'bgeu': 'uge'}[ins.name]
    return c.v(f'icmp {p} i64 {X(c, f["rs1"])}, {X(c, f["rs2"])}')


def addr(c, f):
    return c.v(f'add i64 {X(c, f["rs1"])}, {f["imm"]}')


@sem('lb', 'lh', 'lw', 'ld', 'lbu', 'lhu', 'lwu')
def _load(c, ins, f):
    ty, sg = {v[0]: (v[1], v[2]) for v in LOADS.values()}[ins.name]
    v = c.ld(ty, addr(c, f))
    W(c, f['rd'], v if ty == 'i64' else c.v(f'{"sext" if sg else "zext"} {ty} {v} to i64'))


@sem('sb', 'sh', 'sw', 'sd')
def _store(c, ins, f):
    ty = {v[0]: v[1] for v in STORES.values()}[ins.name]
    v = X(c, f['rs2'])
    c.st(ty, addr(c, f), v if ty == 'i64' else c.trunc(v, ty))


@sem('addi', 'slti', 'sltiu', 'xori', 'ori', 'andi')
def _opimm(c, ins, f):
    a, i = X(c, f['rs1']), f['imm']
    n = ins.name
    if n == 'slti': v = c.zext('i1', c.v(f'icmp slt i64 {a}, {i}'))
    elif n == 'sltiu': v = c.zext('i1', c.v(f'icmp ult i64 {a}, {core.k(i)}'))
    else: v = c.v(f'{ {"addi": "add", "xori": "xor", "ori": "or", "andi": "and"}[n]} i64 {a}, {i}')
    W(c, f['rd'], v)


@sem('slli', 'srli', 'srai')
def _shi(c, ins, f):
    W(c, f['rd'], c.v(f'{ {"slli": "shl", "srli": "lshr", "srai": "ashr"}[ins.name]} i64 {X(c, f["rs1"])}, {f["sh"]}'))


@sem('addiw')
def _addiw(c, ins, f): W(c, f['rd'], w32(c, c.v(f'add i64 {X(c, f["rs1"])}, {f["imm"]}')))


@sem('slliw', 'srliw', 'sraiw')
def _shiw(c, ins, f):
    a = c.trunc(X(c, f['rs1']), 'i32')
    op = {'slliw': 'shl', 'srliw': 'lshr', 'sraiw': 'ashr'}[ins.name]
    W(c, f['rd'], c.sext('i32', c.v(f'{op} i32 {a}, {f["sh"]}')))


def divsafe(c, a, b, ty, signed, rem):
    """RISC-V division: by zero gives all ones (rem: the dividend), the overflowing MIN / -1 gives MIN (rem: 0); the
    host's divide never sees either"""
    bits = 64 if ty == 'i64' else 32
    z = c.v(f'icmp eq {ty} {b}, 0')
    if signed:
        mn = str(-(1 << (bits - 1)))
        ov = c.v(f'and i1 {c.v(f"icmp eq {ty} {a}, {mn}")}, {c.v(f"icmp eq {ty} {b}, -1")}')
        bad = c.v(f'or i1 {z}, {ov}')
        q = c.v(f'{"srem" if rem else "sdiv"} {ty} {a}, {c.sel(bad, ty, "1", b)}')
        if rem: return c.sel(z, ty, a, c.sel(ov, ty, '0', q))
        return c.sel(z, ty, '-1', c.sel(ov, ty, mn, q))
    q = c.v(f'{"urem" if rem else "udiv"} {ty} {a}, {c.sel(z, ty, "1", b)}')
    return c.sel(z, ty, a if rem else '-1', q)


@sem(*OP.values())
def _op(c, ins, f):
    n = ins.name
    a, b = X(c, f['rs1']), X(c, f['rs2'])
    simple = {'add': 'add', 'sub': 'sub', 'xor': 'xor', 'or': 'or', 'and': 'and', 'mul': 'mul'}
    if n in simple: v = c.v(f'{simple[n]} i64 {a}, {b}')
    elif n in ('sll', 'srl', 'sra'):
        s = c.v(f'and i64 {b}, 63')
        v = c.v(f'{ {"sll": "shl", "srl": "lshr", "sra": "ashr"}[n]} i64 {a}, {s}')
    elif n == 'slt': v = c.zext('i1', c.v(f'icmp slt i64 {a}, {b}'))
    elif n == 'sltu': v = c.zext('i1', c.v(f'icmp ult i64 {a}, {b}'))
    elif n in ('mulh', 'mulhsu', 'mulhu'):
        ea = c.v(f'{"zext" if n == "mulhu" else "sext"} i64 {a} to i128')
        eb = c.v(f'{"sext" if n == "mulh" else "zext"} i64 {b} to i128')
        v = c.trunc(c.v(f'lshr i128 {c.v(f"mul i128 {ea}, {eb}")}, 64'), 'i64', 'i128')
    elif n in ('div', 'divu', 'rem', 'remu'): v = divsafe(c, a, b, 'i64', n in ('div', 'rem'), n.startswith('rem'))
    elif n in ('sh1add', 'sh2add', 'sh3add'): v = c.v(f'add i64 {c.v(f"shl i64 {a}, {n[2]}")}, {b}')
    elif n == 'andn': v = c.v(f'and i64 {a}, {c.v(f"xor i64 {b}, -1")}')
    elif n == 'orn': v = c.v(f'or i64 {a}, {c.v(f"xor i64 {b}, -1")}')
    elif n == 'xnor': v = c.v(f'xor i64 {c.v(f"xor i64 {a}, {b}")}, -1')
    elif n in ('max', 'maxu', 'min', 'minu'):
        p = {'max': 'sgt', 'maxu': 'ugt', 'min': 'slt', 'minu': 'ult'}[n]
        v = c.sel(c.v(f'icmp {p} i64 {a}, {b}'), 'i64', a, b)
    elif n in ('rol', 'ror'): v = c.v(f'call i64 @llvm.{"fshl" if n == "rol" else "fshr"}.i64(i64 {a}, i64 {a}, i64 {b})')
    elif n in ('bclr', 'bext', 'binv', 'bset'):
        m = c.v(f'shl i64 1, {c.v(f"and i64 {b}, 63")}')
        if n == 'bclr': v = c.v(f'and i64 {a}, {c.v(f"xor i64 {m}, -1")}')
        elif n == 'binv': v = c.v(f'xor i64 {a}, {m}')
        elif n == 'bset': v = c.v(f'or i64 {a}, {m}')
        else: v = c.zext('i1', c.v(f'icmp ne i64 {c.v(f"and i64 {a}, {m}")}, 0'))
    elif n == 'czero.eqz': v = c.sel(c.v(f'icmp eq i64 {b}, 0'), 'i64', '0', a)
    elif n == 'czero.nez': v = c.sel(c.v(f'icmp ne i64 {b}, 0'), 'i64', '0', a)
    else: raise core.Unlifted(n)
    W(c, f['rd'], v)


@sem(*OPW.values())
def _opw(c, ins, f):
    n = ins.name
    a64, b64 = X(c, f['rs1']), X(c, f['rs2'])
    if n in ('add.uw', 'sh1add.uw', 'sh2add.uw', 'sh3add.uw'):
        u = c.zext('i32', c.trunc(a64, 'i32'))
        s = 0 if n == 'add.uw' else int(n[2])
        W(c, f['rd'], c.v(f'add i64 {c.v(f"shl i64 {u}, {s}")}, {b64}')); return
    a, b = c.trunc(a64, 'i32'), c.trunc(b64, 'i32')
    if n in ('addw', 'subw', 'mulw'): v = c.v(f'{n[:3]} i32 {a}, {b}')
    elif n in ('sllw', 'srlw', 'sraw'):
        v = c.v(f'{ {"sllw": "shl", "srlw": "lshr", "sraw": "ashr"}[n]} i32 {a}, {c.v(f"and i32 {b}, 31")}')
    elif n in ('divw', 'divuw', 'remw', 'remuw'): v = divsafe(c, a, b, 'i32', n in ('divw', 'remw'), n.startswith('rem'))
    elif n in ('rolw', 'rorw'): v = c.v(f'call i32 @llvm.{"fshl" if n == "rolw" else "fshr"}.i32(i32 {a}, i32 {a}, i32 {b})')
    else: raise core.Unlifted(n)
    W(c, f['rd'], c.sext('i32', v))


@sem('clz', 'ctz', 'cpop', 'clzw', 'ctzw', 'cpopw', 'sext.b', 'sext.h', 'zext.h', 'orc.b', 'rev8', 'rori', 'roriw',
     'bclri', 'bexti', 'binvi', 'bseti', 'slli.uw')
def _zb(c, ins, f):
    n, a = ins.name, X(c, f['rs1'])
    if n in ('clz', 'ctz'): v = c.v(f'call i64 @llvm.{"ctlz" if n == "clz" else "cttz"}.i64(i64 {a}, i1 false)')
    elif n == 'cpop': v = c.v(f'call i64 @llvm.ctpop.i64(i64 {a})')
    elif n in ('clzw', 'ctzw', 'cpopw'):
        t = c.trunc(a, 'i32')
        r = c.v(f'call i32 @llvm.ctpop.i32(i32 {t})') if n == 'cpopw' else c.v(f'call i32 @llvm.{"ctlz" if n == "clzw" else "cttz"}.i32(i32 {t}, i1 false)')
        v = c.zext('i32', r)
    elif n == 'sext.b': v = c.sext('i8', c.trunc(a, 'i8'))
    elif n == 'sext.h': v = c.sext('i16', c.trunc(a, 'i16'))
    elif n == 'zext.h': v = c.zext('i16', c.trunc(a, 'i16'))
    elif n == 'orc.b':
        vv = c.v(f'bitcast i64 {a} to <8 x i8>')
        nz = c.v(f'icmp ne <8 x i8> {vv}, zeroinitializer')
        v = c.v(f'bitcast <8 x i8> {c.v(f"sext <8 x i1> {nz} to <8 x i8>")} to i64')
    elif n == 'rev8': v = c.v(f'call i64 @llvm.bswap.i64(i64 {a})')
    elif n == 'rori': v = c.v(f'call i64 @llvm.fshr.i64(i64 {a}, i64 {a}, i64 {f["sh"]})')
    elif n == 'roriw':
        t = c.trunc(a, 'i32'); v = c.sext('i32', c.v(f'call i32 @llvm.fshr.i32(i32 {t}, i32 {t}, i32 {f["sh"]})'))
    elif n == 'slli.uw': v = c.v(f'shl i64 {c.zext("i32", c.trunc(a, "i32"))}, {f["sh"]}')
    else:
        m = core.k(1 << f['sh'])
        if n == 'bclri': v = c.v(f'and i64 {a}, {core.k(~(1 << f["sh"]))}')
        elif n == 'binvi': v = c.v(f'xor i64 {a}, {m}')
        elif n == 'bseti': v = c.v(f'or i64 {a}, {m}')
        else: v = c.v(f'and i64 {c.v(f"lshr i64 {a}, {f["sh"]}")}, 1')
    W(c, f['rd'], v)


@sem('fence', 'fence.i')
def _fence(c, ins, f):
    if ins.name == 'fence': c.e('fence seq_cst')     # fence.i: the code never changes (everything was lifted)


@sem('ecall')
def _ecall(c, ins, f): return None


@sem('ebreak')
def _ebreak(c, ins, f): return 5                      # SIGTRAP


@sem('unimp')
def _unimp(c, ins, f): return 4                       # SIGILL


@sem('csrrw', 'csrrs', 'csrrc', 'csrrwi', 'csrrsi', 'csrrci')
def _csr(c, ins, f):
    if f['csr'] not in CSR_OK: raise core.Unlifted(f'riscv64 {ins.name} of CSR {f["csr"]:#x} (not one Linux user code may use here)')
    op = {'csrrw': 1, 'csrrs': 2, 'csrrc': 3}[ins.name[:5]]
    val = str(f['rs1']) if ins.name.endswith('i') else X(c, f['rs1'])
    # csrrs/csrrc with rs1 = x0 (or uimm 0) only read; the helper is told by op 0
    if op != 1 and f['rs1'] == 0: op = 0
    W(c, f['rd'], c.call('i64', 'rv_csr', ['ptr %cpu', f'i32 {f["csr"]}', f'i32 {op}', f'i64 {val}']))


@sem('lr.w', 'lr.d')
def _lr(c, ins, f):
    ty = f['ty']; a = X(c, f['rs1'])
    v = c.v(f'load atomic {ty}, ptr {c.ptr(a)} seq_cst, align {4 if ty == "i32" else 8}')
    v64 = v if ty == 'i64' else c.sext('i32', v)
    c.cs('i64', OFF_RES, a); c.cs('i64', OFF_RES + 8, v64)
    W(c, f['rd'], v64)


@sem('sc.w', 'sc.d')
def _sc(c, ins, f):
    """the reservation is the address and value lr read: sc succeeds when the word still holds that value (a compare and
    swap), as the arm64 and x86-64 routes model an exclusive monitor"""
    ty = f['ty']; a = X(c, f['rs1'])
    ra, rv = c.cl('i64', OFF_RES), c.cl('i64', OFF_RES + 8)
    same = c.v(f'icmp eq i64 {ra}, {a}')
    doit, skip, done = c.label('D'), c.label('K'), c.label('J')
    c.e(f'br i1 {same}, label %{doit}, label %{skip}')
    c.buf.append(f'{doit}:')
    nv = X(c, f['rs2'])
    old = rv if ty == 'i64' else c.trunc(rv, 'i32')
    new = nv if ty == 'i64' else c.trunc(nv, 'i32')
    pr = c.v(f'cmpxchg ptr {c.ptr(a)}, {ty} {old}, {ty} {new} seq_cst seq_cst, align {4 if ty == "i32" else 8}')
    ok = c.v(f'extractvalue {{ {ty}, i1 }} {pr}, 1')
    r1 = c.v(f'select i1 {ok}, i64 0, i64 1')
    c.e(f'br label %{done}')
    c.buf.append(f'{skip}:')
    c.e(f'br label %{done}')
    c.buf.append(f'{done}:')
    r = c.v(f'phi i64 [ {r1}, %{doit} ], [ 1, %{skip} ]')
    c.cs('i64', OFF_RES, '-1')
    W(c, f['rd'], r)


@sem(*[a + s for a in AMO.values() for s in ('.w', '.d')])
def _amo(c, ins, f):
    ty = f['ty']; a = X(c, f['rs1']); b = X(c, f['rs2'])
    if ty == 'i32': b = c.trunc(b, 'i32')
    op = {'amoadd': 'add', 'amoswap': 'xchg', 'amoxor': 'xor', 'amoand': 'and', 'amoor': 'or', 'amomin': 'min',
          'amomax': 'max', 'amominu': 'umin', 'amomaxu': 'umax'}[f['op']]
    old = c.v(f'atomicrmw {op} ptr {c.ptr(a)}, {ty} {b} seq_cst, align {4 if ty == "i32" else 8}')
    W(c, f['rd'], old if ty == 'i64' else c.sext('i32', old))


@sem('flw', 'fld')
def _fl(c, ins, f):
    a = addr(c, f)
    if ins.name == 'fld': c.cs('i64', OFF_F + 8 * f['rd'], c.ld('i64', a))
    else: c.cs('i64', OFF_F + 8 * f['rd'], c.v(f'or i64 {c.zext("i32", c.ld("i32", a))}, -4294967296'))


@sem('fsw', 'fsd')
def _fs(c, ins, f):
    a = addr(c, f)
    raw = c.cl('i64', OFF_F + 8 * f['rs2'])
    c.st('i64' if ins.name == 'fsd' else 'i32', a, raw if ins.name == 'fsd' else c.trunc(raw, 'i32'))


def ty_(d): return 'double' if d else 'float'


@sem('fadd.*', 'fsub.*', 'fmul.*', 'fdiv.*', 'fsqrt.*')
def _farith(c, ins, f):
    d = f['d']; ty = ty_(d); op = ins.name.split('.')[0]
    a = fget(c, f['rs1'], d)
    b = fget(c, f['rs2'], d) if op != 'fsqrt' else None
    if f['rm'] == 7:
        if op == 'fsqrt': r = c.v(f'call {ty} @llvm.sqrt.{"f64" if d else "f32"}({ty} {a})')
        else: r = c.v(f'{ {"fadd": "fadd", "fsub": "fsub", "fmul": "fmul", "fdiv": "fdiv"}[op]} {ty} {a}, {b}')
    else:
        if f['rm'] > 4: raise core.Unlifted(f'riscv64 {ins.name} with reserved rounding mode {f["rm"]}')
        code = {'fadd': 0, 'fsub': 1, 'fmul': 2, 'fdiv': 3, 'fsqrt': 4}[op]
        r = c.call(ty, 'rv_fop_d' if d else 'rv_fop_s', [f'i32 {code}', f'i32 {f["rm"]}', f'{ty} {a}', f'{ty} {b or a}', f'{ty} {a}'])
    fset(c, f['rd'], canon(c, r, d), d)


@sem('fmadd.*', 'fmsub.*', 'fnmsub.*', 'fnmadd.*')
def _ffma(c, ins, f):
    d = f['d']; ty = ty_(d); op = ins.name.split('.')[0]
    a, b, e = fget(c, f['rs1'], d), fget(c, f['rs2'], d), fget(c, f['rs3'], d)
    if op in ('fnmsub', 'fnmadd'): a = c.v(f'fneg {ty} {a}')
    if op in ('fmsub', 'fnmadd'): e = c.v(f'fneg {ty} {e}')
    if f['rm'] == 7: r = c.v(f'call {ty} @llvm.fma.{"f64" if d else "f32"}({ty} {a}, {ty} {b}, {ty} {e})')
    else:
        if f['rm'] > 4: raise core.Unlifted(f'riscv64 {ins.name} with reserved rounding mode {f["rm"]}')
        r = c.call(ty, 'rv_fop_d' if d else 'rv_fop_s', ['i32 5', f'i32 {f["rm"]}', f'{ty} {a}', f'{ty} {b}', f'{ty} {e}'])
    fset(c, f['rd'], canon(c, r, d), d)


@sem('fsgnj.*', 'fsgnjn.*', 'fsgnjx.*')
def _fsgn(c, ins, f):
    d = f['d']; it = 'i64' if d else 'i32'; sb = core.k(1 << 63) if d else str(-(1 << 31))
    a = c.v(f'bitcast {ty_(d)} {fget(c, f["rs1"], d)} to {it}')
    b = c.v(f'bitcast {ty_(d)} {fget(c, f["rs2"], d)} to {it}')
    op = ins.name.split('.')[0]
    sgn = c.v(f'and {it} {b}, {sb}')
    if op == 'fsgnjn': sgn = c.v(f'xor {it} {sgn}, {sb}')
    mag = c.v(f'and {it} {a}, {c.v(f"xor {it} {sb}, -1")}')
    r = c.v(f'or {it} {mag}, {sgn}') if op != 'fsgnjx' else c.v(f'xor {it} {a}, {sgn}')
    fset(c, f['rd'], c.v(f'bitcast {it} {r} to {ty_(d)}'), d)


@sem('fmin.*', 'fmax.*')
def _fminmax(c, ins, f):
    d = f['d']; ty = ty_(d); it = 'i64' if d else 'i32'
    a, b = fget(c, f['rs1'], d), fget(c, f['rs2'], d)
    mx = ins.name.startswith('fmax')
    lt = c.v(f'fcmp {"ogt" if mx else "olt"} {ty} {a}, {b}')
    r0 = c.sel(lt, ty, a, b)
    eq = c.v(f'fcmp oeq {ty} {a}, {b}')
    ab, bb = c.v(f'bitcast {ty} {a} to {it}'), c.v(f'bitcast {ty} {b} to {it}')
    z = c.v(f'bitcast {it} {c.v(f"{"and" if mx else "or"} {it} {ab}, {bb}")} to {ty}')   # -0 below +0
    r1 = c.sel(eq, ty, z, r0)
    na, nb = c.v(f'fcmp uno {ty} {a}, {a}'), c.v(f'fcmp uno {ty} {b}, {b}')
    r2 = c.sel(na, ty, b, r1)
    r3 = c.sel(nb, ty, a, r2)
    both = c.v(f'and i1 {na}, {nb}')
    cn = c.v(f'bitcast {it} {CANON_D if d else CANON_S} to {ty}')
    fset(c, f['rd'], c.sel(both, ty, cn, r3), d)


@sem('feq.*', 'flt.*', 'fle.*')
def _fcmp(c, ins, f):
    d = f['d']; ty = ty_(d)
    p = {'feq': 'oeq', 'flt': 'olt', 'fle': 'ole'}[ins.name.split('.')[0]]
    W(c, f['rd'], c.zext('i1', c.v(f'fcmp {p} {ty} {fget(c, f["rs1"], d)}, {fget(c, f["rs2"], d)}')))


@sem('fclass.*')
def _fclass(c, ins, f):
    if f['d']: raw = c.cl('i64', OFF_F + 8 * f['rs1'])
    else: raw = c.zext('i32', c.v(f'bitcast float {fget(c, f["rs1"], False)} to i32'))     # an unboxed value is a NaN
    W(c, f['rd'], c.call('i64', 'rv_fclass', [f'i64 {raw}', f'i32 {1 if f["d"] else 0}']))


@sem('fcvt.d.s', 'fcvt.s.d')
def _fcvtff(c, ins, f):
    if ins.name == 'fcvt.d.s': fset(c, f['rd'], canon(c, c.v(f'fpext float {fget(c, f["rs1"], False)} to double'), True), True)
    else:
        a = fget(c, f['rs1'], True)
        if f['rm'] == 7: r = c.v(f'fptrunc double {a} to float')
        else:
            if f['rm'] > 4: raise core.Unlifted(f'riscv64 {ins.name} with reserved rounding mode {f["rm"]}')
            # op 6: the double rounded to float precision in that mode (the narrowing below is then exact)
            r = c.v(f'fptrunc double {c.call("double", "rv_fop_d", ["i32 6", f"i32 {f["rm"]}", f"double {a}", "double 0.0", "double 0.0"])} to float')
        fset(c, f['rd'], canon(c, r, False), False)


@sem('fcvt.w.*', 'fcvt.wu.*', 'fcvt.l.*', 'fcvt.lu.*')
def _fcvtfi(c, ins, f):
    """float -> integer: rounded by rm (dyn: the host's current mode), then saturated; NaN gives the largest value"""
    parts = ins.name.split('.'); it = parts[1]; d = f['d']; ty = ty_(d); fs = 'f64' if d else 'f32'
    a = fget(c, f['rs1'], d)
    rm = f['rm']
    if rm == 7: r = c.v(f'call {ty} @llvm.rint.{fs}({ty} {a})')
    elif rm in ROUND: r = c.v(f'call {ty} @llvm.{ROUND[rm]}.{fs}({ty} {a})')
    else: raise core.Unlifted(f'riscv64 {ins.name} with reserved rounding mode {rm}')
    bits = 'i32' if it in ('w', 'wu') else 'i64'
    sg = 's' if it in ('w', 'l') else 'u'
    v = c.v(f'call {bits} @llvm.fpto{sg}i.sat.{bits}.{fs}({ty} {r})')
    nan = c.v(f'fcmp uno {ty} {a}, {a}')
    mx = {'w': '2147483647', 'wu': '-1', 'l': '9223372036854775807', 'lu': '-1'}[it]
    v = c.sel(nan, bits, mx, v)
    W(c, f['rd'], c.sext('i32', v) if bits == 'i32' else v)


@sem('fcvt.s.w', 'fcvt.s.wu', 'fcvt.s.l', 'fcvt.s.lu', 'fcvt.d.w', 'fcvt.d.wu', 'fcvt.d.l', 'fcvt.d.lu')
def _fcvtif(c, ins, f):
    it = ins.name.split('.')[2]; d = f['d']; ty = ty_(d)
    a = X(c, f['rs1'])
    if it in ('w', 'wu'): a = c.v(f'{"sext" if it == "w" else "zext"} i32 {c.trunc(a, "i32")} to i64')
    sg = it in ('w', 'l')
    exact = it in ('w', 'wu') and d               # a 32-bit integer always fits a double
    if f['rm'] == 7 or exact: r = c.v(f'{"sitofp" if sg else "uitofp"} i64 {a} to {ty}')
    else:
        if f['rm'] > 4: raise core.Unlifted(f'riscv64 {ins.name} with reserved rounding mode {f["rm"]}')
        r = c.call(ty, 'rv_cvt_d' if d else 'rv_cvt_s', [f'i32 {1 if sg else 0}', f'i32 {f["rm"]}', f'i64 {a}'])
    fset(c, f['rd'], r, d)


@sem('fmv.x.w', 'fmv.x.d', 'fmv.w.x', 'fmv.d.x')
def _fmv(c, ins, f):
    n = ins.name
    if n == 'fmv.x.d': W(c, f['rd'], c.cl('i64', OFF_F + 8 * f['rs1']))
    elif n == 'fmv.x.w': W(c, f['rd'], c.sext('i32', c.trunc(c.cl('i64', OFF_F + 8 * f['rs1']), 'i32')))
    elif n == 'fmv.d.x': c.cs('i64', OFF_F + 8 * f['rd'], X(c, f['rs1']))
    else: c.cs('i64', OFF_F + 8 * f['rd'], c.v(f'or i64 {c.zext("i32", c.trunc(X(c, f["rs1"]), "i32"))}, -4294967296'))


# ---------------------------------------------------------------- the frame's interface (as la64's)
def disassemble(path, bias):
    """(address, name, Insn) for every instruction of the executable segments, at the moved addresses"""
    data = open(path, 'rb').read()
    segs, etype, entry, loads = core.exec_ranges(data)
    starts = core.fde_starts(data) | {v for v, _ in core.symbol_starts(data)} | {entry}
    starts |= core.stub_starts(data)
    STARTS.update(x + bias for x in starts)
    out = core.sweep(sys_mod, data, bias, restarts=starts)
    if etype == 2 and bias:
        # a lui names the upper part of an address whose low 12 bits (signed) come from the next instruction: the
        # window is the program's span widened by 2 KB each way
        lo = (min(v for v, _ in loads) & ~0xfff) - 0x800; hi = ((max(v + m for v, m in loads) + 0xfff) & ~0xfff) + 0x800
        for _, n, i in out:
            if n == 'lui': i.f['move'] = (lo, hi, bias)
    return out


def code_pointers(insns, at):
    """code addresses the instructions compute: auipc + addi on the same register (lla), auipc alone, and auipc +
    jalr (a call or tail call out of a +-2 KB reach of jal: the far form `call` and every call into a PLT stub)"""
    out, hi = set(), {}
    for a, n, i in insns:
        if n in DATA: continue
        f = i.f
        if n == 'auipc':
            hi[f['rd']] = (a + f['imm']) & core.M64
            if hi[f['rd']] in at: out.add(hi[f['rd']])
            continue
        if n in ('addi', 'jalr') and f.get('rs1') in hi:
            v = (hi[f['rs1']] + f['imm']) & core.M64
            if v in at: out.add(v)
        rd = f.get('rd')
        if rd is not None: hi.pop(rd, None)
        if i.kind != 'seq': hi.clear()
    return out


# every function start the disassembled files describe (FDEs, symbols), at moved addresses: region starts
STARTS = set()


def lift(insns, seeds, entry, arch, shard=40000, tab='la_entries'):
    return core.lift(sys_mod, insns, seeds, entry, arch, shard=shard, tab=tab, extra_starts=STARTS)


R_RELATIVE, R_IRELATIVE = 3, 58


def image(e, data):
    return core.image(e, data, R_RELATIVE, R_IRELATIVE)


def cflags(arch):
    return []


import sys as _sys
sys_mod = _sys.modules[__name__]
