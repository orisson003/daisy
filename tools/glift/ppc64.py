"""ppc64.py: ppc64le (ELFv2) Linux code -> LLVM IR over linux/pp_cpu.h (docs/LINUX.md 1b, tools/glift/core.py).

The user instruction set of ISA 2.07 (POWER8), the level Debian's ppc64el is built for: fixed point with CR, XER (SO,
OV, CA), LR and CTR; the branch unit with every BO form (CTR decrement, condition, both, hints ignored); load and store
in every width, update and byte-reversed form; larx/stcx.; the floating-point unit; AltiVec (VMX) and VSX. Integer,
branch, condition-register and scalar floating-point instructions are lifted to IR here; vector and VSX instructions
call small C functions on the register file (linux/pp_vec.c), which keeps the 128-bit registers in memory. The CPU the
program is told about (AT_HWCAP, AT_HWCAP2 below) is exactly this: POWER8 with AltiVec and VSX, no POWER9 or later
instructions, no decimal floating point, no transactional memory and no vector crypto - so glibc's ifuncs pick the
POWER8 and POWER7 variants, never one that would reach an instruction lifted only by name.

Registers: r0-r31, LR, CTR, CR0-CR7 (four bits each: LT GT EQ SO) and XER's SO, OV and CA live in SSA values inside a
region; FPRs are doubleword 0 of VSR0-31 and, with the VRs (VSR32-63), stay in la_cpu. A VSR is stored as the 128-bit
value of the register (big-endian element numbering: element 0 is the most significant), little-endian in memory: so a
VR's bytes in la_cpu are exactly what stvx writes in little-endian mode, and FPR n's double sits at byte 8 of VSR n.

The system call (sc) answers in r3 with CR0.SO set on an error (linux/la_rt.c); the thread pointer is r13 (the TCB
ends 0x7000 below it, as glibc lays it out itself)."""
import struct

try:
    from . import core
except ImportError:
    import core

NAME, PFX, MIN = 'ppc64le', 'pp', 4
OFF_R, OFF_PC, OFF_LR, OFF_CTR, OFF_CR = 0, 256, 264, 272, 280
OFF_SO, OFF_OV, OFF_CA, OFF_FPSCR, OFF_VSCR, OFF_VRSAVE, OFF_RES, OFF_VSR, CPU_SIZE = 288, 289, 290, 296, 300, 304, 312, 352, 1376
REGS = {f'r{i}': (OFF_R + 8 * i, 'i64') for i in range(32)}
REGS.update(lr=(OFF_LR, 'i64'), ctr=(OFF_CTR, 'i64'), so=(OFF_SO, 'i8'), ov=(OFF_OV, 'i8'), ca=(OFF_CA, 'i8'))
REGS.update({f'cr{i}': (OFF_CR + i, 'i8') for i in range(8)})
DATA = core.DATA
# asm/cputable.h: PPC_FEATURE_32 | 64 | HAS_ALTIVEC | HAS_FPU | HAS_MMU | ARCH_2_05 | ARCH_2_06 | POWER6_EXT? no |
# HAS_VSX | TRUE_LE | ICACHE_SNOOP; HWCAP2: ARCH_2_07 | ISEL | TAR? no
ALIGN = 4          # every instruction is a word on a word boundary (core.sweep restarts only there)
HWCAP = 0x80000000 | 0x40000000 | 0x10000000 | 0x08000000 | 0x04000000 | 0x00001000 | 0x00000100 | 0x00000080 | 0x00000002 | 0x00002000
HWCAP2 = 0x80000000 | 0x08000000
FPR = lambda n: OFF_VSR + 16 * n + 8           # doubleword 0 of VSR n: the floating-point register

DECL = [f'declare {t} @llvm.{n}.{s}({", ".join([t] * a)})' for n, a in (('fma', 3), ('sqrt', 1), ('rint', 1), ('trunc', 1),
        ('floor', 1), ('ceil', 1), ('round', 1), ('fabs', 1)) for t, s in (('double', 'f64'), ('float', 'f32'))] + \
       [f'declare {t} @llvm.{n}.{t}({t}, i1)' for n in ('ctlz', 'cttz') for t in ('i64', 'i32')] + \
       [f'declare {t} @llvm.ctpop.{t}({t})' for t in ('i64', 'i32', 'i8')] + \
       [f'declare {t} @llvm.fshl.{t}({t}, {t}, {t})' for t in ('i64', 'i32')] + \
       ['declare i64 @llvm.bswap.i64(i64)', 'declare i32 @llvm.bswap.i32(i32)', 'declare i16 @llvm.bswap.i16(i16)'] + \
       [f'declare {i} @llvm.fpto{s}i.sat.{i}.f64(double)' for s in ('s', 'u') for i in ('i64', 'i32')] + \
       ['declare void @pp_vx(ptr, i32, i32, i32, i32, i32)', 'declare void @pp_vmem(ptr, i32, i32, i64)',
        'declare i64 @pp_bpermd(i64, i64)', 'declare i64 @pp_mffs(ptr)', 'declare void @pp_mtfsf(ptr, i32, i64)',
        'declare i64 @pp_timebase()', 'declare i64 @pp_vsx_gpr(ptr, i32, i32, i64, i64)']


def sx(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


def mask64(mb, me):
    """the 64-bit mask from big-endian bit mb to bit me (wrapping when mb > me)"""
    a = ((1 << 64) - 1) >> mb
    b = (((1 << 64) - 1) << (63 - me)) & core.M64
    return (a & b) if mb <= me else (a | b)


def I(addr, name, kind='seq', **f):
    return core.Insn(addr, 4, name, kind, **f)


# ---------------------------------------------------------------- vector and VSX tables
# each entry: name -> (helper op number, operand form); linux/pp_vec.c switches on the op. Forms: 'abc' t,a,b,c
# registers; 'vab' VRs; 'xab' VSRs; 'imm' etc. The numbers are this file's and pp_vec.c's alone (generated into
# linux/pp_vec_ops.h by tools/elf2mac.py gen-header).
VX = {   # AltiVec VX form, 11-bit XO (w & 0x7ff); every entry read back from llvm-mc's encoding
    0: 'vaddubm', 2: 'vmaxub', 4: 'vrlb', 8: 'vmuloub', 10: 'vaddfp', 12: 'vmrghb', 14: 'vpkuhum', 64: 'vadduhm', 66: 'vmaxuh',
    68: 'vrlh', 72: 'vmulouh', 74: 'vsubfp', 76: 'vmrghh', 78: 'vpkuwum', 128: 'vadduwm', 130: 'vmaxuw', 132: 'vrlw', 136:
    'vmulouw', 137: 'vmuluwm', 140: 'vmrghw', 142: 'vpkuhus', 192: 'vaddudm', 194: 'vmaxud', 196: 'vrld', 206: 'vpkuwus', 256:
    'vadduqm', 258: 'vmaxsb', 260: 'vslb', 264: 'vmulosb', 266: 'vrefp', 268: 'vmrglb', 270: 'vpkshus', 322: 'vmaxsh', 324:
    'vslh', 328: 'vmulosh', 330: 'vrsqrtefp', 332: 'vmrglh', 334: 'vpkswus', 384: 'vaddcuw', 386: 'vmaxsw', 388: 'vslw', 392:
    'vmulosw', 394: 'vexptefp', 396: 'vmrglw', 398: 'vpkshss', 450: 'vmaxsd', 452: 'vsl', 458: 'vlogefp', 462: 'vpkswss', 512:
    'vaddubs', 514: 'vminub', 516: 'vsrb', 520: 'vmuleub', 522: 'vrfin', 524: 'vspltb', 526: 'vupkhsb', 576: 'vadduhs', 578:
    'vminuh', 580: 'vsrh', 584: 'vmuleuh', 586: 'vrfiz', 588: 'vsplth', 590: 'vupkhsh', 640: 'vadduws', 642: 'vminuw', 644:
    'vsrw', 648: 'vmuleuw', 650: 'vrfip', 652: 'vspltw', 654: 'vupklsb', 706: 'vminud', 708: 'vsr', 714: 'vrfim', 718:
    'vupklsh', 768: 'vaddsbs', 770: 'vminsb', 772: 'vsrab', 776: 'vmulesb', 778: 'vcfux', 780: 'vspltisb', 832: 'vaddshs', 834:
    'vminsh', 836: 'vsrah', 840: 'vmulesh', 842: 'vcfsx', 844: 'vspltish', 896: 'vaddsws', 898: 'vminsw', 900: 'vsraw', 904:
    'vmulesw', 906: 'vctuxs', 908: 'vspltisw', 962: 'vminsd', 964: 'vsrad', 970: 'vctsxs', 1024: 'vsububm', 1026: 'vavgub',
    1028: 'vand', 1034: 'vmaxfp', 1036: 'vslo', 1088: 'vsubuhm', 1090: 'vavguh', 1092: 'vandc', 1098: 'vminfp', 1100: 'vsro',
    1102: 'vpkudum', 1152: 'vsubuwm', 1154: 'vavguw', 1156: 'vor', 1216: 'vsubudm', 1220: 'vxor', 1230: 'vpkudus', 1280:
    'vsubuqm', 1282: 'vavgsb', 1284: 'vnor', 1292: 'vgbbd', 1346: 'vavgsh', 1348: 'vorc', 1356: 'vbpermq', 1358: 'vpksdus',
    1408: 'vsubcuw', 1410: 'vavgsw', 1412: 'vnand', 1476: 'vsld', 1486: 'vpksdss', 1536: 'vsububs', 1540: 'mfvscr', 1544:
    'vsum4ubs', 1600: 'vsubuhs', 1604: 'mtvscr', 1608: 'vsum4shs', 1614: 'vupkhsw', 1664: 'vsubuws', 1668: 'veqv', 1672:
    'vsum2sws', 1676: 'vmrgow', 1732: 'vsrd', 1742: 'vupklsw', 1792: 'vsubsbs', 1794: 'vclzb', 1795: 'vpopcntb', 1800:
    'vsum4sbs', 1856: 'vsubshs', 1858: 'vclzh', 1859: 'vpopcnth', 1920: 'vsubsws', 1922: 'vclzw', 1923: 'vpopcntw', 1928:
    'vsumsws', 1932: 'vmrgew', 1986: 'vclzd', 1987: 'vpopcntd'
}
VA = {   # VA form, 6-bit XO
    32: 'vmhaddshs', 33: 'vmhraddshs', 34: 'vmladduhm', 36: 'vmsumubm', 37: 'vmsummbm', 38: 'vmsumuhm', 39: 'vmsumuhs', 40:
    'vmsumshm', 41: 'vmsumshs', 42: 'vsel', 43: 'vperm', 44: 'vsldoi', 45: 'vpermxor', 46: 'vmaddfp', 47: 'vnmsubfp', 60:
    'vaddeuqm', 61: 'vaddecuq', 62: 'vsubeuqm', 63: 'vsubecuq'
}
VC = {   # VC form (compares), 10-bit XO, Rc at bit 21
    6: 'vcmpequb', 70: 'vcmpequh', 134: 'vcmpequw', 198: 'vcmpeqfp', 199: 'vcmpequd', 454: 'vcmpgefp', 518: 'vcmpgtub', 582:
    'vcmpgtuh', 646: 'vcmpgtuw', 710: 'vcmpgtfp', 711: 'vcmpgtud', 774: 'vcmpgtsb', 838: 'vcmpgtsh', 902: 'vcmpgtsw', 966:
    'vcmpbfp', 967: 'vcmpgtsd'
}
# POWER9 and later: decoded so the stop names them; never reached by a program told it runs on POWER8
VX_P9 = {   # POWER9 vector forms, by the 11-bit field
    7: 'vcmpneb', 71: 'vcmpneh', 135: 'vcmpnew', 263: 'vcmpnezb', 327: 'vcmpnezh', 391: 'vcmpnezw', 1027: 'vabsdub', 1091:
    'vabsduh', 1155: 'vabsduw', 1484: 'vbpermd', 1538: 'vctzlsbb', 1549: 'vextublx', 1805: 'vextubrx'
}
XX3 = {   # VSX XX3, 8-bit XO ((w >> 3) & 0xff; the compares' Rc is its top bit); read back from llvm-mc
    0x00: 'xsaddsp', 0x01: 'xsmaddasp', 0x08: 'xssubsp', 0x09: 'xsmaddmsp', 0x10: 'xsmulsp', 0x11: 'xsmsubasp', 0x12: 'xxmrghw',
    0x18: 'xsdivsp', 0x19: 'xsmsubmsp', 0x20: 'xsadddp', 0x21: 'xsmaddadp', 0x23: 'xscmpudp', 0x28: 'xssubdp', 0x29:
    'xsmaddmdp', 0x2b: 'xscmpodp', 0x30: 'xsmuldp', 0x31: 'xsmsubadp', 0x32: 'xxmrglw', 0x38: 'xsdivdp', 0x39: 'xsmsubmdp',
    0x40: 'xvaddsp', 0x41: 'xvmaddasp', 0x43: 'xvcmpeqsp', 0x48: 'xvsubsp', 0x49: 'xvmaddmsp', 0x4b: 'xvcmpgtsp', 0x50:
    'xvmulsp', 0x51: 'xvmsubasp', 0x53: 'xvcmpgesp', 0x58: 'xvdivsp', 0x59: 'xvmsubmsp', 0x60: 'xvadddp', 0x61: 'xvmaddadp',
    0x63: 'xvcmpeqdp', 0x68: 'xvsubdp', 0x69: 'xvmaddmdp', 0x6b: 'xvcmpgtdp', 0x70: 'xvmuldp', 0x71: 'xvmsubadp', 0x73:
    'xvcmpgedp', 0x78: 'xvdivdp', 0x79: 'xvmsubmdp', 0x81: 'xsnmaddasp', 0x82: 'xxland', 0x89: 'xsnmaddmsp', 0x8a: 'xxlandc',
    0x91: 'xsnmsubasp', 0x92: 'xxlor', 0x99: 'xsnmsubmsp', 0x9a: 'xxlxor', 0xa0: 'xsmaxdp', 0xa1: 'xsnmaddadp', 0xa2: 'xxlnor',
    0xa8: 'xsmindp', 0xa9: 'xsnmaddmdp', 0xaa: 'xxlorc', 0xb0: 'xscpsgndp', 0xb1: 'xsnmsubadp', 0xb2: 'xxlnand', 0xb9:
    'xsnmsubmdp', 0xba: 'xxleqv', 0xc0: 'xvmaxsp', 0xc1: 'xvnmaddasp', 0xc3: 'xvcmpeqsp.', 0xc8: 'xvminsp', 0xc9: 'xvnmaddmsp',
    0xcb: 'xvcmpgtsp.', 0xd0: 'xvcpsgnsp', 0xd1: 'xvnmsubasp', 0xd3: 'xvcmpgesp.', 0xd9: 'xvnmsubmsp', 0xe0: 'xvmaxdp', 0xe1:
    'xvnmaddadp', 0xe3: 'xvcmpeqdp.', 0xe8: 'xvmindp', 0xe9: 'xvnmaddmdp', 0xeb: 'xvcmpgtdp.', 0xf0: 'xvcpsgndp', 0xf1:
    'xvnmsubadp', 0xf3: 'xvcmpgedp.', 0xf9: 'xvnmsubmdp'
}
XX2 = {   # VSX XX2, 9-bit XO ((w >> 2) & 0x1ff); read back from llvm-mc
    0x00a: 'xsrsqrtesp', 0x00b: 'xssqrtsp', 0x01a: 'xsresp', 0x048: 'xscvdpuxws', 0x049: 'xsrdpi', 0x04a: 'xsrsqrtedp', 0x04b:
    'xssqrtdp', 0x058: 'xscvdpsxws', 0x059: 'xsrdpiz', 0x05a: 'xsredp', 0x069: 'xsrdpip', 0x06b: 'xsrdpic', 0x079: 'xsrdpim',
    0x088: 'xvcvspuxws', 0x089: 'xvrspi', 0x08a: 'xvrsqrtesp', 0x08b: 'xvsqrtsp', 0x098: 'xvcvspsxws', 0x099: 'xvrspiz', 0x09a:
    'xvresp', 0x0a8: 'xvcvuxwsp', 0x0a9: 'xvrspip', 0x0ab: 'xvrspic', 0x0b8: 'xvcvsxwsp', 0x0b9: 'xvrspim', 0x0c8: 'xvcvdpuxws',
    0x0c9: 'xvrdpi', 0x0ca: 'xvrsqrtedp', 0x0cb: 'xvsqrtdp', 0x0d8: 'xvcvdpsxws', 0x0d9: 'xvrdpiz', 0x0da: 'xvredp', 0x0e8:
    'xvcvuxwdp', 0x0e9: 'xvrdpip', 0x0eb: 'xvrdpic', 0x0f8: 'xvcvsxwdp', 0x0f9: 'xvrdpim', 0x109: 'xscvdpsp', 0x10b:
    'xscvdpspn', 0x119: 'xsrsp', 0x128: 'xscvuxdsp', 0x138: 'xscvsxdsp', 0x148: 'xscvdpuxds', 0x149: 'xscvspdp', 0x14b:
    'xscvspdpn', 0x158: 'xscvdpsxds', 0x159: 'xsabsdp', 0x168: 'xscvuxddp', 0x169: 'xsnabsdp', 0x178: 'xscvsxddp', 0x179:
    'xsnegdp', 0x189: 'xvcvdpsp', 0x199: 'xvabssp', 0x1a9: 'xvnabssp', 0x1b9: 'xvnegsp', 0x1c8: 'xvcvdpuxds', 0x1c9: 'xvcvspdp',
    0x1d8: 'xvcvdpsxds', 0x1d9: 'xvabsdp', 0x1e8: 'xvcvuxddp', 0x1e9: 'xvnabsdp', 0x1f8: 'xvcvsxddp', 0x1f9: 'xvnegdp'
}
VMEM = {   # op 31 X-form vector loads/stores, 10-bit XO: name, mem
    103: 'lvx', 359: 'lvxl', 231: 'stvx', 487: 'stvxl', 7: 'lvebx', 39: 'lvehx', 71: 'lvewx', 135: 'stvebx', 167: 'stvehx',
    199: 'stvewx', 844: 'lxvd2x', 780: 'lxvw4x', 332: 'lxvdsx', 588: 'lxsdx', 76: 'lxsiwax', 12: 'lxsiwzx', 524: 'lxsspx',
    972: 'stxvd2x', 908: 'stxvw4x', 716: 'stxsdx', 140: 'stxsiwx', 652: 'stxsspx', 268: 'lxvx', 396: 'stxvx',
}
VEC_NAMES = sorted(set(VX.values()) | set(VA.values()) | set(VC.values()) | {n + '.' for n in VC.values()} | set(XX3.values()) |
                   set(XX2.values()) | set(VMEM.values()) | {'xxsel', 'xxpermdi', 'xxsldwi', 'xxspltw', 'xxspltib', 'lvsl', 'lvsr',
                                                              'lxv', 'stxv', 'lxsd', 'stxsd', 'lxssp', 'stxssp'})
VEC_OP = {n: k for k, n in enumerate(VEC_NAMES)}


def decode(b, o, addr):
    if o + 4 > len(b): return None
    w, = struct.unpack_from('<I', b, o)
    return decode32(w, addr)


def decode32(w, addr):
    op = w >> 26
    rt, ra, rb = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
    rc = w & 1
    d = sx(w & 0xffff, 16)
    if w == 0: return None
    if op == 18:
        li = sx(w & 0x03fffffc, 26); aa, lk = (w >> 1) & 1, w & 1
        t = (li if aa else addr + li) & core.M64
        return I(addr, 'b', 'call' if lk else 'jump', target=t, lk=lk)
    if op == 16:
        bo, bi, bd, aa, lk = rt, ra, sx(w & 0xfffc, 16), (w >> 1) & 1, w & 1
        t = (bd if aa else addr + bd) & core.M64
        always = (bo & 0x14) == 0x14
        if lk and t == addr + 4 and always: return I(addr, 'bcl', bo=bo, bi=bi, lk=1, link_only=1)   # the get-pc idiom
        kind = ('call' if lk else 'jump') if always else ('ccall' if lk else 'cond')
        return I(addr, 'bc', kind, target=t, bo=bo, bi=bi, lk=lk)
    if op == 19:
        xo = (w >> 1) & 0x3ff
        bo, bi, lk = rt, ra, w & 1
        always = (bo & 0x14) == 0x14
        if xo == 16:
            kind = ('icall' if lk else 'ret') if always else ('cicall' if lk else 'cret')
            return I(addr, 'bclr', kind, bo=bo, bi=bi, lk=lk)
        if xo == 528:
            if not bo & 4: return None                 # bcctr may not decrement CTR (an invalid form)
            kind = ('icall' if lk else 'ijump') if always else ('cicall' if lk else 'cijump')
            return I(addr, 'bcctr', kind, bo=bo, bi=bi, lk=lk)
        if xo == 0: return I(addr, 'mcrf', bf=rt >> 2, bfa=ra >> 2)
        crops = {33: 'crnor', 129: 'crandc', 193: 'crxor', 225: 'crnand', 257: 'crand', 289: 'creqv', 417: 'crorc', 449: 'cror'}
        if xo in crops: return I(addr, crops[xo], bt=rt, ba=ra, bb=rb)
        if xo == 150: return I(addr, 'isync')
        if xo == 2: return I(addr, 'addpcis', why_p9=1)
        return None
    if op == 17 and (w & 2): return I(addr, 'sc', 'sys') if not (w >> 5) & 0x7f else None
    if op == 17 and (w & 1): return I(addr, 'scv', 'bad', why='scv (the POWER9 system call vectored)')
    if op in (14, 15): return I(addr, 'addi' if op == 14 else 'addis', rt=rt, ra=ra, imm=d)
    if op == 12: return I(addr, 'addic', rt=rt, ra=ra, imm=d)
    if op == 13: return I(addr, 'addic.', rt=rt, ra=ra, imm=d)
    if op == 8: return I(addr, 'subfic', rt=rt, ra=ra, imm=d)
    if op == 7: return I(addr, 'mulli', rt=rt, ra=ra, imm=d)
    if op == 11: return I(addr, 'cmpi', bf=rt >> 2, l=rt & 1, ra=ra, imm=d)
    if op == 10: return I(addr, 'cmpli', bf=rt >> 2, l=rt & 1, ra=ra, imm=w & 0xffff)
    if op in (24, 25, 26, 27, 28, 29):
        return I(addr, ('ori', 'oris', 'xori', 'xoris', 'andi.', 'andis.')[op - 24], rs=rt, ra=ra, imm=w & 0xffff)
    if op == 3: return I(addr, 'twi', 'ctrap' if rt != 31 else 'trap', to=rt, ra=ra, imm=d, w=1)
    if op == 2: return I(addr, 'tdi', 'ctrap' if rt != 31 else 'trap', to=rt, ra=ra, imm=d, w=0)
    if op in (20, 21, 23):
        return I(addr, {20: 'rlwimi', 21: 'rlwinm', 23: 'rlwnm'}[op], rs=rt, ra=ra, sh=rb, mb=(w >> 6) & 31, me=(w >> 1) & 31, rc=rc)
    if op == 30:
        sh = rb | (((w >> 1) & 1) << 5)
        m6 = (w >> 5) & 0x3f; m = ((m6 & 1) << 5) | (m6 >> 1)
        x3 = (w >> 2) & 7
        if x3 < 4: return I(addr, ('rldicl', 'rldicr', 'rldic', 'rldimi')[x3], rs=rt, ra=ra, sh=sh, m=m, rc=rc)
        x4 = (w >> 1) & 0xf
        if x4 in (8, 9): return I(addr, 'rldcl' if x4 == 8 else 'rldcr', rs=rt, ra=ra, rb=rb, m=m, rc=rc)
        return None
    # loads and stores, D form
    DL = {32: ('lwz', 'i32', 0, 0), 33: ('lwzu', 'i32', 0, 1), 34: ('lbz', 'i8', 0, 0), 35: ('lbzu', 'i8', 0, 1),
          40: ('lhz', 'i16', 0, 0), 41: ('lhzu', 'i16', 0, 1), 42: ('lha', 'i16', 1, 0), 43: ('lhau', 'i16', 1, 1)}
    DS_ = {36: ('stw', 'i32', 0), 37: ('stwu', 'i32', 1), 38: ('stb', 'i8', 0), 39: ('stbu', 'i8', 1), 44: ('sth', 'i16', 0), 45: ('sthu', 'i16', 1)}
    if op in DL:
        n, ty, sg, up = DL[op]
        if up and (ra == 0 or ra == rt): return None
        return I(addr, n, mem=True, rt=rt, ra=ra, imm=d, ty=ty, sg=sg, up=up)
    if op in DS_:
        n, ty, up = DS_[op]
        if up and ra == 0: return None
        return I(addr, n, mem=True, rs=rt, ra=ra, imm=d, ty=ty, up=up)
    if op in (46, 47): return I(addr, 'lmw' if op == 46 else 'stmw', mem=True, rt=rt, ra=ra, imm=d)
    if op in (48, 49, 50, 51, 52, 53, 54, 55):
        n = ('lfs', 'lfsu', 'lfd', 'lfdu', 'stfs', 'stfsu', 'stfd', 'stfdu')[op - 48]
        return I(addr, n, mem=True, ft=rt, ra=ra, imm=d, up=op & 1)
    if op in (58, 62):
        x = w & 3; ds = sx(w & 0xfffc, 16)
        if op == 58 and x < 3:
            n = ('ld', 'ldu', 'lwa')[x]
            if x == 1 and (ra == 0 or ra == rt): return None
            return I(addr, n, mem=True, rt=rt, ra=ra, imm=ds, ty='i64' if x != 2 else 'i32', sg=1, up=x == 1)
        if op == 62 and x < 2:
            if x == 1 and ra == 0: return None
            return I(addr, 'stdu' if x else 'std', mem=True, rs=rt, ra=ra, imm=ds, ty='i64', up=x)
        return None
    if op == 57:
        x = w & 3; ds = sx(w & 0xfffc, 16)
        if x in (2, 3): return I(addr, 'lxsd' if x == 2 else 'lxssp', mem=True, vt=32 + rt, ra=ra, imm=ds)
        return None
    if op == 61:
        x = w & 3; ds = sx(w & 0xfffc, 16)
        if x in (2, 3): return I(addr, 'stxsd' if x == 2 else 'stxssp', mem=True, vt=32 + rt, ra=ra, imm=ds)
        if x == 1 and (w & 7) in (1, 5):
            dq = sx(w & 0xfff0, 16); vt = rt | (((w >> 3) & 1) << 5)
            return I(addr, 'lxv' if (w & 7) == 1 else 'stxv', mem=True, vt=vt, ra=ra, imm=dq)
        return None
    if op == 31: return decode31(w, addr, rt, ra, rb, rc)
    if op in (59, 63): return decode_fp(w, addr, op, rt, ra, rb, rc)
    if op == 4: return decode_vmx(w, addr, rt, ra, rb, rc)
    if op == 60: return decode_vsx(w, addr)
    return None


XO9 = {266: 'add', 10: 'addc', 138: 'adde', 234: 'addme', 202: 'addze', 40: 'subf', 8: 'subfc', 136: 'subfe', 232: 'subfme',
       200: 'subfze', 104: 'neg', 235: 'mullw', 233: 'mulld', 75: 'mulhw', 11: 'mulhwu', 73: 'mulhd', 9: 'mulhdu',
       491: 'divw', 459: 'divwu', 489: 'divd', 457: 'divdu', 427: 'divwe', 395: 'divweu', 425: 'divde', 393: 'divdeu'}
LOGIC = {28: 'and', 60: 'andc', 444: 'or', 412: 'orc', 316: 'xor', 476: 'nand', 124: 'nor', 284: 'eqv'}
XL = {23: ('lwzx', 'i32', 0, 0), 55: ('lwzux', 'i32', 0, 1), 87: ('lbzx', 'i8', 0, 0), 119: ('lbzux', 'i8', 0, 1),
      279: ('lhzx', 'i16', 0, 0), 311: ('lhzux', 'i16', 0, 1), 343: ('lhax', 'i16', 1, 0), 375: ('lhaux', 'i16', 1, 1),
      21: ('ldx', 'i64', 0, 0), 53: ('ldux', 'i64', 0, 1), 341: ('lwax', 'i32', 1, 0), 373: ('lwaux', 'i32', 1, 1)}
XS = {151: ('stwx', 'i32', 0), 183: ('stwux', 'i32', 1), 215: ('stbx', 'i8', 0), 247: ('stbux', 'i8', 1), 407: ('sthx', 'i16', 0),
      439: ('sthux', 'i16', 1), 149: ('stdx', 'i64', 0), 181: ('stdux', 'i64', 1)}
XBR = {532: ('ldbrx', 'i64', 'l'), 534: ('lwbrx', 'i32', 'l'), 790: ('lhbrx', 'i16', 'l'), 660: ('stdbrx', 'i64', 's'),
       662: ('stwbrx', 'i32', 's'), 918: ('sthbrx', 'i16', 's')}
XF = {535: ('lfsx', 0), 567: ('lfsux', 1), 599: ('lfdx', 0), 631: ('lfdux', 1), 663: ('stfsx', 0), 695: ('stfsux', 1),
      727: ('stfdx', 0), 759: ('stfdux', 1), 983: ('stfiwx', 0), 855: ('lfiwax', 0), 887: ('lfiwzx', 0)}
LARX = {20: ('lwarx', 'i32'), 84: ('ldarx', 'i64'), 52: ('lbarx', 'i8'), 116: ('lharx', 'i16')}
STCX = {150: ('stwcx.', 'i32'), 214: ('stdcx.', 'i64'), 694: ('stbcx.', 'i8'), 726: ('sthcx.', 'i16')}


def decode31(w, addr, rt, ra, rb, rc):
    xo = (w >> 1) & 0x3ff
    x9 = (w >> 1) & 0x1ff
    if x9 in XO9 and xo not in (LOGIC.keys() | XL.keys() | XS.keys()):
        oe = (w >> 10) & 1
        return I(addr, XO9[x9], rt=rt, ra=ra, rb=rb, oe=oe, rc=rc)
    if xo in LOGIC: return I(addr, LOGIC[xo], rs=rt, ra=ra, rb=rb, rc=rc)
    if xo in (0, 32): return I(addr, 'cmp' if xo == 0 else 'cmpl', bf=rt >> 2, l=rt & 1, ra=ra, rb=rb)
    if xo in XL:
        n, ty, sg, up = XL[xo]
        if up and (ra == 0 or ra == rt): return None
        return I(addr, n, mem=True, rt=rt, ra=ra, rb=rb, ty=ty, sg=sg, up=up)
    if xo in XS:
        n, ty, up = XS[xo]
        if up and ra == 0: return None
        return I(addr, n, mem=True, rs=rt, ra=ra, rb=rb, ty=ty, up=up)
    if xo in XBR:
        n, ty, ls = XBR[xo]
        return I(addr, n, mem=True, rt=rt, ra=ra, rb=rb, ty=ty, ls=ls)
    if xo in XF:
        n, up = XF[xo]
        return I(addr, n, mem=True, ft=rt, ra=ra, rb=rb, up=up)
    if xo in LARX: return I(addr, LARX[xo][0], mem=True, rt=rt, ra=ra, rb=rb, ty=LARX[xo][1])
    if xo in STCX and rc: return I(addr, STCX[xo][0], mem=True, rs=rt, ra=ra, rb=rb, ty=STCX[xo][1])
    if xo in VMEM:
        n = VMEM[xo]
        return I(addr, n, mem=True, vt=(32 + rt) if n.startswith(('lv', 'stv')) else (rt | ((w & 1) << 5)), ra=ra, rb=rb)
    if xo in (6, 38): return I(addr, 'lvsl' if xo == 6 else 'lvsr', vt=32 + rt, ra=ra, rb=rb)
    if xo in (954, 922, 986): return I(addr, {954: 'extsb', 922: 'extsh', 986: 'extsw'}[xo], rs=rt, ra=ra, rc=rc)
    if xo in (26, 58, 538, 570): return I(addr, {26: 'cntlzw', 58: 'cntlzd', 538: 'cnttzw', 570: 'cnttzd'}[xo], rs=rt, ra=ra, rc=rc)
    if xo in (122, 378, 506): return I(addr, {122: 'popcntb', 378: 'popcntw', 506: 'popcntd'}[xo], rs=rt, ra=ra)
    if xo == 508: return I(addr, 'cmpb', rs=rt, ra=ra, rb=rb)
    if xo == 252: return I(addr, 'bpermd', rs=rt, ra=ra, rb=rb)
    if xo in (24, 536, 792, 27, 539, 794):
        return I(addr, {24: 'slw', 536: 'srw', 792: 'sraw', 27: 'sld', 539: 'srd', 794: 'srad'}[xo], rs=rt, ra=ra, rb=rb, rc=rc)
    if xo == 824: return I(addr, 'srawi', rs=rt, ra=ra, sh=rb, rc=rc)
    if (w >> 2) & 0x1ff == 413: return I(addr, 'sradi', rs=rt, ra=ra, sh=rb | (((w >> 1) & 1) << 5), rc=rc)
    if (w >> 2) & 0x1ff == 445: return I(addr, 'extswsli', rs=rt, ra=ra, sh=rb | (((w >> 1) & 1) << 5), rc=rc)
    if (w >> 1) & 0x1f == 15: return I(addr, 'isel', rt=rt, ra=ra, rb=rb, bc=(w >> 6) & 31)
    if xo == 19:
        if (w >> 20) & 1: return I(addr, 'mfocrf', rt=rt, fxm=(w >> 12) & 0xff)
        return I(addr, 'mfcr', rt=rt)
    if xo == 144: return I(addr, 'mtcrf', rs=rt, fxm=(w >> 12) & 0xff)
    if xo in (339, 467, 371):
        spr = ra | (rb << 5)
        return I(addr, {339: 'mfspr', 467: 'mtspr', 371: 'mftb'}[xo], rt=rt, spr=spr)
    if xo in (4, 68):
        return I(addr, 'tw' if xo == 4 else 'td', 'trap' if rt == 31 else 'ctrap', to=rt, ra=ra, rb=rb, w=xo == 4)
    if xo == 598: return I(addr, 'sync')
    if xo == 854: return I(addr, 'eieio')
    if xo in (278, 246, 54, 86, 982, 22, 470, 750): return I(addr, 'dcbt')        # cache hints: nothing to do here
    if xo == 1014: return I(addr, 'dcbz', mem=True, ra=ra, rb=rb)
    if xo in (51, 115, 179, 211, 243, 307, 435, 403):
        n = {51: 'mfvsrd', 115: 'mfvsrwz', 179: 'mtvsrd', 211: 'mtvsrwa', 243: 'mtvsrwz', 307: 'mfvsrld', 435: 'mtvsrdd', 403: 'mtvsrws'}[xo]
        return I(addr, n, rt=rt, ra=ra, rb=rb, x=rt | ((w & 1) << 5))
    if xo in (269, 397, 301, 429): return I(addr, {269: 'lxvl', 397: 'stxvl', 301: 'lxvll', 429: 'stxvll'}[xo], 'bad', why='POWER9 lxvl/stxvl')
    if xo in (777, 779, 265, 267, 755, 128, 192, 224, 576, 512):
        return I(addr, {777: 'modsd', 779: 'modsw', 265: 'modud', 267: 'moduw', 755: 'darn', 128: 'setb', 192: 'cmprb', 224: 'cmpeqb',
                        576: 'mcrxrx', 512: 'mcrxr'}[xo], 'bad', why='a POWER9 instruction (the program was told it runs on POWER8)')
    return None


FPA = {18: 'fdiv', 20: 'fsub', 21: 'fadd', 22: 'fsqrt', 23: 'fsel', 24: 'fre', 25: 'fmul', 26: 'frsqrte', 28: 'fmsub', 29: 'fmadd',
       30: 'fnmsub', 31: 'fnmadd'}
FPX = {0: 'fcmpu', 32: 'fcmpo', 40: 'fneg', 72: 'fmr', 136: 'fnabs', 264: 'fabs', 8: 'fcpsgn', 12: 'frsp', 14: 'fctiw', 15: 'fctiwz',
       814: 'fctid', 815: 'fctidz', 846: 'fcfid', 942: 'fctidu', 943: 'fctiduz', 974: 'fcfidu', 142: 'fctiwu', 143: 'fctiwuz',
       392: 'frin', 424: 'friz', 456: 'frip', 488: 'frim', 583: 'mffs', 711: 'mtfsf', 134: 'mtfsfi', 70: 'mtfsb0', 38: 'mtfsb1',
       64: 'mcrfs'}


def decode_fp(w, addr, op, rt, ra, rb, rc):
    x5 = (w >> 1) & 0x1f
    fc = (w >> 6) & 31
    single = op == 59
    if x5 in FPA and (not single or x5 != 23):
        n = FPA[x5] + ('s' if single else '')
        return I(addr, n, ft=rt, fa=ra, fb=rb, fc=fc, rc=rc, single=single)
    xo = (w >> 1) & 0x3ff
    if single:
        if xo in (846, 974): return I(addr, 'fcfids' if xo == 846 else 'fcfidus', ft=rt, fb=rb, rc=rc, single=True)
        return None
    if xo in FPX:
        n = FPX[xo]
        if n == 'mffs' and ra not in (0, 24): return I(addr, 'mffs' + str(ra), 'bad', why='a POWER9 mffs form')
        return I(addr, n, ft=rt, fa=ra, fb=rb, bf=rt >> 2, rc=rc, flm=(w >> 17) & 0xff, l=(w >> 25) & 1, wbit=(w >> 16) & 1,
                 u=(w >> 12) & 15)
    return None


def decode_vmx(w, addr, vt, va, vb, rc):
    x11, x6, x10 = w & 0x7ff, w & 0x3f, w & 0x3ff
    if x6 in VA: return I(addr, VA[x6], vt=32 + vt, va=32 + va, vb=32 + vb, vc=32 + ((w >> 6) & 31), shb=(w >> 6) & 15)
    if x10 in VC: return I(addr, VC[x10] + ('.' if (w >> 10) & 1 else ''), vt=32 + vt, va=32 + va, vb=32 + vb, rc=(w >> 10) & 1)
    if x11 in VX: return I(addr, VX[x11], vt=32 + vt, va=32 + va, vb=32 + vb, uim=va, simm=sx(va, 5))
    if x10 in VX_P9 or x11 in VX_P9:
        return I(addr, VX_P9.get(x10) or VX_P9.get(x11), 'bad', why='a POWER9 vector instruction (the program was told it runs on POWER8)')
    return None


def decode_vsx(w, addr):
    t = ((w >> 21) & 31) | ((w & 1) << 5)
    a = ((w >> 16) & 31) | (((w >> 2) & 1) << 5)
    b = ((w >> 11) & 31) | (((w >> 1) & 1) << 5)
    if (w >> 4) & 3 == 3:
        c = ((w >> 6) & 31) | (((w >> 3) & 1) << 5)
        return I(addr, 'xxsel', vt=t, va=a, vb=b, vc=c)
    x8 = (w >> 3) & 0xff
    xpd = (w >> 3) & 0x1f            # XX3 with a 2-bit field: xxpermdi (01010), xxsldwi (00010)
    if xpd == 0x0a and not (w >> 10) & 1: return I(addr, 'xxpermdi', vt=t, va=a, vb=b, dm=(w >> 8) & 3)
    if xpd == 0x02 and not (w >> 10) & 1: return I(addr, 'xxsldwi', vt=t, va=a, vb=b, shw=(w >> 8) & 3)
    if x8 in XX3: return I(addr, XX3[x8], vt=t, va=a, vb=b, bf=(w >> 23) & 7)
    x9 = (w >> 2) & 0x1ff
    if x9 == 0xa4: return I(addr, 'xxspltw', vt=t, vb=b, uim=(w >> 16) & 3)
    if x9 == 0xb4 and ((w >> 19) & 3) == 0: return I(addr, 'xxspltib', vt=t, imm8=(w >> 11) & 0xff)
    if x9 in XX2: return I(addr, XX2[x9], vt=t, vb=b, bf=(w >> 23) & 7)
    return None




def ops_header():
    """linux/pp_vec_ops.h: the operation numbers pp_vx and pp_vmem switch on (tools/elf2mac.py gen-header writes it)"""
    cn = lambda n: 'PPV_' + n.replace('.', '_rc')
    return ('/* generated by tools/elf2mac.py gen-header from tools/glift/ppc64.py VEC_NAMES - do not edit */\n#pragma once\n'
            'enum {' + ''.join(f'\n    {cn(n)} = {k},' for k, n in enumerate(VEC_NAMES)) + f'\n    PPV_COUNT = {len(VEC_NAMES)}\n}};\n'
            'static const char *const ppv_names[PPV_COUNT] __attribute__((unused)) = {' + ''.join(f'\n    "{n}",' for n in VEC_NAMES) + '\n};\n')


# ---------------------------------------------------------------- semantics
def R(c, r): return c.g(f'r{r}')


def R0(c, r): return '0' if r == 0 else c.g(f'r{r}')        # (RA|0)


def W(c, r, v): c.s(f'r{r}', v)


def crw(c, v, bf):
    """CR field bf from a signed 64-bit result's compare with 0, and SO"""
    lt = c.zext('i1', c.v(f'icmp slt i64 {v}, 0'), 'i8')
    gt = c.zext('i1', c.v(f'icmp sgt i64 {v}, 0'), 'i8')
    eq = c.zext('i1', c.v(f'icmp eq i64 {v}, 0'), 'i8')
    so = c.g('so')
    x = c.v(f'or i8 {c.v(f"shl i8 {lt}, 3")}, {c.v(f"shl i8 {gt}, 2")}')
    x = c.v(f'or i8 {x}, {c.v(f"shl i8 {eq}, 1")}')
    c.s(f'cr{bf}', c.v(f'or i8 {x}, {so}'))


def rec(c, f, v):
    if f.get('rc'): crw(c, v, 0)


def crbit(c, bi):
    """CR bit bi (0 = CR0.LT) as i1"""
    fld = c.g(f'cr{bi >> 2}')
    return c.trunc(c.v(f'lshr i8 {fld}, {3 - (bi & 3)}'), 'i1', 'i8')


def setcrbit(c, bi, v1):
    fld = c.g(f'cr{bi >> 2}'); s = 3 - (bi & 3)
    cl = c.v(f'and i8 {fld}, {(~(1 << s)) & 0xff}')
    c.s(f'cr{bi >> 2}', c.v(f'or i8 {cl}, {c.v(f"shl i8 {c.zext("i1", v1, "i8")}, {s}")}'))


def ea(c, f):
    if 'rb' in f and 'imm' not in f: return c.v(f'add i64 {R0(c, f["ra"])}, {R(c, f["rb"])}')
    return c.v(f'add i64 {R0(c, f["ra"])}, {f["imm"]}')


def carry(c, a, b, cin='0'):
    """the carry out of a + b + cin (64-bit)"""
    s = c.v(f'add i128 {c.zext("i64", a, "i128")}, {c.zext("i64", b, "i128")}')
    if cin != '0': s = c.v(f'add i128 {s}, {c.zext("i8", cin, "i128")}')
    return c.trunc(c.v(f'lshr i128 {s}, 64'), 'i8', 'i128')


def emit(c, ins):
    h = SEM.get(ins.name)
    if h is None:
        if ins.name in VEC_OP: return vec(c, ins, ins.f)
        raise core.Unlifted(f'ppc64le {ins.name} has no semantics here')
    return h(c, ins, ins.f)


SEM = {}


def sem(*names):
    def d(fn):
        for x in names: SEM[x] = fn
        return fn
    return d


# -- branches
def bo_cond(c, f):
    """the BO/BI condition, decrementing CTR when BO asks (bcctr never does)"""
    bo, bi = f['bo'], f['bi']
    ok = 'true'
    if not bo & 4:
        ctr = c.v(f'sub i64 {c.g("ctr")}, 1'); c.s('ctr', ctr)
        z = c.v(f'icmp {"eq" if bo & 2 else "ne"} i64 {ctr}, 0')
        ok = z
    if not bo & 16:
        b = crbit(c, bi)
        cc = b if bo & 8 else c.v(f'xor i1 {b}, true')
        ok = cc if ok == 'true' else c.v(f'and i1 {ok}, {cc}')
    return ok


@sem('b')
def _b(c, ins, f):
    if f['lk']: c.s('lr', core.k(ins.addr + 4))


@sem('bcl')
def _bcl(c, ins, f): c.s('lr', core.k(ins.addr + 4))


@sem('bc')
def _bc(c, ins, f):
    cnd = bo_cond(c, f)
    if f['lk']: c.s('lr', core.k(ins.addr + 4))
    if ins.kind in ('cond', 'ccall'): return cnd if cnd != 'true' else c.v('icmp eq i64 0, 0')
    return None


@sem('bclr', 'bcctr')
def _bclr(c, ins, f):
    tgt = c.v(f'and i64 {c.g("lr" if ins.name == "bclr" else "ctr")}, -4')    # read before bclrl writes LR
    cnd = bo_cond(c, f) if ins.kind.startswith('c') else None
    if f['lk']: c.s('lr', core.k(ins.addr + 4))
    if cnd is None: return tgt
    return (cnd if cnd != 'true' else c.v('icmp eq i64 0, 0')), tgt


@sem('mcrf')
def _mcrf(c, ins, f): c.s(f'cr{f["bf"]}', c.g(f'cr{f["bfa"]}'))


@sem('crnor', 'crandc', 'crxor', 'crnand', 'crand', 'creqv', 'crorc', 'cror')
def _crop(c, ins, f):
    a, b = crbit(c, f['ba']), crbit(c, f['bb'])
    n = ins.name
    if n in ('crandc', 'crorc'): b = c.v(f'xor i1 {b}, true')
    base = {'crnor': 'or', 'crandc': 'and', 'crxor': 'xor', 'crnand': 'and', 'crand': 'and', 'creqv': 'xor', 'crorc': 'or', 'cror': 'or'}[n]
    v = c.v(f'{base} i1 {a}, {b}')
    if n in ('crnor', 'crnand', 'creqv'): v = c.v(f'xor i1 {v}, true')
    setcrbit(c, f['bt'], v)


@sem('isync', 'dcbt')
def _nop(c, ins, f): pass


@sem('sync', 'eieio')
def _sync(c, ins, f): c.e('fence seq_cst')


@sem('sc')
def _sc(c, ins, f): return None


# -- fixed point
@sem('addi', 'addis')
def _addi(c, ins, f):
    imm = f['imm'] << (16 if ins.name == 'addis' else 0)
    W(c, f['rt'], c.v(f'add i64 {R0(c, f["ra"])}, {imm}'))


@sem('addic', 'addic.')
def _addic(c, ins, f):
    a = R(c, f['ra'])
    v = c.v(f'add i64 {a}, {f["imm"]}')
    c.s('ca', carry(c, a, core.k(f['imm'])))
    W(c, f['rt'], v)
    if ins.name == 'addic.': crw(c, v, 0)


@sem('subfic')
def _subfic(c, ins, f):
    a = R(c, f['ra']); na = c.v(f'xor i64 {a}, -1')
    v = c.v(f'sub i64 {f["imm"]}, {a}')
    c.s('ca', carry(c, na, core.k(f['imm']), '1'))
    W(c, f['rt'], v)


@sem('mulli')
def _mulli(c, ins, f): W(c, f['rt'], c.v(f'mul i64 {R(c, f["ra"])}, {f["imm"]}'))


def cmp(c, bf, a, b, signed, l):
    if not l:
        a = c.v(f'{"sext" if signed else "zext"} i32 {c.trunc(a, "i32")} to i64')
        b = c.v(f'{"sext" if signed else "zext"} i32 {c.trunc(b, "i32")} to i64') if not b.lstrip('-').isdigit() else b
    p = 's' if signed else 'u'
    lt = c.zext('i1', c.v(f'icmp {p}lt i64 {a}, {b}'), 'i8')
    gt = c.zext('i1', c.v(f'icmp {p}gt i64 {a}, {b}'), 'i8')
    eq = c.zext('i1', c.v(f'icmp eq i64 {a}, {b}'), 'i8')
    x = c.v(f'or i8 {c.v(f"shl i8 {lt}, 3")}, {c.v(f"shl i8 {gt}, 2")}')
    x = c.v(f'or i8 {x}, {c.v(f"shl i8 {eq}, 1")}')
    c.s(f'cr{bf}', c.v(f'or i8 {x}, {c.g("so")}'))


@sem('cmpi')
def _cmpi(c, ins, f):
    imm = f['imm'] if f['l'] else sx(f['imm'], 32)
    cmp(c, f['bf'], R(c, f['ra']), str(imm), True, f['l'])


@sem('cmpli')
def _cmpli(c, ins, f): cmp(c, f['bf'], R(c, f['ra']), str(f['imm']), False, f['l'])


@sem('cmp', 'cmpl')
def _cmp(c, ins, f): cmp(c, f['bf'], R(c, f['ra']), R(c, f['rb']), ins.name == 'cmp', f['l'])


@sem('ori', 'oris', 'xori', 'xoris', 'andi.', 'andis.')
def _logi(c, ins, f):
    n = ins.name; imm = f['imm'] << (16 if n in ('oris', 'xoris', 'andis.') else 0)
    op = {'o': 'or', 'x': 'xor', 'a': 'and'}[n[0]]
    v = c.v(f'{op} i64 {R(c, f["rs"])}, {imm}')
    W(c, f['ra'], v)
    if n.startswith('and'): crw(c, v, 0)


@sem(*LOGIC.values())
def _logic(c, ins, f):
    a, b = R(c, f['rs']), R(c, f['rb'])
    n = ins.name
    if n in ('andc', 'orc'): b = c.v(f'xor i64 {b}, -1')
    v = c.v(f'{ {"and": "and", "andc": "and", "or": "or", "orc": "or", "xor": "xor", "nand": "and", "nor": "or", "eqv": "xor"}[n]} i64 {a}, {b}')
    if n in ('nand', 'nor', 'eqv'): v = c.v(f'xor i64 {v}, -1')
    W(c, f['ra'], v); rec(c, f, v)


def ov_set(c, ov1):
    o = c.zext('i1', ov1, 'i8'); c.s('ov', o); c.s('so', c.v(f'or i8 {c.g("so")}, {o}'))


@sem(*XO9.values())
def _xo(c, ins, f):
    n = ins.name
    a = R(c, f['ra'])
    b = R(c, f['rb']) if n not in ('addme', 'addze', 'subfme', 'subfze', 'neg') else None
    ov = None
    if n == 'add':
        v = c.v(f'add i64 {a}, {b}')
        ov = c.v(f'icmp slt i64 {c.v(f"and i64 {c.v(f"xor i64 {a}, {v}")}, {c.v(f"xor i64 {b}, {v}")}")}, 0')
    elif n == 'subf':
        v = c.v(f'sub i64 {b}, {a}')
        ov = c.v(f'icmp slt i64 {c.v(f"and i64 {c.v(f"xor i64 {b}, {a}")}, {c.v(f"xor i64 {b}, {v}")}")}, 0')
    elif n == 'neg':
        v = c.v(f'sub i64 0, {a}'); ov = c.v(f'icmp eq i64 {a}, {core.k(1 << 63)}')
    elif n in ('addc', 'adde', 'addme', 'addze', 'subfc', 'subfe', 'subfme', 'subfze'):
        x = c.v(f'xor i64 {a}, -1') if n.startswith('subf') else a
        y = {'addc': b, 'adde': b, 'subfc': b, 'subfe': b, 'addme': '-1', 'subfme': '-1', 'addze': '0', 'subfze': '0'}[n]
        cin = '1' if n == 'subfc' else c.g('ca') if n not in ('addc',) else '0'
        v = c.v(f'add i64 {x}, {y}')
        if cin != '0': v = c.v(f'add i64 {v}, {c.zext("i8", cin) if cin != "1" else "1"}')
        c.s('ca', carry(c, x, y, cin))
    elif n == 'mulld':
        v = c.v(f'mul i64 {a}, {b}')
        p = c.v(f'mul i128 {c.sext("i64", a, "i128")}, {c.sext("i64", b, "i128")}')
        ov = c.v(f'icmp ne i128 {p}, {c.sext("i64", v, "i128")}')
    elif n == 'mullw':
        v = c.v(f'mul i64 {c.sext("i32", c.trunc(a, "i32"))}, {c.sext("i32", c.trunc(b, "i32"))}')
        ov = c.v(f'icmp ne i64 {v}, {c.sext("i32", c.trunc(v, "i32"))}')
    elif n in ('mulhd', 'mulhdu'):
        e = 'sext' if n == 'mulhd' else 'zext'
        p = c.v(f'mul i128 {c.v(f"{e} i64 {a} to i128")}, {c.v(f"{e} i64 {b} to i128")}')
        v = c.trunc(c.v(f'lshr i128 {p}, 64'), 'i64', 'i128')
    elif n in ('mulhw', 'mulhwu'):
        e = 'sext' if n == 'mulhw' else 'zext'
        p = c.v(f'mul i64 {c.v(f"{e} i32 {c.trunc(a, "i32")} to i64")}, {c.v(f"{e} i32 {c.trunc(b, "i32")} to i64")}')
        v = c.v(f'{e} i32 {c.trunc(c.v(f"lshr i64 {p}, 32"), "i32")} to i64')
    elif n in ('divd', 'divdu', 'divw', 'divwu'):
        w32 = n.startswith('divw'); sg = n in ('divd', 'divw')
        ty = 'i32' if w32 else 'i64'
        x, y = (c.trunc(a, 'i32'), c.trunc(b, 'i32')) if w32 else (a, b)
        z = c.v(f'icmp eq {ty} {y}, 0')
        bad = z
        if sg:
            mn = str(-(1 << 31)) if w32 else core.k(1 << 63)
            o = c.v(f'and i1 {c.v(f"icmp eq {ty} {x}, {mn}")}, {c.v(f"icmp eq {ty} {y}, -1")}')
            bad = c.v(f'or i1 {z}, {o}')
        q = c.v(f'{"sdiv" if sg else "udiv"} {ty} {x}, {c.sel(bad, ty, "1", y)}')
        q = c.sel(bad, ty, '0', q)       # undefined on POWER; 0 here, never a host trap
        v = c.zext('i32', q) if w32 else q
        ov = bad
    elif n in ('divde', 'divdeu', 'divwe', 'divweu'):
        w32 = n.startswith('divw'); sg = n in ('divde', 'divwe')
        x = c.v(f'shl i128 {c.v(f"{"sext" if sg else "zext"} i64 {c.v(f"{"sext" if sg else "zext"} i32 {c.trunc(a, "i32")} to i64") if w32 else a} to i128")}, {32 if w32 else 64}')
        yb = c.v(f'{"sext" if sg else "zext"} i32 {c.trunc(b, "i32")} to i64') if w32 else b
        y = c.v(f'{"sext" if sg else "zext"} i64 {yb} to i128')
        z = c.v(f'icmp eq i128 {y}, 0')
        q = c.v(f'{"sdiv" if sg else "udiv"} i128 {x}, {c.sel(z, "i128", "1", y)}')
        bits = 32 if w32 else 64
        fits = c.v(f'icmp eq i128 {q}, {c.v(f"{"sext" if sg else "zext"} i{bits} {c.trunc(q, f"i{bits}", "i128")} to i128")}')
        okq = c.v(f'and i1 {fits}, {c.v(f"xor i1 {z}, true")}')
        r = c.trunc(q, 'i64', 'i128')
        v = c.sel(okq, 'i64', c.zext('i32', c.trunc(r, 'i32')) if w32 else r, '0')
        ov = c.v(f'xor i1 {okq}, true')
    else:
        raise core.Unlifted(n)
    if f.get('oe'):
        if ov is None: raise core.Unlifted(f'ppc64le {n}o (overflow form)')
        ov_set(c, ov)
    W(c, f['rt'], v); rec(c, f, v)


# -- loads and stores
def upd(c, f, a):
    if f.get('up'): W(c, f['ra'], a)


@sem('lwz', 'lwzu', 'lbz', 'lbzu', 'lhz', 'lhzu', 'lha', 'lhau', 'ld', 'ldu', 'lwa', *[v[0] for v in XL.values()])
def _load(c, ins, f):
    a = ea(c, f)
    ty = f['ty']; v = c.ld(ty, a)
    if ty != 'i64': v = c.v(f'{"sext" if f["sg"] else "zext"} {ty} {v} to i64')
    upd(c, f, a); W(c, f['rt'], v)


@sem('stw', 'stwu', 'stb', 'stbu', 'sth', 'sthu', 'std', 'stdu', *[v[0] for v in XS.values()])
def _store(c, ins, f):
    a = ea(c, f); v = R(c, f['rs'])
    c.st(f['ty'], a, v if f['ty'] == 'i64' else c.trunc(v, f['ty']))
    upd(c, f, a)


@sem(*[v[0] for v in XBR.values()])
def _brx(c, ins, f):
    a = ea(c, f); ty = f['ty']
    if f['ls'] == 'l':
        v = c.v(f'call {ty} @llvm.bswap.{ty}({ty} {c.ld(ty, a)})')
        W(c, f['rt'], v if ty == 'i64' else c.zext(ty, v))
    else:
        v = R(c, f['rt'])
        if ty != 'i64': v = c.trunc(v, ty)
        c.st(ty, a, c.v(f'call {ty} @llvm.bswap.{ty}({ty} {v})'))


@sem('lmw', 'stmw')
def _lmw(c, ins, f):
    a = c.v(f'add i64 {R0(c, f["ra"])}, {f["imm"]}')
    for k_, r in enumerate(range(f['rt'], 32)):
        p = c.v(f'add i64 {a}, {4 * k_}')
        if ins.name == 'lmw': W(c, r, c.zext('i32', c.ld('i32', p)))
        else: c.st('i32', p, c.trunc(R(c, r), 'i32'))


@sem(*[v[0] for v in LARX.values()])
def _larx(c, ins, f):
    a = ea(c, f); ty = f['ty']; al = {'i8': 1, 'i16': 2, 'i32': 4, 'i64': 8}[ty]
    v = c.v(f'load atomic {ty}, ptr {c.ptr(a)} seq_cst, align {al}')
    v64 = v if ty == 'i64' else c.zext(ty, v)
    c.cs('i64', OFF_RES, a); c.cs('i64', OFF_RES + 8, v64); c.cs('i64', OFF_RES + 16, str(al))
    W(c, f['rt'], v64)


@sem(*[v[0] for v in STCX.values()])
def _stcx(c, ins, f):
    """the reservation is the address, size and value larx read: stcx. succeeds when the memory still holds that
    value (a compare and swap). CR0 = 00 || success || SO"""
    a = ea(c, f); ty = f['ty']; al = {'i8': 1, 'i16': 2, 'i32': 4, 'i64': 8}[ty]
    ra, rv, rl = c.cl('i64', OFF_RES), c.cl('i64', OFF_RES + 8), c.cl('i64', OFF_RES + 16)
    same = c.v(f'and i1 {c.v(f"icmp eq i64 {ra}, {a}")}, {c.v(f"icmp eq i64 {rl}, {al}")}')
    doit, skip, done = c.label('D'), c.label('K'), c.label('J')
    c.e(f'br i1 {same}, label %{doit}, label %{skip}')
    c.buf.append(f'{doit}:')
    nv = R(c, f['rs'])
    old = rv if ty == 'i64' else c.trunc(rv, ty)
    new = nv if ty == 'i64' else c.trunc(nv, ty)
    pr = c.v(f'cmpxchg ptr {c.ptr(a)}, {ty} {old}, {ty} {new} seq_cst seq_cst, align {al}')
    ok = c.v(f'extractvalue {{ {ty}, i1 }} {pr}, 1')
    c.e(f'br label %{done}')
    c.buf.append(f'{skip}:')
    c.e(f'br label %{done}')
    c.buf.append(f'{done}:')
    r = c.v(f'phi i1 [ {ok}, %{doit} ], [ false, %{skip} ]')
    c.cs('i64', OFF_RES, '-1')
    c.s('cr0', c.v(f'or i8 {c.v(f"shl i8 {c.zext("i1", r, "i8")}, 1")}, {c.g("so")}'))


@sem('dcbz')
def _dcbz(c, ins, f):
    a = c.v(f'and i64 {ea(c, f)}, -128')          # the 128-byte line AT_DCACHEBSIZE names
    for k_ in range(16): c.st('i64', c.v(f'add i64 {a}, {8 * k_}'), '0')


# -- rotate, shift, count
def rotl32(c, w32, sh):
    r = c.v(f'call i32 @llvm.fshl.i32(i32 {w32}, i32 {w32}, i32 {sh})')
    z = c.zext('i32', r)
    return c.v(f'or i64 {z}, {c.v(f"shl i64 {z}, 32")}')


@sem('rlwinm', 'rlwnm', 'rlwimi')
def _rlw(c, ins, f):
    s = R(c, f['rs']); w32 = c.trunc(s, 'i32')
    sh = str(f['sh']) if ins.name != 'rlwnm' else c.v(f'and i32 {c.trunc(R(c, f["sh"]), "i32")}, 31')
    r = rotl32(c, w32, sh)
    m = core.k(mask64(f['mb'] + 32, f['me'] + 32))
    v = c.v(f'and i64 {r}, {m}')
    if ins.name == 'rlwimi':
        v = c.v(f'or i64 {v}, {c.v(f"and i64 {R(c, f["ra"])}, {core.k(~mask64(f["mb"] + 32, f["me"] + 32))}")}')
    W(c, f['ra'], v); rec(c, f, v)


@sem('rldicl', 'rldicr', 'rldic', 'rldimi', 'rldcl', 'rldcr')
def _rld(c, ins, f):
    s = R(c, f['rs']); n = ins.name
    sh = str(f['sh']) if n not in ('rldcl', 'rldcr') else c.v(f'and i64 {R(c, f["rb"])}, 63')
    r = c.v(f'call i64 @llvm.fshl.i64(i64 {s}, i64 {s}, i64 {sh})')
    m = f['m']
    msk = {'rldicl': mask64(m, 63), 'rldcl': mask64(m, 63), 'rldicr': mask64(0, m), 'rldcr': mask64(0, m)}.get(n)
    if msk is None: msk = mask64(m, 63 - f['sh'])
    v = c.v(f'and i64 {r}, {core.k(msk)}')
    if n == 'rldimi': v = c.v(f'or i64 {v}, {c.v(f"and i64 {R(c, f["ra"])}, {core.k(~msk)}")}')
    W(c, f['ra'], v); rec(c, f, v)


@sem('slw', 'srw', 'sld', 'srd')
def _sh(c, ins, f):
    s, b = R(c, f['rs']), R(c, f['rb']); n = ins.name
    if n in ('sld', 'srd'):
        amt = c.v(f'and i64 {b}, 127'); big = c.v(f'icmp uge i64 {amt}, 64')
        v = c.v(f'{"shl" if n == "sld" else "lshr"} i64 {s}, {c.v(f"and i64 {amt}, 63")}')
    else:
        amt = c.v(f'and i64 {b}, 63'); big = c.v(f'icmp uge i64 {amt}, 32')
        w = c.zext('i32', c.trunc(s, 'i32'))
        v = c.v(f'and i64 {c.v(f"{"shl" if n == "slw" else "lshr"} i64 {w}, {c.v(f"and i64 {amt}, 31")}")}, 4294967295')
    v = c.sel(big, 'i64', '0', v)
    W(c, f['ra'], v); rec(c, f, v)


@sem('sraw', 'srawi', 'srad', 'sradi')
def _sra(c, ins, f):
    s = R(c, f['rs']); n = ins.name
    w = n.startswith('sraw')
    src = c.sext('i32', c.trunc(s, 'i32')) if w else s
    if n in ('srawi', 'sradi'): amt = str(f['sh']); big = 'false'
    else:
        amt = c.v(f'and i64 {R(c, f["rb"])}, {63 if w else 127}')
        big = c.v(f'icmp uge i64 {amt}, {32 if w else 64}')
        amt = c.v(f'and i64 {amt}, {31 if w else 63}')
    v = c.v(f'ashr i64 {src}, {amt}')
    neg = c.v(f'icmp slt i64 {src}, 0')
    sign = c.sel(neg, 'i64', '-1', '0')
    if big != 'false': v = c.sel(big, 'i64', sign, v)
    # CA: negative, and some 1 bit shifted out
    out = c.v(f'icmp ne i64 {c.v(f"and i64 {src}, {c.v(f"sub i64 {c.v(f"shl i64 1, {amt}")}, 1")}")}, 0')
    if big != 'false': out = c.v(f'or i1 {out}, {c.v(f"and i1 {big}, {c.v(f"icmp ne i64 {src}, 0")}")}')
    c.s('ca', c.zext('i1', c.v(f'and i1 {neg}, {out}'), 'i8'))
    W(c, f['ra'], v); rec(c, f, v)


@sem('extswsli')
def _extswsli(c, ins, f):
    v = c.v(f'shl i64 {c.sext("i32", c.trunc(R(c, f["rs"]), "i32"))}, {f["sh"]}')
    W(c, f['ra'], v); rec(c, f, v)


@sem('extsb', 'extsh', 'extsw')
def _exts(c, ins, f):
    ty = {'extsb': 'i8', 'extsh': 'i16', 'extsw': 'i32'}[ins.name]
    v = c.sext(ty, c.trunc(R(c, f['rs']), ty))
    W(c, f['ra'], v); rec(c, f, v)


@sem('cntlzw', 'cntlzd', 'cnttzw', 'cnttzd')
def _cnt(c, ins, f):
    s = R(c, f['rs']); n = ins.name; op = 'ctlz' if 'lz' in n else 'cttz'
    if n.endswith('w'): v = c.zext('i32', c.v(f'call i32 @llvm.{op}.i32(i32 {c.trunc(s, "i32")}, i1 false)'))
    else: v = c.v(f'call i64 @llvm.{op}.i64(i64 {s}, i1 false)')
    W(c, f['ra'], v); rec(c, f, v)


@sem('popcntb', 'popcntw', 'popcntd')
def _popcnt(c, ins, f):
    s = R(c, f['rs']); n = ins.name
    if n == 'popcntd': v = c.v(f'call i64 @llvm.ctpop.i64(i64 {s})')
    else:
        lanes, ty = (8, 'i8') if n == 'popcntb' else (2, 'i32')
        vec_ = c.v(f'bitcast i64 {s} to <{lanes} x {ty}>')
        p = c.v(f'call <{lanes} x {ty}> @llvm.ctpop.v{lanes}{ty}(<{lanes} x {ty}> {vec_})')
        v = c.v(f'bitcast <{lanes} x {ty}> {p} to i64')
    W(c, f['ra'], v)


@sem('cmpb')
def _cmpb(c, ins, f):
    a = c.v(f'bitcast i64 {R(c, f["rs"])} to <8 x i8>'); b = c.v(f'bitcast i64 {R(c, f["rb"])} to <8 x i8>')
    e = c.v(f'icmp eq <8 x i8> {a}, {b}')
    W(c, f['ra'], c.v(f'bitcast <8 x i8> {c.v(f"sext <8 x i1> {e} to <8 x i8>")} to i64'))


@sem('bpermd')
def _bpermd(c, ins, f): W(c, f['ra'], c.call('i64', 'pp_bpermd', [f'i64 {R(c, f["rs"])}', f'i64 {R(c, f["rb"])}']))


@sem('isel')
def _isel(c, ins, f): W(c, f['rt'], c.sel(crbit(c, f['bc']), 'i64', R0(c, f['ra']), R(c, f['rb'])))


@sem('mfcr', 'mfocrf')
def _mfcr(c, ins, f):
    v = '0'
    for i in range(8):
        v = c.v(f'or i64 {v}, {c.v(f"shl i64 {c.zext("i8", c.g(f"cr{i}"))}, {28 - 4 * i}")}')
    W(c, f['rt'], v)


@sem('mtcrf')
def _mtcrf(c, ins, f):
    s = R(c, f['rs'])
    for i in range(8):
        if f['fxm'] & (0x80 >> i):
            c.s(f'cr{i}', c.trunc(c.v(f'and i64 {c.v(f"lshr i64 {s}, {28 - 4 * i}")}, 15'), 'i8'))


def xer(c):
    so, ov, ca = (c.zext('i8', c.g(r)) for r in ('so', 'ov', 'ca'))
    v = c.v(f'or i64 {c.v(f"shl i64 {so}, 31")}, {c.v(f"shl i64 {ov}, 30")}')
    return c.v(f'or i64 {v}, {c.v(f"shl i64 {ca}, 29")}')


@sem('mfspr', 'mftb')
def _mfspr(c, ins, f):
    spr = f['spr']
    if spr == 1: v = xer(c)
    elif spr == 8: v = c.g('lr')
    elif spr == 9: v = c.g('ctr')
    elif spr == 256: v = c.zext('i32', c.cl('i32', OFF_VRSAVE))
    elif spr in (268, 269):
        tb = c.call('i64', 'pp_timebase', [])
        v = tb if spr == 268 else c.v(f'lshr i64 {tb}, 32')
    elif spr in (3, 13, 136, 812): v = '0'     # DSCR, UAMR, CTRL, ...: what an unprivileged Linux program reads as 0
    else: raise core.Unlifted(f'ppc64le mfspr {spr}')
    W(c, f['rt'], v)


@sem('mtspr')
def _mtspr(c, ins, f):
    spr, s = f['spr'], R(c, f['rt'])
    if spr == 1:
        for r, b in (('so', 31), ('ov', 30), ('ca', 29)):
            c.s(r, c.trunc(c.v(f'and i64 {c.v(f"lshr i64 {s}, {b}")}, 1'), 'i8'))
    elif spr == 8: c.s('lr', s)
    elif spr == 9: c.s('ctr', s)
    elif spr == 256: c.cs('i32', OFF_VRSAVE, c.trunc(s, 'i32'))
    elif spr in (3, 13): pass                 # DSCR, UAMR (memory protection keys): no effect here
    else: raise core.Unlifted(f'ppc64le mtspr {spr}')


@sem('tw', 'td', 'twi', 'tdi')
def _trap(c, ins, f):
    if ins.kind == 'trap': return 5
    a = R(c, f['ra']); b = R(c, f['rb']) if 'rb' in f else str(f['imm'])
    if f['w']:
        a = c.sext('i32', c.trunc(a, 'i32'))
        b = c.sext('i32', c.trunc(b, 'i32')) if 'rb' in f else str(sx(f['imm'], 32))
    to = f['to']; cnd = 'false'
    for bit, p in ((16, 'slt'), (8, 'sgt'), (4, 'eq'), (2, 'ult'), (1, 'ugt')):
        if to & bit:
            x = c.v(f'icmp {p} i64 {a}, {b}')
            cnd = x if cnd == 'false' else c.v(f'or i1 {cnd}, {x}')
    if cnd == 'false': cnd = c.v('icmp ne i64 0, 0')
    return cnd, 5


# -- floating point
def fget(c, r): return c.cl('double', FPR(r))


def fset(c, r, v): c.cs('double', FPR(r), v)


def tosingle(c, v):
    return c.v(f'fpext float {c.v(f"fptrunc double {v} to float")} to double')


@sem('lfs', 'lfsu', 'lfsx', 'lfsux', 'lfd', 'lfdu', 'lfdx', 'lfdux', 'lfiwax', 'lfiwzx')
def _lf(c, ins, f):
    a = ea(c, f)
    n = ins.name
    if n.startswith('lfs'): v = c.v(f'fpext float {c.ld("float", a)} to double')
    elif n.startswith('lfd'): v = c.v(f'bitcast i64 {c.ld("i64", a)} to double')
    else: v = c.v(f'bitcast i64 {c.v(f"{"sext" if n == "lfiwax" else "zext"} i32 {c.ld("i32", a)} to i64")} to double')
    fset(c, f['ft'], v); upd(c, f, a)


@sem('stfs', 'stfsu', 'stfsx', 'stfsux', 'stfd', 'stfdu', 'stfdx', 'stfdux', 'stfiwx')
def _stf(c, ins, f):
    a = ea(c, f); n = ins.name
    if n.startswith('stfs'): c.st('float', a, c.v(f'fptrunc double {fget(c, f["ft"])} to float'))
    elif n.startswith('stfd'): c.st('i64', a, c.cl('i64', FPR(f['ft'])))
    else: c.st('i32', a, c.trunc(c.cl('i64', FPR(f['ft'])), 'i32'))
    upd(c, f, a)


def frec(c, f):
    if f.get('rc'): raise core.Unlifted('ppc64le floating-point record form (Rc=1)')


@sem('fadd', 'fsub', 'fmul', 'fdiv', 'fadds', 'fsubs', 'fmuls', 'fdivs', 'fsqrt', 'fsqrts', 'fre', 'fres', 'frsqrte', 'frsqrtes')
def _farith(c, ins, f):
    frec(c, f)
    n = ins.name.rstrip('s') if ins.name not in ('fsqrts',) else 'fsqrt'
    single = f['single']
    a = fget(c, f['fa']); b = fget(c, f['fb'])
    if n == 'fmul': r = c.v(f'fmul double {a}, {fget(c, f["fc"])}')
    elif n in ('fadd', 'fsub', 'fdiv'): r = c.v(f'{n} double {a}, {b}')
    elif n == 'fsqrt': r = c.v(f'call double @llvm.sqrt.f64(double {b})')
    elif n == 'fre': r = c.v(f'fdiv double 1.0, {b}')
    else: r = c.v(f'fdiv double 1.0, {c.v(f"call double @llvm.sqrt.f64(double {b})")}')
    fset(c, f['ft'], tosingle(c, r) if single else r)


@sem('fmadd', 'fmsub', 'fnmadd', 'fnmsub', 'fmadds', 'fmsubs', 'fnmadds', 'fnmsubs')
def _ffma(c, ins, f):
    frec(c, f)
    n = ins.name.rstrip('s'); single = f['single']
    a, cc, b = fget(c, f['fa']), fget(c, f['fc']), fget(c, f['fb'])
    if n in ('fmsub', 'fnmsub'): b = c.v(f'fneg double {b}')
    if single:
        tr = lambda x: c.v(f'fptrunc double {x} to float')
        r = c.v(f'fpext float {c.v(f"call float @llvm.fma.f32(float {tr(a)}, float {tr(cc)}, float {tr(b)})")} to double')
    else: r = c.v(f'call double @llvm.fma.f64(double {a}, double {cc}, double {b})')
    if n.startswith('fn'): r = c.v(f'fneg double {r}')
    fset(c, f['ft'], r)


@sem('fsel')
def _fsel(c, ins, f):
    frec(c, f)
    ge = c.v(f'fcmp oge double {fget(c, f["fa"])}, 0.0')
    fset(c, f['ft'], c.sel(ge, 'double', fget(c, f['fc']), fget(c, f['fb'])))


@sem('fneg', 'fmr', 'fnabs', 'fabs', 'fcpsgn')
def _fmove(c, ins, f):
    frec(c, f)
    b = c.cl('i64', FPR(f['fb'])); n = ins.name; sb = core.k(1 << 63)
    if n == 'fmr': v = b
    elif n == 'fneg': v = c.v(f'xor i64 {b}, {sb}')
    elif n == 'fabs': v = c.v(f'and i64 {b}, {core.k((1 << 63) - 1)}')
    elif n == 'fnabs': v = c.v(f'or i64 {b}, {sb}')
    else: v = c.v(f'or i64 {c.v(f"and i64 {b}, {core.k((1 << 63) - 1)}")}, {c.v(f"and i64 {c.cl("i64", FPR(f["fa"]))}, {sb}")}')
    c.cs('i64', FPR(f['ft']), v)


@sem('fcmpu', 'fcmpo')
def _fcmp(c, ins, f):
    a, b = fget(c, f['fa']), fget(c, f['fb'])
    lt = c.zext('i1', c.v(f'fcmp olt double {a}, {b}'), 'i8')
    gt = c.zext('i1', c.v(f'fcmp ogt double {a}, {b}'), 'i8')
    eq = c.zext('i1', c.v(f'fcmp oeq double {a}, {b}'), 'i8')
    un = c.zext('i1', c.v(f'fcmp uno double {a}, {b}'), 'i8')
    x = c.v(f'or i8 {c.v(f"shl i8 {lt}, 3")}, {c.v(f"shl i8 {gt}, 2")}')
    x = c.v(f'or i8 {x}, {c.v(f"shl i8 {eq}, 1")}')
    c.s(f'cr{f["bf"]}', c.v(f'or i8 {x}, {un}'))


@sem('frsp')
def _frsp(c, ins, f): frec(c, f); fset(c, f['ft'], tosingle(c, fget(c, f['fb'])))


@sem('fctiw', 'fctiwz', 'fctid', 'fctidz', 'fctidu', 'fctiduz', 'fctiwu', 'fctiwuz')
def _fcti(c, ins, f):
    """to an integer: rounded by the current mode (z: toward zero), saturated; NaN gives the most negative value
    (unsigned: 0), as POWER does"""
    frec(c, f)
    n = ins.name; b = fget(c, f['fb'])
    r = c.v(f'call double @llvm.{"trunc" if n.endswith("z") else "rint"}.f64(double {b})')
    w = 'w' in n[4:6]; u = 'u' in n
    it = 'i32' if w else 'i64'
    v = c.v(f'call {it} @llvm.fpto{"u" if u else "s"}i.sat.{it}.f64(double {r})')
    nan = c.v(f'fcmp uno double {b}, 0.0')
    v = c.sel(nan, it, '0' if u else (str(-(1 << 31)) if w else core.k(1 << 63)), v)
    c.cs('i64', FPR(f['ft']), c.zext('i32', v) if w else v)


@sem('fcfid', 'fcfidu', 'fcfids', 'fcfidus')
def _fcfid(c, ins, f):
    frec(c, f)
    b = c.cl('i64', FPR(f['fb'])); n = ins.name
    if n in ('fcfids', 'fcfidus'): r = c.v(f'fpext float {c.v(f"{"uitofp" if "u" in n else "sitofp"} i64 {b} to float")} to double')
    else: r = c.v(f'{"uitofp" if n == "fcfidu" else "sitofp"} i64 {b} to double')
    fset(c, f['ft'], r)


@sem('frin', 'friz', 'frip', 'frim')
def _fri(c, ins, f):
    frec(c, f)
    op = {'frin': 'round', 'friz': 'trunc', 'frip': 'ceil', 'frim': 'floor'}[ins.name]
    fset(c, f['ft'], c.v(f'call double @llvm.{op}.f64(double {fget(c, f["fb"])})'))


@sem('mffs')
def _mffs(c, ins, f):
    frec(c, f)
    v = c.call('i64', 'pp_mffs', ['ptr %cpu'])
    if f['fa'] == 24: v = c.v(f'and i64 {v}, {0x7f0ff}')       # mffsl: the light form (RN, NI, enables, FPRF)
    c.cs('i64', FPR(f['ft']), v)


@sem('mtfsf')
def _mtfsf(c, ins, f):
    frec(c, f)
    m = 0xff if f['l'] else f['flm']
    c.call('void', 'pp_mtfsf', ['ptr %cpu', f'i32 {m}', f'i64 {c.cl("i64", FPR(f["fb"]))}'])


@sem('mtfsfi')
def _mtfsfi(c, ins, f):
    frec(c, f)
    c.call('void', 'pp_mtfsf', ['ptr %cpu', f'i32 {1 << (7 - f["bf"])}', f'i64 {f["u"] << (4 * (7 - f["bf"]))}'])


@sem('mtfsb0', 'mtfsb1')
def _mtfsb(c, ins, f):
    frec(c, f)
    bit = 31 - f['ft']; cur = c.call('i64', 'pp_mffs', ['ptr %cpu'])
    v = c.v(f'or i64 {cur}, {1 << bit}') if ins.name == 'mtfsb1' else c.v(f'and i64 {cur}, {core.k(~(1 << bit))}')
    c.call('void', 'pp_mtfsf', ['ptr %cpu', 'i32 255', f'i64 {v}'])


@sem('mcrfs')
def _mcrfs(c, ins, f):
    cur = c.call('i64', 'pp_mffs', ['ptr %cpu'])
    c.s(f'cr{f["bf"]}', c.trunc(c.v(f'and i64 {c.v(f"lshr i64 {cur}, {4 * (7 - (f["fa"] >> 2))}")}, 15'), 'i8'))


# -- moves between GPRs and VSRs (fixed point registers in SSA, so these are here, not in pp_vec.c)
VS = lambda n: OFF_VSR + 16 * n


@sem('mfvsrd', 'mfvsrwz', 'mfvsrld')
def _mfvsr(c, ins, f):
    x = f['x']
    if ins.name == 'mfvsrd': v = c.cl('i64', VS(x) + 8)
    elif ins.name == 'mfvsrld': v = c.cl('i64', VS(x))
    else: v = c.zext('i32', c.cl('i32', VS(x) + 8))
    W(c, f['ra'], v)


@sem('mtvsrd', 'mtvsrwa', 'mtvsrwz', 'mtvsrdd', 'mtvsrws')
def _mtvsr(c, ins, f):
    x, n = f['x'], ins.name
    a = R0(c, f['ra']) if n == 'mtvsrdd' else R(c, f['ra'])
    if n == 'mtvsrd': c.cs('i64', VS(x) + 8, a)
    elif n == 'mtvsrwa': c.cs('i64', VS(x) + 8, c.sext('i32', c.trunc(a, 'i32')))
    elif n == 'mtvsrwz': c.cs('i64', VS(x) + 8, c.zext('i32', c.trunc(a, 'i32')))
    elif n == 'mtvsrdd': c.cs('i64', VS(x) + 8, a); c.cs('i64', VS(x), R(c, f['rb']))
    else:
        w = c.zext('i32', c.trunc(a, 'i32')); d = c.v(f'or i64 {w}, {c.v(f"shl i64 {w}, 32")}')
        c.cs('i64', VS(x) + 8, d); c.cs('i64', VS(x), d)


def vec(c, ins, f):
    """a vector or VSX instruction: linux/pp_vec.c on the register file (and, for a compare with Rc, CR6 back here)"""
    op = VEC_OP[ins.name]
    if ins.mem:
        c.call('void', 'pp_vmem', ['ptr %cpu', f'i32 {op}', f'i32 {f["vt"]}', f'i64 {ea(c, f)}'])
        return
    a = f.get('va', 0); b = f.get('vb', 0)
    x = f.get('vc', f.get('dm', f.get('shw', f.get('uim', f.get('imm8', f.get('simm', f.get('bf', 0)))))))
    if ins.name in ('vsldoi',): x = f['shb']
    if ins.name in ('vspltisb', 'vspltish', 'vspltisw'): x = f['simm']
    if ins.name in ('lvsl', 'lvsr'):
        c.call('void', 'pp_vmem', ['ptr %cpu', f'i32 {op}', f'i32 {f["vt"]}', f'i64 {ea(c, f)}'])
        return
    c.call('void', 'pp_vx', ['ptr %cpu', f'i32 {op}', f'i32 {f["vt"]}', f'i32 {a}', f'i32 {b}', f'i32 {x & 0xffffffff if isinstance(x, int) else x}'])
    # compares with Rc and the VSX compares with '.', and the scalar compares (xscmp*dp): the C side left the field
    # value in VSCR's spare byte at la_cpu offset 311 (pad), read back into the CR field here
    if ins.name.endswith('.') or ins.name in ('xscmpudp', 'xscmpodp'):
        bf = 6 if ins.name.endswith('.') else f['bf']
        c.s(f'cr{bf}', c.cl('i8', 311))


# ---------------------------------------------------------------- the frame's interface
def disassemble(path, bias):
    data = open(path, 'rb').read()
    segs, etype, entry, loads = core.exec_ranges(data)
    syms = core.symbol_starts(data)
    starts = core.fde_starts(data) | {v for v, _ in syms} | {entry}
    # ELFv2: a function's local entry point (st_other bits 5-7) is where calls inside the module go
    for v, other in syms:
        lo = (other >> 5) & 7
        if lo >= 2: starts.add(v + (1 << lo) // 4 * 4)
    starts |= core.stub_starts(data)
    STARTS.update(x + bias for x in starts)
    return core.sweep(sys_mod, data, bias, restarts=starts)


STARTS = set()


def code_pointers(insns, at):
    """code addresses computed in the code: addis rX, r2/r12, hi + addi rX, rX, lo, with r2 from the function's own
    global entry (addis r2, r12, hi; addi r2, r2, lo, where r12 is the function's address)"""
    out, toc, hi = set(), None, {}
    for a, n, i in insns:
        if n in DATA: continue
        f = i.f
        if n == 'addis' and f.get('ra') == 12 and f.get('rt') == 2:
            toc = ('pending', a, f['imm'] << 16)
        elif n == 'addi' and f.get('ra') == 2 and f.get('rt') == 2 and isinstance(toc, tuple) and toc[0] == 'pending' and toc[1] == a - 4:
            toc = (toc[1] + toc[2] + f['imm']) & core.M64
        elif n == 'addis' and f.get('ra') == 2 and isinstance(toc, int):
            hi[f['rt']] = (toc + (f['imm'] << 16)) & core.M64
        elif n == 'addi' and f.get('ra') in hi:
            v = (hi[f['ra']] + f['imm']) & core.M64
            if v in at: out.add(v)
            hi.pop(f['rt'], None)
        else:
            rt = f.get('rt', f.get('ra'))
            if rt is not None: hi.pop(rt, None)
    return out


def lift(insns, seeds, entry, arch, shard=40000, tab='la_entries'):
    return core.lift(sys_mod, insns, seeds, entry, arch, shard=shard, tab=tab, extra_starts=STARTS)


R_RELATIVE, R_IRELATIVE = 22, 248


def image(e, data):
    return core.image(e, data, R_RELATIVE, R_IRELATIVE)


def cflags(arch):
    return []


import sys as _sys
sys_mod = _sys.modules[__name__]
