#!/usr/bin/env python3
"""The instruction certifier for the arm64 lifter (pe2mac/lift_a64.py).

One real instance of each instruction form the lifter handles (every operand width and operand kind: register,
immediate, memory), 16 machine states each. Each case runs twice from the same state:
  - as x86 code (cert_x86.c: an Intel Mac, or Rosetta on Apple silicon), the ground truth
  - as code lifted to arm64 (cert_a64.c)
and every general register, the arithmetic flags and DF, every xmm register, MXCSR's control bits and 512 bytes of
memory are compared. A flag the Intel manual leaves undefined after an instruction is not compared.

32-bit cases: Apple silicon cannot run 32-bit x86 code, so the truth for a 32-bit case is the same instruction text
assembled for 64-bit mode with 32-bit operands (identical results in the low 32 bits); forms that only exist in 32-bit
mode (push/pop of 32-bit registers, pusha) are left to the 64-bit cases.

Invalid operations on purpose (invalid_cases, state 'fpinv'): 0/0, inf - inf, 0 * inf, roots of negatives,
conversions of infinities and NaNs, and NaN pairs, for x87 and SSE arithmetic; these states come from a generator of
their own, so the other cases' states are the same as before they were added. The lifter's memory order policy
(DAISY_A64_ORDER, default tso) applies here too: run once per policy to certify each one's helpers.

x87: the stack, its tags, top, the control word and C0-C3 are compared (the cases run with Windows' 53-bit precision,
which is what the lifter's doubles hold); C0-C3 only where the manual defines them, and C1 (the rounding indicator)
only for fxam and fprem. Branches: each one's target is a marker, and the path taken (and, for calls, what was pushed)
is compared. Not covered: fnstenv/fnsave/fldenv/frstor, cpuid/rdtsc, and the MXCSR and x87 exception flags.

    certify.py <work dir>          (on an Apple silicon Mac with Rosetta and capstone; ~1 minute)
Prints one line per form that differs, then a summary; exit 0 only when nothing differs."""
import os
import random
import re
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, HERE)
import capstone  # noqa: E402
from pe2mac.lift_a64 import Lifter  # noqa: E402

NST = 16
MEM = 512
BUF = {32: 0x10000000, 64: 0x7100000000}
CF, PF, AF, ZF, SF, OF, DF = 0x1, 0x4, 0x10, 0x40, 0x80, 0x800, 0x400
ARITH = CF | PF | AF | ZF | SF | OF
F_NAMES = {0: 'ok', 1: 'illegal instruction', 2: 'memory fault', 3: 'divide error', 9: 'not lifted', 20: 'continued at the wrong address'}

# ---------------------------------------------------------------------------------------------------------------
# the cases: (asm text, flags the manual leaves undefined, state adjustments, compare floats approximately)

# where Rosetta (the x86 truth on Apple silicon) disagrees with the Intel manual and with other emulators (QEMU,
# Bochs): the lifter follows the manual, these flags are not compared, and the summary says so
KNOWN = {'cmpxchg': (CF | PF | AF | SF | OF, 'CF PF AF SF OF: Rosetta computes them from destination - accumulator; '
                     'the manual, QEMU and Bochs from accumulator - destination (ZF and the data are compared)')}

REGS = {8: ('al', 'bl', 'cl', 'dl'), 16: ('ax', 'bx', 'cx', 'dx'), 32: ('eax', 'ebx', 'ecx', 'edx'), 64: ('rax', 'rbx', 'rcx', 'rdx')}
PTR = {8: 'byte', 16: 'word', 32: 'dword', 64: 'qword', 128: 'xmmword'}
CCS = 'o no b ae e ne be a s ns p np l ge le g'.split()


# misaligned locked forms whose x86 answer comes from the same instruction without the lock prefix (the same result on
# one thread): Rosetta gets some of these wrong across a 16-byte boundary. Measured on Apple silicon: lock neg word
# leaves a value of 0x8000 or more unchanged, and lock cmpxchg word compares the whole of eax, not ax
PLAIN_X86 = set()


def cases(mode):
    W = (8, 16, 32) + ((64,) if mode == 64 else ())
    b = 'rbx' if mode == 64 else 'ebx'
    m = lambda w, d=8: f'{PTR[w]} ptr [{b} + {d}]'   # noqa: E731  rbx points into the memory buffer
    out = []
    add = lambda t, undef=0, adj=None, approx=False: out.append((t, undef, adj, approx, None))   # noqa: E731
    for w in W:
        a, s, c, d = REGS[w][0], REGS[w][3], REGS[w][2], REGS[w][3]
        im = 0x5a if w == 8 else 0x1234 if w == 16 else 0x7ffffff3
        for op in 'add sub and or xor cmp adc sbb test'.split():
            u = AF if op in ('and', 'or', 'xor', 'test') else 0
            add(f'{op} {a}, {s}', u); add(f'{op} {a}, {im}', u); add(f'{op} {m(w)}, {a}', u)
            if op != 'test':
                add(f'{op} {a}, {m(w)}', u); add(f'{op} {m(w)}, 3', u)
        for op in 'inc dec neg not'.split():
            add(f'{op} {s}'); add(f'{op} {m(w)}')
        add(f'mul {s}', SF | ZF | AF | PF); add(f'imul {s}', SF | ZF | AF | PF)
        if w > 8:
            add(f'imul {a}, {s}', SF | ZF | AF | PF); add(f'imul {a}, {s}, -7', SF | ZF | AF | PF); add(f'imul {a}, {m(w)}, 1000', SF | ZF | AF | PF)
        add(f'div {c}', ARITH, 'div'); add(f'idiv {c}', ARITH, 'div'); add(f'div {m(w)}', ARITH, 'div'); add(f'idiv {m(w)}', ARITH, 'div')
        for op in 'shl shr sar rol ror rcl rcr'.split():
            rot = op in ('rol', 'ror', 'rcl', 'rcr')
            one = 0 if rot else AF
            big = OF | (0 if rot else AF)
            cl = big | (CF if not rot and w < 32 else 0)   # a count past the operand width leaves CF undefined
            add(f'{op} {s}, 1', one); add(f'{op} {s}, 5', big); add(f'{op} {s}, cl', cl, 'cl'); add(f'{op} {m(w)}, cl', cl, 'cl')
        if w >= 32:
            for op in ('shld', 'shrd'):
                add(f'{op} {a}, {s}, 7', AF | OF); add(f'{op} {a}, {s}, cl', AF | OF | CF, 'cl'); add(f'{op} {m(w)}, {s}, 3', AF | OF)
        if w > 8:
            for op in 'bt bts btr btc'.split():
                add(f'{op} {a}, {s}', OF | SF | AF | PF); add(f'{op} {a}, 13', OF | SF | AF | PF); add(f'{op} {m(w)}, 9', OF | SF | AF | PF)
            for op in ('bsf', 'bsr'):
                add(f'{op} {a}, {s}', CF | OF | SF | AF | PF); add(f'{op} {a}, {m(w)}', CF | OF | SF | AF | PF)
            for op in ('tzcnt', 'lzcnt'):
                add(f'{op} {a}, {s}', OF | SF | AF | PF)
            add(f'popcnt {a}, {s}')
            for cc in CCS:
                add(f'cmov{cc} {a}, {s}'); add(f'cmov{cc} {a}, {m(w)}')
            add(f'movbe {a}, {m(w)}'); add(f'movbe {m(w)}, {a}')
        add(f'mov {a}, {s}'); add(f'mov {a}, {m(w)}'); add(f'mov {m(w)}, {a}'); add(f'mov {m(w)}, {im}')
        add(f'xchg {a}, {s}'); add(f'xchg {m(w)}, {a}')
        add(f'xadd {s}, {a}'); add(f'xadd {m(w)}, {a}')
        # locked forms (capstone names them "lock <op>"): each must do what the plain form does, atomically
        for op in 'add sub and or xor adc sbb'.split():
            add(f'lock {op} {m(w)}, {a}', AF if op in ('and', 'or', 'xor') else 0)
        for op in 'inc dec neg not'.split():
            add(f'lock {op} {m(w)}')
        add(f'lock xadd {m(w)}, {a}'); add(f'lock xchg {m(w)}, {a}')
        add(f'lock cmpxchg {m(w)}, {c}', KNOWN['cmpxchg'][0]); add(f'lock cmpxchg {m(w)}, {c}', KNOWN['cmpxchg'][0], 'meq')
        if w > 8:
            # the same locked forms at an address that crosses a 16-byte boundary (rbx is 16-aligned): an arm64
            # atomic there faults, so the lifter does them under a lock (DAISY_A64_UNALIGNED=0 turns that off)
            u = {16: 15, 32: 14, 64: 12}[w]
            n0 = len(out)
            for op in 'add xor adc'.split():
                add(f'lock {op} {m(w, u)}, {a}', AF if op == 'xor' else 0)
            add(f'lock inc {m(w, u)}'); add(f'lock neg {m(w, u)}'); add(f'lock not {m(w, u)}'); add(f'lock bts {m(w, u)}, 3', OF | SF | AF | PF)
            add(f'lock xadd {m(w, u)}, {a}'); add(f'xchg {m(w, u)}, {a}')
            add(f'lock cmpxchg {m(w, u)}, {c}', KNOWN['cmpxchg'][0]); add(f'lock cmpxchg {m(w, u)}, {c}', KNOWN['cmpxchg'][0], f'meq@{u}')
            PLAIN_X86.update(x[0] for x in out[n0:] if x[0].startswith('lock '))
            for op in 'bts btr btc'.split():
                # (an immediate bit offset: a register one reaches past the memory the states set up, as plain bts does)
                add(f'lock {op} {m(w)}, 9', OF | SF | AF | PF)
        for t, adj in ((f'cmpxchg {s}, {c}', None), (f'cmpxchg {m(w)}, {c}', None), (f'cmpxchg {s}, {c}', 'equal'), (f'cmpxchg {m(w)}, {c}', 'meq')):
            add(t, KNOWN['cmpxchg'][0], adj)
        if w in (32, 64):
            add(f'bswap {a}')
    for cc in CCS:
        add(f'set{cc} cl'); add(f'set{cc} byte ptr [{b} + 8]')
    for src in ('bl', 'bx', m(8), m(16)):
        add(f'movzx eax, {src}'); add(f'movsx eax, {src}')
        if mode == 64:
            add(f'movzx rax, {src}'); add(f'movsx rax, {src}')
    add('movzx ax, bl'); add('movsx ax, bl')
    if mode == 64:
        add('movsxd rax, ebx'); add(f'movsxd rax, {m(32)}'); add('mov rax, 0x123456789abcdef0'); add('mov eax, ebx')
        add('cdqe'); add('cqo'); add('cmpxchg16b xmmword ptr [rbx + 16]'); add('cmpxchg16b xmmword ptr [rbx + 16]', 0, 'meq16')
    add('cbw'); add('cwde'); add('cwd'); add('cdq')
    add(f'cmpxchg8b qword ptr [{b} + 8]'); add(f'cmpxchg8b qword ptr [{b} + 8]', 0, 'meq8')
    add(f'lock cmpxchg8b qword ptr [{b} + 8]'); add(f'lock cmpxchg8b qword ptr [{b} + 8]', 0, 'meq8')
    add(f'lock cmpxchg8b qword ptr [{b} + 12]'); add(f'lock cmpxchg8b qword ptr [{b} + 12]', 0, 'meq8@12')   # across 16 bytes
    add(f'lea eax, [{b} + {"rcx" if mode == 64 else "ecx"}*4 + 8]'); add(f'lea ax, [{b} + 3]')
    if mode == 64:
        add('lea rax, [rbx + rcx*8 - 100]'); add('lea eax, [rbx + rcx*2 + 5]'); add('lea r9, [r10 + r11]')
        add('add r8, r9'); add('sub r12d, r13d'); add('xor r14w, r15w'); add('mov r10b, sil'); add('shl r11, cl', AF | OF, 'cl')
        # RIP-relative addressing: the lifted 64-bit cases sit at the addresses cert_x86 runs them at, so the address
        # each one forms is the same on both halves (a load through rip would read code, which the lifted half does not map)
        add('lea rax, [rip + 0x1234]'); add('lea r9, [rip - 8]'); add('lea ecx, [rip + 0x7ffffff0]')
    add('lahf'); add('sahf'); add('clc'); add('stc'); add('cmc'); add('cld'); add('std')
    add('xlatb')
    for p in ('movs', 'stos', 'lods', 'scas', 'cmps'):
        for sz in 'bwd' + ('q' if mode == 64 else ''):
            add(f'{p}{sz}', 0, 'str')
            if p in ('movs', 'stos'):
                add(f'rep {p}{sz}', 0, 'rep')
            if p in ('scas', 'cmps'):
                add(f'repe {p}{sz}', 0, 'rep'); add(f'repne {p}{sz}', 0, 'rep')
    if mode == 64:
        add('push rax'); add('pop rcx'); add('push 0x12345'); add('push qword ptr [rbx + 8]'); add('pop qword ptr [rbx + 16]')
        add('pushfq'); add('popfq', 0, 'popf'); add('leave'); add('enter 16, 0'); add('push ax'); add('pop cx')
    # SSE and SSE2
    X = 'xmm1, xmm2'
    xm = f'xmm1, xmmword ptr [{b} + 16]'
    for op in ('add', 'sub', 'mul', 'div', 'min', 'max'):
        for k, wd in (('ss', 32), ('sd', 64)):
            add(f'{op}{k} {X}'); add(f'{op}{k} xmm1, {m(wd)}')
        for k in ('ps', 'pd'):
            add(f'{op}{k} {X}'); add(f'{op}{k} {xm}')
    for k, wd in (('ss', 32), ('sd', 64)):
        add(f'sqrt{k} {X}'); add(f'sqrt{k} xmm1, {m(wd)}')
    add('sqrtps xmm1, xmm2'); add('sqrtpd xmm1, xmm2')
    for op in ('rcpss', 'rcpps', 'rsqrtss', 'rsqrtps'):
        add(f'{op} {X}', 0, None, True)
    for op in 'andps andnps orps xorps andpd andnpd orpd xorpd pand pandn por pxor unpcklps unpckhps unpcklpd unpckhpd ' \
              'punpcklbw punpckhbw punpcklwd punpckhwd punpckldq punpckhdq punpcklqdq punpckhqdq packuswb packsswb packssdw packusdw ' \
              'pmullw pmulhw pmulhuw pmulld pmuludq pmaddwd psadbw paddusb paddusw psubusb psubusw paddsb paddsw psubsb psubsw ' \
              'pminub pmaxub pminsw pmaxsw pavgb pavgw'.split():
        add(f'{op} {X}'); add(f'{op} {xm}')
    for s in 'bwdq':
        add(f'padd{s} {X}'); add(f'psub{s} {xm}')
        if s != 'q':
            add(f'pcmpeq{s} {X}'); add(f'pcmpgt{s} {X}')
    for op in ('comiss', 'ucomiss', 'comisd', 'ucomisd'):
        add(f'{op} {X}')
    for op in 'psllw pslld psllq psrlw psrld psrlq psraw psrad'.split():
        add(f'{op} xmm1, 3'); add(f'{op} xmm1, 20'); add(f'{op} {X}', 0, 'shcount'); add(f'{op} {X}')
    add('pslldq xmm1, 5'); add('psrldq xmm1, 11')
    for t in ('shufps xmm1, xmm2, 0x1b', 'shufps xmm1, xmm2, 0xb1', 'shufpd xmm1, xmm2, 1', 'pshufd xmm1, xmm2, 0x4e',
              'pshuflw xmm1, xmm2, 0x1b', 'pshufhw xmm1, xmm2, 0x93', 'pinsrw xmm1, eax, 5', 'pextrw eax, xmm1, 3',
              'pmovmskb eax, xmm1', 'movmskps eax, xmm1', 'movmskpd eax, xmm1', 'movhlps xmm1, xmm2', 'movlhps xmm1, xmm2',
              'movaps xmm1, xmm2', 'movups xmm1, xmm2', f'movaps {xm}', f'movups xmm1, xmmword ptr [{b} + 9]',
              f'movaps xmmword ptr [{b} + 16], xmm1', f'movups xmmword ptr [{b} + 3], xmm1',
              'movss xmm1, xmm2', 'movsd xmm1, xmm2', f'movss xmm1, {m(32)}', f'movsd xmm1, {m(64)}',
              f'movss {m(32)}, xmm1', f'movsd {m(64)}, xmm1', f'movlps xmm1, {m(64)}', f'movhps xmm1, {m(64)}',
              f'movlpd xmm1, {m(64)}', f'movhpd xmm1, {m(64)}', f'movlps {m(64)}, xmm1', f'movhps {m(64)}, xmm1',
              'movd xmm1, eax', 'movd eax, xmm1', f'movd xmm1, {m(32)}', f'movd {m(32)}, xmm1', 'movq xmm1, xmm2',
              f'movq xmm1, {m(64)}', f'movq {m(64)}, xmm1', 'cvtss2sd xmm1, xmm2', 'cvtsd2ss xmm1, xmm2',
              'cvtsi2ss xmm1, eax', 'cvtsi2sd xmm1, eax', f'cvtsi2sd xmm1, {m(32)}', 'cvtss2si eax, xmm1',
              'cvttss2si eax, xmm1', 'cvtsd2si eax, xmm1', 'cvttsd2si eax, xmm1', 'cvtdq2ps xmm1, xmm2', 'cvtps2dq xmm1, xmm2',
              'cvttps2dq xmm1, xmm2', 'cvtps2pd xmm1, xmm2', 'cvtpd2ps xmm1, xmm2', 'cvtdq2pd xmm1, xmm2', 'cvttpd2dq xmm1, xmm2',
              'cvtpd2dq xmm1, xmm2', f'stmxcsr {m(32)}', f'movnti {m(32)}, eax'):
        add(t)
    # SSE3, SSSE3, SSE4.1 and SSE4.2: what a64_cpuid advertises
    for op in ('haddps hsubps haddpd hsubpd addsubps addsubpd pshufb pmaddubsw pmulhrsw phaddw phaddd phaddsw phsubw phsubd '
               'phsubsw pabsb pabsw pabsd psignb psignw psignd pmaxsb pmaxsd pmaxuw pmaxud pminsb pminsd pminuw pminud '
               'pcmpeqq pcmpgtq pmuldq movsldup movshdup phminposuw').split():
        add(f'{op} {X}'); add(f'{op} {xm}')
    for op, wd in (('pmovsxbw', 64), ('pmovsxbd', 32), ('pmovsxbq', 16), ('pmovsxwd', 64), ('pmovsxwq', 32), ('pmovsxdq', 64),
                   ('pmovzxbw', 64), ('pmovzxbd', 32), ('pmovzxbq', 16), ('pmovzxwd', 64), ('pmovzxwq', 32), ('pmovzxdq', 64), ('movddup', 64)):
        add(f'{op} {X}'); add(f'{op} xmm1, {m(wd)}')
    for t in ('palignr xmm1, xmm2, 5', 'palignr xmm1, xmm2, 19', f'palignr {xm}, 8', 'pblendw xmm1, xmm2, 0xa5', 'blendps xmm1, xmm2, 6',
              'blendpd xmm1, xmm2, 2', 'pblendvb xmm1, xmm2, xmm0', 'blendvps xmm1, xmm2, xmm0', 'blendvpd xmm1, xmm2, xmm0',
              'pinsrb xmm1, eax, 9', 'pinsrd xmm1, eax, 2', f'pinsrd xmm1, {m(32)}, 3', 'pextrb eax, xmm1, 13', 'pextrd eax, xmm1, 1',
              f'pextrd {m(32)}, xmm1, 2', 'extractps eax, xmm1, 3', 'insertps xmm1, xmm2, 0x9c', f'insertps xmm1, {m(32)}, 0x21',
              'roundps xmm1, xmm2, 0', 'roundps xmm1, xmm2, 1', 'roundpd xmm1, xmm2, 2',
              'roundpd xmm1, xmm2, 3', 'roundss xmm1, xmm2, 0', 'roundsd xmm1, xmm2, 3', 'roundps xmm1, xmm2, 4',
              'mpsadbw xmm1, xmm2, 5', 'dpps xmm1, xmm2, 0xf1', 'dppd xmm1, xmm2, 0x31', 'crc32 eax, bl', 'crc32 eax, bx', 'crc32 eax, ebx',
              f'crc32 eax, {m(32)}', f'crc32 eax, {m(8)}', f'crc32 eax, {m(16)}', f'movntdqa {xm}'):
        add(t)
    # SSE4.2 string compares: every element format x aggregation x polarity (64 imm8 values per instruction), imm bit 6
    # (index / mask selection) both ways for every format and aggregation, register operands; a spread of the same
    # with the second operand in memory. The states (adj 'pcmpstr') make strings that match: a small alphabet, zero
    # terminators at chosen elements, a's prefix copied into b, and explicit lengths around 0, 8 and 16 of both signs
    for mn in ('pcmpistri', 'pcmpistrm', 'pcmpestri', 'pcmpestrm'):
        for k in range(64):
            add(f'{mn} xmm1, xmm2, {k | ((k >> 4 ^ k >> 2) & 1) << 6:#x}', 0, 'pcmpstr')
        for k in (0x00, 0x0c, 0x44, 0x1a, 0x39, 0x47, 0x74, 0x2d, 0x0e, 0x7b):
            add(f'{mn} xmm1, {m(128)}, {k:#x}', 0, 'pcmpstr')
    # ptest: the manual clears OF SF AF PF; Rosetta leaves them as they were, so only ZF and CF are compared
    add('ptest xmm1, xmm2', 0x894); add(f'ptest {xm}', 0x894)
    if mode == 64:
        for t in ('pinsrq xmm1, rax, 1', 'pextrq rax, xmm1, 1', 'crc32 rax, rbx', 'crc32 rax, bl', f'crc32 rax, {m(64)}', f'crc32 rax, {m(8)}'):
            add(t)
        # pcmpestri/pcmpestrm with REX.W read their lengths from rax and rdx (the assembler has no spelling for it):
        # 66 48 0f 3a 61/60 ca ib = xmm1, xmm2; 66 48 0f 3a 61/60 4b 08 ib = xmm1, [rbx + 8]
        for op in (0x61, 0x60):
            for k in (0x00, 0x0c, 0x18, 0x4d, 0x36, 0x71):
                add(f'.byte 0x66, 0x48, 0x0f, 0x3a, {op:#x}, 0xca, {k:#x}', 0, 'pcmpstr')
            add(f'.byte 0x66, 0x48, 0x0f, 0x3a, {op:#x}, 0x4b, 0x08, 0x0c', 0, 'pcmpstr')
        # the VEX forms (offered with AVX): the same operation; vpcmpXstrm also clears the upper half of ymm0
        for mn in ('vpcmpistri', 'vpcmpistrm', 'vpcmpestri', 'vpcmpestrm'):
            for k in (0x00, 0x0c, 0x58, 0x3d):
                add(f'{mn} xmm1, xmm2, {k:#x}', 0, 'pcmpstr')
            add(f'{mn} xmm1, xmmword ptr [rbx + 8], 0x0c', 0, 'pcmpstr')
    if mode == 64:
        for t in ('movq xmm1, rax', 'movq rax, xmm1', 'cvtsi2ss xmm1, rax', 'cvtsi2sd xmm1, rax', 'cvtss2si rax, xmm1',
                  'cvttss2si rax, xmm1', 'cvtsd2si rax, xmm1', 'cvttsd2si rax, xmm1', 'movnti qword ptr [rbx + 8], rax',
                  'addps xmm9, xmm10', 'pxor xmm15, xmm8'):
            add(t)
    if mode == 64:
        avx_cases(add)
    # x87: undef carries X87 (an x87 case) and the C0-C3 bits to compare
    C0, C1, C2, C3 = 0x100, 0x200, 0x400, 0x4000
    fx = lambda t, cmp=0, adj=None, approx=False: out.append((t, X87 | cmp << 16, adj or 'x87', approx, None))   # noqa: E731
    for t in ('fld st(1)', 'fld st(2)', f'fld {m(32)}', f'fld {m(64)}', f'fild {m(16)}', f'fild {m(32)}', f'fild {m(64)}',
              'fld1', 'fldz', 'fldpi', 'fldl2e', 'fldl2t', 'fldlg2', 'fldln2', 'fst st(2)', 'fstp st(1)', f'fst {m(32)}',
              f'fst {m(64)}', f'fstp {m(32)}', f'fstp {m(64)}', f'fstp tbyte ptr [{b} + 8]', 'fxch st(1)', 'fxch st(2)',
              'fchs', 'fabs', 'fsqrt', 'fscale', 'fxtract', 'fincstp', 'fdecstp', 'ffree st(1)', 'fninit', 'fnclex',
              f'fnstcw {m(16)}', 'fnstsw ax', f'fnstsw {m(16)}'):
        fx(t, 0x4700 if t.startswith(('fnstsw', 'fninit')) else 0)
    fx(f'fld tbyte ptr [{b} + 8]', 0, 'm80')
    fx(f'fldcw {m(16)}', 0, 'fcw')
    for t in (f'fist {m(16)}', f'fist {m(32)}', f'fistp {m(16)}', f'fistp {m(32)}', f'fistp {m(64)}', 'frndint'):
        fx(t, 0, 'rc')
    for t in (f'fisttp {m(16)}', f'fisttp {m(32)}', f'fisttp {m(64)}'):
        fx(t)
    for op in ('fadd', 'fsub', 'fsubr', 'fmul', 'fdiv', 'fdivr'):
        for t in (f'{op} st, st(2)', f'{op} st(2), st', f'{op} {m(32)}', f'{op} {m(64)}', f'{op}p st(1), st', f'fi{op[1:]} {m(32)}', f'fi{op[1:]} {m(16)}'):
            fx(t)
    for t in ('fcom st(1)', 'fcomp st(2)', 'fcompp', f'fcom {m(32)}', f'fcomp {m(64)}', f'ficom {m(32)}', f'ficomp {m(16)}', 'ftst',
              'fucom st(1)', 'fucomp st(1)', 'fucompp'):
        fx(t, C0 | C2 | C3)
    fx('fxam', C0 | C1 | C2 | C3)
    for t in ('fcomi st, st(1)', 'fucomi st, st(2)', 'fcomip st, st(1)', 'fucomip st, st(1)'):
        out.append((t, X87 | (OF | SF | AF), 'x87', False, None))
    fx('fprem', C0 | C1 | C2 | C3); fx('fprem1', C0 | C1 | C2 | C3)
    for t in ('fsin', 'fcos', 'fsincos', 'fptan', 'fpatan', 'f2xm1', 'fyl2x', 'fyl2xp1'):
        fx(t, C2, 'x87trig' if t in ('fsin', 'fcos', 'fsincos', 'fptan') else 'x87small', True)
    invalid_cases(out, b, mode, X87)
    return [(t, u | nan_known(t), *rest) for t, u, *rest in out]


X87 = 1 << 31


def invalid_cases(out, b, mode, x87):
    """invalid operations and NaN operands on purpose (state 'fpinv', the table INV): 0/0, inf - inf, 0 * inf, the
    root of a negative, conversions of infinities and NaNs, and two NaNs that differ in sign or significand. x86 makes
    the negative indefinite (0xfff8... / 0xffc00000) where arm64 makes a positive default NaN; the x87 picks between two
    NaNs by significand, SSE takes the first operand's. The x87 texts end in a comment so they differ from the random
    state cases of the same instruction; C0-C3 are not compared (the value, top and tags are)."""
    inv = ' # invalid'
    for op in ('fadd', 'fsub', 'fsubr', 'fmul', 'fdiv', 'fdivr'):
        for t in (f'{op} st, st(1)', f'{op} st(1), st', f'{op} dword ptr [{b} + 24]', f'{op} qword ptr [{b} + 32]',
                  f'{op}p st(2), st', f'fi{op[1:]} dword ptr [{b} + 40]'):
            out.append((t + inv, x87, 'fpinv', False, None))
    for t in ('fsqrt', 'fsin', 'fcos', 'fscale', 'fprem', 'fprem1', 'fpatan', 'fyl2x', f'fld qword ptr [{b} + 32]',
              f'fld dword ptr [{b} + 24]', f'fstp qword ptr [{b} + 8]', f'fstp dword ptr [{b} + 8]', f'fstp tbyte ptr [{b} + 8]',
              f'fistp dword ptr [{b} + 8]'):
        # transcendental results within 4 units of the last place (as the random-state cases); a NaN must still match
        # bit for bit (cmp87 compares the bytes first, and a NaN is never within a distance)
        out.append((t + inv, x87, 'fpinv', t in ('fsin', 'fcos', 'fpatan', 'fyl2x'), None))
    S, D = 'xmm3, xmm4', 'xmm5, xmm6'   # INV's pairs: single precision in xmm3/xmm4, double in xmm5/xmm6
    for op in ('add', 'sub', 'mul', 'div'):
        for t in (f'{op}ss {S}', f'{op}ss xmm3, dword ptr [{b} + 24]', f'{op}sd {D}', f'{op}sd xmm5, qword ptr [{b} + 32]',
                  f'{op}ps {S}', f'{op}pd {D}'):
            out.append((t, 0, 'fpinv', False, None))
    for t in (f'sqrtss {S}', f'sqrtsd {D}', f'sqrtsd xmm5, qword ptr [{b} + 32]', f'sqrtps {S}', f'sqrtpd {D}',
              'cvtss2sd xmm5, xmm4', 'cvtsd2ss xmm3, xmm6', 'cvtps2pd xmm5, xmm4', 'cvtpd2ps xmm3, xmm6', 'cvtps2dq xmm3, xmm4',
              'cvttps2dq xmm3, xmm4', 'cvtpd2dq xmm3, xmm6', 'cvttpd2dq xmm3, xmm6', 'cvtss2si eax, xmm4', 'cvttss2si eax, xmm4',
              'cvtsd2si eax, xmm6', 'cvttsd2si eax, xmm6') + (('cvtss2si rax, xmm4', 'cvttsd2si rax, xmm6') if mode == 64 else ()):
        out.append((t, 0, 'fpinv', False, None))
    if mode == 64:
        for t in ('vaddss xmm3, xmm3, xmm4', 'vmulsd xmm5, xmm5, xmm6', 'vdivsd xmm5, xmm5, xmm6', 'vsqrtsd xmm5, xmm5, xmm6',
                  'vsubps ymm3, ymm3, ymm4', 'vdivpd ymm5, ymm5, ymm6', 'vsqrtpd ymm5, ymm6'):
            out.append((t, 0, 'fpinv', False, None))


# the 'fpinv' operand pairs, as (double bits, single bits): a is ST(0), xmm3 / xmm5; b is ST(1) and ST(2), xmm4 /
# xmm6; the memory operand is b, or a signalling NaN where INV_MEM says (the x87 registers never hold one: the x86
# half loads them through the 80-bit format, which quiets it)
_Z, _NZ, _I, _NI = (0, 0), (1 << 63, 1 << 31), (0x7ff0000000000000, 0x7f800000), (0xfff0000000000000, 0xff800000)
_QN, _NQN = (0x7ff8000000000000, 0x7fc00000), (0xfff8000000000000, 0xffc00000)
_PQ, _NPQ = (0x7ff8000000000123, 0x7fc00123), (0xfffc000000000000, 0xffe00000)   # payloads: NPQ's significand is larger
_SN = (0x7ff0000000000001, 0x7f800001)


def _fv(v): return (struct.unpack('<Q', struct.pack('<d', v))[0], struct.unpack('<I', struct.pack('<f', v))[0])


INV = [(_Z, _Z), (_I, _I), (_I, _NI), (_NZ, _Z), (_I, _Z), (_Z, _I), (_NI, _NZ), (_QN, _NQN),
       (_PQ, _NPQ), (_fv(-3.0), _Z), (_NI, _fv(2.0)), (_NQN, _fv(1.0)), (_fv(1.0), _NPQ), (_NZ, _NI), (_NI, _I), (_I, _PQ)]
INV_MEM = {8: _SN, 14: _SN}


def inv_state(s, x, mem, st, top):
    """state s of the 'fpinv' cases (no random numbers: the other cases' states stay as they were)"""
    a, bb = INV[s]
    mb = INV_MEM.get(s, bb)
    for i, v in enumerate((a, bb, bb)):
        st[(top + i) & 7] = struct.unpack('<d', struct.pack('<Q', v[0]))[0]
    struct.pack_into('<I', mem, 128 + 24, mb[1]); struct.pack_into('<Q', mem, 128 + 32, mb[0])
    struct.pack_into('<I', mem, 128 + 40, 0 if s % 2 == 0 else 3)   # fidiv by 0: 0/0 is invalid, x/0 is not
    lane = lambda k: INV[(s + k) % 16]   # noqa: E731  the other lanes take the next rows
    x[3] = struct.pack('<4I', *(lane(k)[0][1] for k in range(4)))
    x[4] = struct.pack('<4I', *((INV_MEM.get(s, lane(k)[1]) if k == 0 else lane(k)[1])[1] for k in range(4)))
    x[5] = struct.pack('<2Q', *(lane(k)[0][0] for k in range(2)))
    x[6] = struct.pack('<2Q', *((INV_MEM.get(s, lane(k)[1]) if k == 0 else lane(k)[1])[0] for k in range(2)))
# Rosetta flips the sign of a NaN that a horizontal subtract, addsub or a negating FMA passes through; the manual (and
# the lifter) pass it unchanged. Those forms compare everything but the sign of a lane that is a NaN on both sides.
NANSIGN, NAN64 = 1 << 32, 1 << 33
NAN_KNOWN = ('hsubps', 'hsubpd', 'addsubps', 'addsubpd', 'fmsub', 'fnm', 'fmaddsub', 'fmsubadd')


def nan_known(t):
    m = t.split()[0]; m = m[1:] if m.startswith('v') else m
    if not m.startswith(NAN_KNOWN):
        return 0
    return NANSIGN | (NAN64 if m.endswith(('pd', 'sd')) else 0)


def nan_unsign(regs, w):
    out = []
    for b in regs:
        b = bytearray(b)
        for o in range(0, 16, w):
            v = int.from_bytes(b[o:o + w], 'little'); e = (v >> (52 if w == 8 else 23)) & (0x7ff if w == 8 else 0xff)
            if e == (0x7ff if w == 8 else 0xff) and v & ((1 << (52 if w == 8 else 23)) - 1):
                b[o + w - 1] &= 0x7f
        out.append(bytes(b))
    return out


def branches(mode):
    """branch cases, encoded here (the target must sit at a fixed place in the slot): (name, undef, adj, approx,
    (instruction bytes, target offset)). The target offset is where the x86 half puts its "taken" exit and the
    lifted half a one-byte instruction."""
    T = 36
    out = []

    def br(name, enc, adj='br', rel=None):
        # rel: the size of the displacement at the end of enc, filled in to reach T
        if rel:
            L = len(enc) + rel
            enc = bytes(enc) + (T - L).to_bytes(rel, 'little', signed=True)
        out.append((name, 0, adj, False, (bytes(enc), T)))
    for k, cc in enumerate(CCS):
        br(f'j{cc} rel8', [0x70 + k], rel=1); br(f'j{cc} rel32', [0x0f, 0x80 + k], rel=4)
    br('jmp rel8', [0xeb], rel=1); br('jmp rel32', [0xe9], rel=4)
    br('loop', [0xe2], 'cx', 1); br('loope', [0xe1], 'cx', 1); br('loopne', [0xe0], 'cx', 1)
    if mode == 32:
        br('jecxz', [0xe3], 'cx', 1)
    else:
        br('jrcxz', [0xe3], 'cx', 1); br('jecxz', [0x67, 0xe3], 'cx', 1)
        br('call rel32', [0xe8], rel=4)
        # indirect: the state puts the target's address where the instruction reads it
        br('jmp rax', [0xff, 0xe0], 'ind_rax'); br('call rax', [0xff, 0xd0], 'ind_rax')
        br('jmp qword ptr [rbx + 8]', [0xff, 0x63, 0x08], 'ind_mem'); br('call qword ptr [rbx + 8]', [0xff, 0x53, 0x08], 'ind_mem')
        br('ret', [0xc3], 'ind_ret'); br('ret 8', [0xc2, 0x08, 0x00], 'ind_ret')
    return out


def f80(v):
    """a double as the x87 80-bit format"""
    u = struct.unpack('<Q', struct.pack('<d', v))[0]
    sg, e, fr = u >> 63, (u >> 52) & 0x7ff, u & ((1 << 52) - 1)
    if e == 0x7ff:
        m, e2 = (1 << 63) | (fr << 11), 0x7fff
    elif e == 0:
        if fr == 0:
            m, e2 = 0, 0
        else:
            sh = 53 - fr.bit_length()            # shift that brings the top set bit to bit 52
            m, e2 = (fr << (11 + sh)), 1 - 1023 + 16383 - sh
    else:
        m, e2 = (1 << 63) | (fr << 11), e - 1023 + 16383
    return struct.pack('<QH', m, e2 | sg << 15)


X87_SPECIAL = [float('inf'), float('-inf'), float('nan'), 0.0, -0.0, 1e300, -1e-310, 0.5, -3.0]


def x87val(rnd, s, adj):
    k = s % 4
    if adj == 'x87trig':   # within the range where the x87's and libm's reductions agree
        return rnd.uniform(-3.0, 3.0)
    if adj == 'x87small':  # f2xm1 needs |x| <= 1; fyl2x, fyl2xp1 and fpatan take these too
        return rnd.uniform(-0.9, 0.9) if k else rnd.uniform(0.01, 0.9)
    if k == 0: return rnd.uniform(-1000, 1000)
    if k == 1: return float(rnd.randint(-20, 20))
    if k == 2: return rnd.choice(X87_SPECIAL)
    return rnd.uniform(-10, 10)


# ---------------------------------------------------------------------------------------------------------------
# states

def f32(v): return struct.pack('<f', v)
def f64(v): return struct.pack('<d', v)


SPECIAL_F32 = [b'\x00\x00\xc0\x7f', b'\x01\x00\x80\x7f', b'\x00\x00\x80\x7f', b'\x00\x00\x80\xff', b'\x00\x00\x00\x80',
               b'\x01\x00\x00\x00', f32(1.0), f32(-1.5), f32(3e9), f32(-3e9), f32(0.5), f32(2.5)]
SPECIAL_F64 = [b'\x00\x00\x00\x00\x00\x00\xf8\x7f', b'\x01\x00\x00\x00\x00\x00\xf0\x7f', b'\x00\x00\x00\x00\x00\x00\xf0\xff',
               b'\x00' * 7 + b'\x80', b'\x01' + b'\x00' * 7, f64(1.0), f64(-2.5), f64(1e19), f64(-3e9), f64(0.5), f64(1.5)]
SPECIAL_INT = [0, 1, 0xffffffffffffffff, 0x80000000, 0x7fffffff, 0x8000000000000000, 0x7fffffffffffffff, 0xff, 0x80, 0x8000, 0xffff]


def xval(rnd, s):
    k = s % 4
    if k == 0:   # ordinary single precision values
        return b''.join(f32(rnd.choice((1, -1)) * rnd.uniform(0, 1000) * 2.0 ** rnd.randint(-8, 8)) for _ in range(4))
    if k == 1:   # ordinary double precision values
        return b''.join(f64(rnd.choice((1, -1)) * rnd.uniform(0, 1e6) * 2.0 ** rnd.randint(-20, 20)) for _ in range(2))
    if k == 2:   # infinities, NaNs, signed zeros, denormals, values past the integer range (so inf - inf, 0 * inf...)
        return b''.join(rnd.choice(SPECIAL_F32) for _ in range(4)) if s % 8 == 2 else b''.join(rnd.choice(SPECIAL_F64) for _ in range(2))
    return bytes(rnd.getrandbits(8) for _ in range(16))


# pcmpXstrX states: alphabets small enough that elements match (signed and unsigned bytes and words differ on the
# third); explicit lengths in and past 0..16 of both signs, INT_MIN, and 64-bit values whose low half says otherwise
PCMP_ALPHA = (b'ab', b'abcz', bytes((1, 0x7f, 0x80, 0xff, 0x41)), b'aAzZ09')
PCMP_LEN = (0, 1, 2, 3, 5, 7, 8, 9, 15, 16, 17, 100, -1, -3, -8, -9, -16, -17, 0x7fffffff, 0x80000000,
            0xfffffffffffffffd, 0x8000000000000000, 0x100000003, 0xffffffff00000005)


def pcmpstr_vals(rnd, s):
    al = PCMP_ALPHA[s % 4]
    a = bytearray(rnd.choice(al) for _ in range(16)); b = bytearray(rnd.choice(al) for _ in range(16))
    if s % 4 == 3:
        a[:6] = b'azAZ09'   # three ranges, for the range aggregation
    za = (None, 2, 6, 0, 11, None, 4, 15)[s % 8]          # a zero byte and its word: the end of an implicit string
    zb = (None, None, 9, 14, 1, 0, None, 7)[s * 3 % 8]
    if s % 2:   # b holds a's first elements at j (cut off where b ends: a partial match at the end)
        k = za if za else 4; j = rnd.randrange(16); n = min(k, 16 - j); b[j:j + n] = a[:n]
    for v, z in ((a, za), (b, zb)):
        if z is not None:
            v[z] = 0; v[z ^ 1] = 0
    return bytes(a), bytes(b), rnd.choice(PCMP_LEN), rnd.choice(PCMP_LEN)


def states(mode, adj, rnd, taddr=0):
    B = BUF[mode]
    mask = 0xffffffff if mode == 32 else 0xffffffffffffffff
    out = []
    for s in range(NST):
        r = []
        for k in range(16):
            v = rnd.choice(SPECIAL_INT) if s % 3 == 1 else rnd.getrandbits(64) if s % 3 == 0 else rnd.getrandbits(rnd.choice((4, 8, 16, 31)))
            r.append(v & mask if k < 8 else (v if mode == 64 else 0))
        # rbx, rsp, rbp, rsi, rdi point into the memory buffer (every memory operand is [rbx + d])
        r[3], r[4], r[5], r[6], r[7] = B + 128, B + 448, B + 320, B + 192, B + 256
        fl = (rnd.getrandbits(12) & ARITH) | 0x202
        if adj == 'cl':
            r[1] = (r[1] & ~0xff) | (s * 5 % 70 if s % 2 else r[1] & 0xff)   # counts 0..69 and random ones
        elif adj == 'div' and s % 2:
            r[2] = 0; r[0] &= 0xff; r[1] |= 1   # a small dividend and a divisor that is not 0: these divide, not fault
        elif adj in ('rep', 'str'):
            r[1] = s % 9 if adj == 'rep' else r[1]
            if s >= NST // 2: fl |= DF
        mem = bytearray(rnd.getrandbits(8) for _ in range(MEM))
        if adj == 'div' and s % 2:
            mem[136] |= 1   # the memory divisor's low byte is not 0
        if adj == 'popf':   # the value popfq loads: arithmetic flags and DF only (the trap and other system bits stay out)
            struct.pack_into('<Q', mem, 448, (rnd.getrandbits(12) & (ARITH | DF)) | 0x202)
        kind, _, at = (adj or '').partition('@')   # "meq@14": the operand is at rbx + 14 instead of + 8
        at = int(at) if at else 8
        if kind in ('meq', 'meq8', 'meq16') and s % 2:
            # memory equal to the comparand, so the exchange happens
            if kind == 'meq':
                struct.pack_into('<Q', mem, 128 + at, r[0])
            elif kind == 'meq8':
                struct.pack_into('<II', mem, 128 + at, r[0] & 0xffffffff, r[2] & 0xffffffff)
            else:
                struct.pack_into('<QQ', mem, 128 + 16, r[0], r[2])
        if adj == 'equal' and s % 2:
            r[2] = r[0]   # the destination (rdx) equal to the comparand (rax), so the exchange happens
        x = [xval(rnd, s + k) for k in range(16)]
        if adj == 'pcmpstr':   # xmm1 and xmm2 (and the same at [rbx + 8]) are the strings; rax and rdx the lengths
            x[1], x[2], la, lb = pcmpstr_vals(rnd, s)
            r[0], r[2] = la & mask, lb & mask
            mem[136:152] = x[2]
        if adj == 'shcount':
            x[2] = struct.pack('<Q', s * 3 % 70) + x[2][8:]   # shift counts below and past the lane width
        if mode == 32:
            x[8:] = [b'\x00' * 16] * 8
        # x87: three values on the stack (ST0-ST2), the rest empty, at one of three tops
        top = (5, 6, 2)[s % 3]; tag = [1] * 8; st = [0.0] * 8
        for i in range(3):
            tag[(top + i) & 7] = 0; st[(top + i) & 7] = x87val(rnd, s + i, adj)
        fcw = 0x27f | ((s % 4) << 10 if adj == 'rc' else 0)
        if adj == 'fcw':
            struct.pack_into('<H', mem, 136, 0x27f | (s % 4) << 10)
        if adj == 'm80':
            mem[136:146] = f80(x87val(rnd, s, None))
        if adj == 'fpinv':
            inv_state(s, x, mem, st, top)
        if adj == 'cx':
            r[1] = (0, 1, 2, 3, 0x100000000, 0x100000001, 0xffffffff, rnd.getrandbits(64))[s % 8] & mask
        if adj == 'ind_rax':
            r[0] = taddr
        if adj == 'ind_mem':
            struct.pack_into('<Q', mem, 136, taddr)
        if adj == 'ind_ret':
            struct.pack_into('<Q', mem, 448, taddr)
        yh = [xval(rnd, s + k + 7) for k in range(16)]
        if mode == 32:
            yh[8:] = [b'\x00' * 16] * 8
        if adj == 'vcount':   # per-element shift counts below and past the width (even dwords small, odd 0: small qwords too)
            x[3] = struct.pack('<4I', (s * 7) % 40, 0, (s * 5 + 3) % 70, 0); yh[3] = struct.pack('<4I', (s * 3 + 30) % 66, 0, s % 9, 0)
        if adj in ('gidxd', 'gidxq'):   # gather indexes that stay inside the memory buffer: [rbx + 4 * idx + 8] < MEM
            fm = '<8I' if adj == 'gidxd' else '<4Q'; v = [(s * 5 + 3 * k) % 40 for k in range(8 if adj == 'gidxd' else 4)]
            b2 = struct.pack(fm, *v); x[2], yh[2] = b2[:16], b2[16:]
        out.append((r, fl, 0x1f80, x, bytes(mem), (top, fcw, 0, tag, st), yh))
    return out



def avx_cases(add):
    """AVX, AVX2, FMA, BMI1/2: every VEX form a64_cpuid offers, at 128 and 256 bits, register and memory, with the
    destination also a source (the copy into a temporary must not lose it)"""
    y, x = 'ymmword ptr [rbx + 8]', 'xmmword ptr [rbx + 8]'
    q, d = 'qword ptr [rbx + 8]', 'dword ptr [rbx + 8]'
    lane = ('addps subps mulps divps minps maxps andps andnps orps xorps addpd subpd mulpd divpd minpd maxpd andpd orpd xorpd '
            'unpcklps unpckhps unpcklpd unpckhpd paddb paddw paddd paddq psubb psubw psubd psubq paddsb paddsw paddusb paddusw '
            'psubsb psubsw psubusb psubusw pmullw pmulhw pmulhuw pmulld pmuludq pmuldq pmaddwd pmaddubsw pmulhrsw psadbw pavgb pavgw '
            'pminub pmaxub pminsw pmaxsw pminsb pmaxsb pminsd pmaxsd pminud pmaxud pminuw pmaxuw pand pandn por pxor pcmpeqb pcmpeqw '
            'pcmpeqd pcmpeqq pcmpgtb pcmpgtw pcmpgtd pcmpgtq punpcklbw punpcklwd punpckldq punpcklqdq punpckhbw punpckhwd punpckhdq '
            'punpckhqdq packsswb packssdw packuswb packusdw pshufb psignb psignw psignd phaddw phaddd phaddsw phsubw phsubd phsubsw '
            'haddps hsubps haddpd hsubpd addsubps addsubpd').split()
    for op in lane:
        add(f'v{op} xmm1, xmm2, xmm3'); add(f'v{op} ymm4, ymm5, {y}'); add(f'v{op} ymm3, ymm2, ymm3')
    for op in 'addss subss mulss divss minss maxss sqrtss addsd subsd mulsd divsd minsd maxsd sqrtsd'.split():
        add(f'v{op} xmm1, xmm2, xmm3'); add(f'v{op} xmm1, xmm2, {d if op.endswith("ss") else q}')
    for op in 'sqrtps sqrtpd cvtdq2ps cvtps2dq cvttps2dq movaps movups movdqa movdqu movapd movupd movddup movsldup movshdup pabsb pabsw pabsd'.split():
        add(f'v{op} ymm1, ymm2'); add(f'v{op} xmm1, xmm2')
        if op not in ('movaps', 'movdqa', 'movapd'):
            add(f'v{op} ymm1, {y}')
    for t in ('vmovaps ymm1, ymmword ptr [rbx + 24]', f'vmovups {y}, ymm1', 'vmovaps ymmword ptr [rbx + 24], ymm1',
              'vmovdqu xmmword ptr [rbx + 3], xmm1', f'vlddqu ymm1, {y}', 'vmovntdq ymmword ptr [rbx + 24], ymm1',
              'vpshufd ymm1, ymm2, 0x1b', 'vpshuflw ymm1, ymm2, 0x1b', 'vpshufhw ymm1, ymm2, 0x93', f'vpshufd xmm1, {x}, 0x4e',
              'vshufps ymm1, ymm2, ymm3, 0xb1', 'vshufpd ymm1, ymm2, ymm3, 5', 'vshufpd ymm1, ymm2, ymm3, 0xa',
              'vblendps ymm1, ymm2, ymm3, 0x6c', 'vblendpd ymm1, ymm2, ymm3, 9', 'vpblendw ymm1, ymm2, ymm3, 0xa5',
              'vpalignr ymm1, ymm2, ymm3, 5', 'vpalignr ymm1, ymm2, ymm3, 19', 'vmpsadbw ymm1, ymm2, ymm3, 0x2d',
              'vdpps ymm1, ymm2, ymm3, 0xf1', 'vroundps ymm1, ymm2, 1', 'vroundpd ymm1, ymm2, 2', 'vpslldq ymm1, ymm2, 5',
              'vpsrldq ymm1, ymm2, 11', 'vpblendd ymm1, ymm2, ymm3, 0x5a', 'vpblendd xmm1, xmm2, xmm3, 5',
              'vbroadcastss ymm1, ' + d, 'vbroadcastss xmm1, xmm2', 'vbroadcastss ymm1, xmm2', 'vbroadcastsd ymm1, xmm2',
              'vbroadcastsd ymm1, ' + q, 'vbroadcastf128 ymm1, ' + x, 'vbroadcasti128 ymm1, ' + x,
              'vpbroadcastb xmm1, xmm2', 'vpbroadcastb ymm1, xmm2', 'vpbroadcastw ymm1, word ptr [rbx + 8]', 'vpbroadcastd ymm1, xmm2',
              'vpbroadcastd xmm1, ' + d, 'vpbroadcastq ymm1, xmm2', 'vpbroadcastq ymm1, ' + q,
              'vinsertf128 ymm1, ymm2, xmm3, 1', 'vinsertf128 ymm1, ymm2, xmm3, 0', 'vinserti128 ymm1, ymm2, ' + x + ', 1',
              'vinserti128 ymm2, ymm2, xmm2, 1', 'vextractf128 xmm1, ymm2, 1', 'vextracti128 xmm1, ymm2, 0',
              'vextracti128 ' + x + ', ymm2, 1', 'vperm2f128 ymm1, ymm2, ymm3, 0x21', 'vperm2i128 ymm1, ymm2, ' + y + ', 0x13',
              'vperm2i128 ymm1, ymm2, ymm3, 0x08', 'vperm2f128 ymm3, ymm2, ymm3, 0x30', 'vpermq ymm1, ymm2, 0x1b',
              'vpermpd ymm1, ' + y + ', 0x4e', 'vpermq ymm2, ymm2, 0x93', 'vpermd ymm1, ymm2, ymm3', 'vpermps ymm1, ymm2, ' + y,
              'vpermilps ymm1, ymm2, 0x1b', 'vpermilps xmm1, xmm2, xmm3', 'vpermilps ymm1, ymm2, ymm3', 'vpermilpd ymm1, ymm2, 5',
              'vpermilpd ymm1, ymm2, ymm3', 'vpermilpd xmm1, xmm2, 1', 'vblendvps ymm1, ymm2, ymm3, ymm4',
              'vblendvpd xmm1, xmm2, xmm3, xmm4', 'vpblendvb ymm1, ymm2, ' + y + ', ymm4', 'vpblendvb xmm4, xmm2, xmm3, xmm4',
              'vcvtdq2pd ymm1, xmm2', 'vcvtdq2pd ymm2, xmm2', 'vcvtps2pd ymm1, ' + x, 'vcvtpd2ps xmm1, ymm2', 'vcvtpd2ps xmm1, ' + y,
              'vcvttpd2dq xmm1, ymm2', 'vcvtpd2dq xmm1, ymm2', 'vcvtpd2ps xmm1, xmm2', 'vcvtdq2pd xmm1, xmm2',
              'vmovmskps eax, ymm1', 'vmovmskpd eax, ymm1', 'vpmovmskb eax, ymm1', 'vmovmskps eax, xmm1', 'vpmovmskb eax, xmm1',
              'vmaskmovps ymm1, ymm2, ' + y, 'vmaskmovps ' + y + ', ymm2, ymm3', 'vpmaskmovd xmm1, xmm2, ' + x,
              'vpmaskmovq ' + y + ', ymm2, ymm3', 'vmaskmovpd xmm1, xmm2, ' + x,
              'vmovaps xmm1, xmm2', 'vmovss xmm1, xmm2, xmm3', 'vmovss xmm1, ' + d, 'vmovss ' + d + ', xmm1', 'vmovsd xmm1, xmm2, xmm3',
              'vmovsd xmm1, ' + q, 'vmovd xmm1, eax', 'vmovd eax, xmm1', 'vmovq xmm1, rax', 'vmovq rax, xmm1', 'vmovq xmm1, xmm2',
              'vmovhps xmm1, xmm2, ' + q, 'vmovhps ' + q + ', xmm1', 'vmovlps xmm1, xmm2, ' + q, 'vmovhlps xmm1, xmm2, xmm3',
              'vmovlhps xmm1, xmm2, xmm3', 'vcvtsi2ss xmm1, xmm2, eax', 'vcvtsi2sd xmm1, xmm2, rax', 'vcvtss2sd xmm1, xmm2, xmm3',
              'vcvtsd2ss xmm1, xmm2, xmm3', 'vcvttss2si eax, xmm1', 'vcvtsd2si rax, xmm1', 'vpinsrw xmm1, xmm2, eax, 5',
              'vpinsrb xmm1, xmm2, eax, 9', 'vpinsrd xmm1, xmm2, eax, 2', 'vpinsrq xmm1, xmm2, rax, 1', 'vpextrw eax, xmm1, 3',
              'vpextrb eax, xmm1, 13', 'vpextrd eax, xmm1, 1', 'vpextrq rax, xmm1, 1', 'vextractps eax, xmm1, 3',
              'vinsertps xmm1, xmm2, xmm3, 0x9c', 'vroundss xmm1, xmm2, xmm3, 1', 'vroundsd xmm1, xmm2, xmm3, 2',
              'vcomiss xmm1, xmm2', 'vucomisd xmm1, xmm2', 'vpsrlw xmm1, xmm2, 3', 'vpcmpeqd xmm1, xmm1, xmm1', 'vpxor xmm1, xmm1, xmm1',
              'vpabsw ymm1, ymm2', 'vzeroupper', 'vzeroall', 'vpmovzxbw xmm1, xmm2'):
        add(t)
    add('vptest ymm1, ymm2', 0x894); add('vptest xmm1, xmm2', 0x894); add('vptest ymm1, ' + y, 0x894)
    for op in 'psllw pslld psllq psrlw psrld psrlq psraw psrad'.split():
        add(f'v{op} ymm1, ymm2, 3'); add(f'v{op} ymm1, ymm2, 20'); add(f'v{op} ymm1, ymm3, xmm2', 0, 'shcount'); add(f'v{op} xmm1, xmm3, xmm2', 0, 'shcount')
    for op in 'vpsllvd vpsrlvd vpsravd vpsllvq vpsrlvq'.split():
        # counts come from 'vcount' only: given a count with high bits set and a low byte under the width, Rosetta
        # shifts by the low byte where the manual (and the lifter) give 0
        add(f'{op} ymm1, ymm2, ymm3', 0, 'vcount'); add(f'{op} xmm1, xmm2, xmm3', 0, 'vcount'); add(f'{op} ymm4, ymm5, ymm3', 0, 'vcount')
    for op, w in (('bw', 64), ('bd', 32), ('bq', 16), ('wd', 64), ('wq', 32), ('dq', 64)):
        for s in 'sz':
            add(f'vpmov{s}x{op} ymm1, xmm2'); add(f'vpmov{s}x{op} ymm1, ' + {64: x, 32: q, 16: d}[w]); add(f'vpmov{s}x{op} ymm2, xmm2')
    for op in 'fmadd fmsub fnmadd fnmsub'.split():
        for f in ('132', '213', '231'):
            add(f'v{op}{f}ps ymm1, ymm2, ymm3'); add(f'v{op}{f}pd xmm1, xmm2, {x}'); add(f'v{op}{f}ss xmm1, xmm2, xmm3')
            add(f'v{op}{f}sd xmm1, xmm2, {q}'); add(f'v{op}{f}pd ymm1, ymm1, ymm1')
    for op in 'fmaddsub fmsubadd'.split():
        for f in ('132', '213', '231'):
            add(f'v{op}{f}ps ymm1, ymm2, ymm3'); add(f'v{op}{f}pd xmm1, xmm2, xmm3')
    for p in ('eq lt le unord neq nlt nle ord eq_uq nge ngt false neq_oq ge gt true eq_os lt_oq le_oq unord_s neq_us nlt_uq '
              'nle_uq ord_s eq_us nge_uq ngt_uq false_os neq_os ge_oq gt_oq true_us').split():
        add(f'vcmp{p}ps ymm1, ymm2, ymm3'); add(f'vcmp{p}sd xmm1, xmm2, xmm3')
    for t in ('vpgatherdd ymm1, dword ptr [rbx + 4*ymm2 + 8], ymm3', 'vpgatherdd xmm1, dword ptr [rbx + 4*xmm2 + 8], xmm3',
              'vpgatherdq ymm1, qword ptr [rbx + 2*xmm2 + 8], ymm3', 'vgatherdps ymm1, dword ptr [rbx + 4*ymm2], ymm3',
              'vgatherdpd xmm1, qword ptr [rbx + 1*xmm2 + 16], xmm3'):
        add(t, 0, 'gidxd')
    for t in ('vpgatherqq ymm1, qword ptr [rbx + 4*ymm2 + 8], ymm3', 'vpgatherqd xmm1, dword ptr [rbx + 2*ymm2], xmm3',
              'vgatherqps xmm1, dword ptr [rbx + 4*xmm2 + 8], xmm3', 'vgatherqpd ymm1, qword ptr [rbx + 4*ymm2 + 8], ymm3'):
        add(t, 0, 'gidxq')
    u = AF | PF
    for t in ('andn eax, ecx, edx', 'andn rax, rcx, ' + q, 'blsi eax, ecx', 'blsi rax, ' + q, 'blsmsk eax, ecx', 'blsmsk rax, rdx',
              'blsr eax, ecx', 'blsr rax, rdx', 'blsr eax, eax'):
        add(t, u)
    for t in ('bextr rax, rdx, rcx', 'bextr eax, edx, ecx'):
        add(t, u | SF, 'cl')
    for t in ('bzhi rax, rdx, rcx', 'bzhi eax, edx, ecx', 'sarx rax, rdx, rcx', 'shlx eax, edx, ecx', 'shrx rax, ' + q + ', rcx',
              'sarx eax, edx, ecx'):
        add(t, u, 'cl')
    for t in ('mulx r8, r9, r10', 'mulx eax, ecx, r11d', 'mulx rax, rax, r10', 'mulx r8, r9, ' + q, 'pdep rax, rcx, rdx',
              'pdep eax, ecx, edx', 'pext rax, rcx, rdx', 'pext eax, ecx, ' + d, 'rorx rax, rcx, 13', 'rorx eax, ecx, 31', 'rorx eax, ecx, 0'):
        add(t)

def pack_state(st):
    r, fl, mx, x, mem, (top, fcw, fsw, tag, fst), yh = st
    return struct.pack('<16QQII', *r, fl, mx, 0) + b''.join(x) + mem + struct.pack('<IHH8B8d', top, fcw, fsw, *tag, *fst) + b''.join(yh)


SSZ = 16 * 8 + 8 + 8 + 256 + MEM + 80 + 256   # ... x87, then the ymm upper halves
YO = 400 + MEM + 80
RSZ = SSZ + 8


def unpack_result(b):
    r = struct.unpack_from('<16QQII', b, 0)
    x = [b[144 + 16 * k:160 + 16 * k] for k in range(16)]
    mem = b[400:400 + MEM]
    f = struct.unpack_from('<IHH8B8d', b, 400 + MEM)
    fault, path = struct.unpack_from('<II', b, SSZ)
    yh = [b[YO + 16 * k:YO + 16 + 16 * k] for k in range(16)]
    return list(r[:16]), r[16], r[17], x, mem, fault, (f[0], f[1], f[2], f[3:11], f[11:19]), path, yh


# ---------------------------------------------------------------------------------------------------------------
# assembling and lifting

def macho_text(path):
    """the bytes of __text in a Mach-O object file"""
    b = open(path, 'rb').read()
    magic = struct.unpack_from('<I', b, 0)[0]
    is64 = magic == 0xfeedfacf
    ncmds = struct.unpack_from('<I', b, 16)[0]
    off = 32 if is64 else 28
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', b, off)
        if cmd in (0x1, 0x19):
            nsect = struct.unpack_from('<I', b, off + (64 if is64 else 48))[0]
            so = off + (72 if is64 else 56)
            for k in range(nsect):
                name = b[so:so + 16].split(b'\0')[0]
                if name == b'__text':
                    if is64:
                        sz, fo = struct.unpack_from('<QI', b, so + 40)
                    else:
                        sz, fo = struct.unpack_from('<II', b, so + 36)
                    return b[fo:fo + sz]
                so += 80 if is64 else 68
        off += size
    raise SystemExit(f'{path}: no __text section')


def assemble(texts, bits, work, tag):
    """assemble each text in a 64-byte slot of its own; a text the assembler refuses is dropped and reported"""
    texts = list(texts)
    for _ in range(3):
        src = os.path.join(work, f'{tag}.s'); obj = os.path.join(work, f'{tag}.o')
        with open(src, 'w') as f:
            f.write('.intel_syntax noprefix\n.text\n')
            for t in texts:
                f.write(f'.p2align 6\n{t}\n')
        tgt = 'i386-apple-macos10.13' if bits == 32 else 'x86_64-apple-macos11'
        r = subprocess.run(['clang', '-target', tgt, '-c', src, '-o', obj], capture_output=True, text=True)
        if r.returncode == 0:
            return texts, macho_text(obj)
        bad = {int(n) for n in re.findall(r'\.s:(\d+):\d+: error', r.stderr)}
        if not bad:
            raise SystemExit(r.stderr[-2000:])
        # line 1-2 are the header; text k is on line 4 + 2k
        drop = {(n - 4) // 2 for n in bad if n >= 4 and (n - 4) % 2 == 0}
        for k in sorted(drop):
            print(f'  ({bits}-bit) the assembler refuses: {texts[k]}')
        texts = [t for k, t in enumerate(texts) if k not in drop]
    raise SystemExit('the assembler keeps refusing cases')


class _PE:
    def __init__(self, base, img):
        self.base, self.img = base, img


class _RW:
    """what the lifter reads from a discovered module: a case per 64-byte slot (its start an entry), with the
    instructions at the given offsets in it (a branch case: the branch, a one-byte fall-through and target)"""
    def __init__(self, bits, code, offs, base):
        self.cs = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32 if bits == 32 else capstone.CS_MODE_64)
        self.cs.detail = True
        self.pe = _PE(base, code)
        self.insns, self.entries, self.import_targets = {}, set(), ()
        for k, os_ in enumerate(offs):
            for o in os_:
                a = 64 * k + o
                self.insns[a] = next(self.cs.disasm(code[a:a + 64 - o], base + a, 1))
            self.entries.add(64 * k)


def main():
    work = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else 'cert')
    os.makedirs(work, exist_ok=True)
    rnd = random.Random(1)
    rnd_inv = random.Random(2)
    all_cases = []   # (mode, text, undef, approx, run bytes, states, slot, taken offset)
    CODE64 = 0x7100100000   # where cert_x86 puts case k: CODE64 + 64 k (the lifted 64-bit cases use the same addresses)
    n32 = 0
    for mode in (32, 64):
        cs = cases(mode)
        brs = branches(mode)
        texts = [c[0] for c in cs]
        texts, lift_code = assemble(texts, mode, work, f'lift{mode}')
        texts, run_code = assemble(texts, 64, work, f'run{mode}') if mode == 32 else (texts, lift_code)
        if mode == 32:   # the 64-bit assembly may have dropped more: keep the two lists in step
            texts2, lift_code = assemble(texts, 32, work, 'lift32')
            assert texts2 == texts
        info = {c[0]: c for c in cs}
        d64 = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        # the 64-bit cases are lifted at the addresses they run at in cert_x86 (a call pushes the same return address)
        base = 0x400000 if mode == 32 else CODE64 + 64 * n32
        lift = bytearray(lift_code[:64 * len(texts)].ljust(64 * len(texts), b'\xcc'))
        offs, takens = [], []
        for k, t in enumerate(texts):
            i = next(d64.disasm(run_code[64 * k:64 * k + 64], 0, 1))
            _, undef, adj, approx, _ = info[t]
            rb = run_code[64 * k:64 * k + i.size]
            if t in PLAIN_X86:   # drop the lock prefix from the bytes the x86 half runs
                j = rb.index(0xf0); assert j < 4, t; rb = rb[:j] + rb[j + 1:]
            # the invalid-operation cases draw from their own generator, so adding them left every other state as it was
            all_cases.append((mode, t, undef, approx, rb, states(mode, adj, rnd_inv if adj == 'fpinv' else rnd), k, 0))
            offs.append([0]); takens.append(0)
        for name, undef, adj, approx, (enc, T) in brs:
            k = len(offs); a = base + 64 * k
            slot = bytearray(b'\xcc' * 64); slot[:len(enc)] = enc; slot[len(enc)] = 0x90; slot[T] = 0x90
            lift += slot
            # the target's address as the x86 half runs it (an indirect branch reads it from a register or memory)
            taddr = CODE64 + 64 * len(all_cases) + T
            all_cases.append((mode, name, undef, approx, bytes(enc), states(mode, adj, rnd, taddr), k, T))
            offs.append([0, len(enc), T]); takens.append(a + T)
        texts = texts + [b[0] for b in brs]
        lift_code = bytes(lift)
        rw = _RW(mode, lift_code, offs, base)
        lf = Lifter(rw, mode)
        out = os.path.join(work, f'a64_{mode}')
        files = lf.emit(f'c{mode}', out)
        with open(os.path.join(out, 'cert_cases.h'), 'w') as f:
            f.write(f'#include "c{mode}.h"\n#define CERT_N {len(texts)}\n')
            # the shared header declares no blocks (each shard declares the ones it calls): declare the entries here
            f.write(''.join(f'void {lf.B(64 * k)}(cpu_t *c);\n' for k in range(len(texts))))
            f.write('static void (*const cert_fn[])(cpu_t *) = {' + ', '.join(lf.B(64 * k) for k in range(len(texts))) + '};\n')
            f.write('static const uint64_t cert_next[] = {' + ', '.join(
                f'{base + 64 * k + rw.insns[64 * k].size:#x}ull' for k in range(len(texts))) + '};\n')
            f.write('static const uint64_t cert_taken[] = {' + ', '.join(f'{t:#x}ull' for t in takens) + '};\n')
        rt = os.path.join(HERE, 'runtime', 'arm64')
        cmd = ['clang', '-arch', 'arm64', '-O1', '-w', '-fno-strict-aliasing', '-I', out, '-I', rt,
               os.path.join(HERE, 'tests', 'arm64', 'cert_a64.c')] + [p for p in files if p.endswith('.c') and not p.endswith('_map.c')] + \
              ['-o', os.path.join(work, f'cert_a64_{mode}')]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            raise SystemExit(r.stderr[-3000:])
        print(f'{mode}-bit: {len(texts)} forms lifted' + (f' ({sum(len(v) for v in lf.unimpl.values())} not lifted)' if lf.unimpl else ''))
        if mode == 32:
            n32 = len(all_cases)
    with open(os.path.join(work, 'cases.bin'), 'wb') as f:
        f.write(struct.pack('<III', 0x54524543, len(all_cases), NST))
        for mode, t, undef, approx, code, sts, k, T in all_cases:
            f.write(struct.pack('<IIII', mode, len(code), T, 0) + code.ljust(64, b'\xcc'))
            for st in sts:
                f.write(pack_state(st))
    x86 = os.path.join(work, 'cert_x86')
    r = subprocess.run(['clang', '-arch', 'x86_64', '-O1', '-w', '-Wl,-pagezero_size,0x1000', os.path.join(HERE, 'tests', 'arm64', 'cert_x86.c'), '-o', x86], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(r.stderr[-3000:])
    cb = os.path.join(work, 'cases.bin')
    for prog, res in ((x86, 'x86.bin'), (os.path.join(work, 'cert_a64_32'), 'a32.bin'), (os.path.join(work, 'cert_a64_64'), 'a64.bin')):
        r = subprocess.run(['perl', '-e', 'alarm 300; exec @ARGV', prog, cb, os.path.join(work, res)], capture_output=True, text=True)
        if r.returncode:
            raise SystemExit(f'{os.path.basename(prog)} exited with {r.returncode}: {r.stderr[-1500:]}')
    xr = open(os.path.join(work, 'x86.bin'), 'rb').read()
    ar = {32: open(os.path.join(work, 'a32.bin'), 'rb').read(), 64: open(os.path.join(work, 'a64.bin'), 'rb').read()}
    seen = {32: 0, 64: 0}
    bad, unlifted, total = [], [], 0
    for ci, (mode, t, undef, approx, code, sts, k, T) in enumerate(all_cases):
        diffs = []
        for s in range(NST):
            x = unpack_result(xr[(ci * NST + s) * RSZ:(ci * NST + s + 1) * RSZ])
            a = unpack_result(ar[mode][(seen[mode] * NST + s) * RSZ:(seen[mode] * NST + s + 1) * RSZ])
            total += 1
            d = compare(mode, x, a, undef, approx)
            if d:
                # an x87 difference names the inputs it came from (the stack as the state set it up)
                if d.startswith('memory at +'):   # a memory difference names the bytes there before, and rax/rcx
                    o_ = int(d.split('+')[1].split()[0]); r_ = sts[s][0]
                    d += f' (input {sts[s][4][o_ - 1:o_ + 2].hex()} from +{o_ - 1}, rax {r_[0]:#x}, rcx {r_[1]:#x})'
                if 'ST(' in d or 'x87' in d:
                    top, fcw, _, tag, fst = sts[s][5]
                    d += f' (input top {top}, fcw {fcw:#x}, tags {list(tag)}, st {[float.hex(v) for v in fst]})'
                diffs.append((s, d))
        seen[mode] += 1
        if diffs:
            (unlifted if all('not lifted' in d for _, d in diffs) else bad).append((mode, t, diffs))
    # the negative control: a result changed by one bit must be caught
    x = unpack_result(xr[RSZ:2 * RSZ]); y = list(x); y[0] = list(x[0]); y[0][0] ^= 1 << 7
    assert compare(all_cases[0][0], x, tuple(y), 0, False), 'the comparison misses a changed register'
    y = list(x); y[7] = 1 - x[7]
    assert compare(all_cases[0][0], x, tuple(y), 0, False), 'the comparison misses a branch that went the other way'
    y = list(x); top, fcw, fsw, tag, st = x[6]; st = list(st); j = next(j for j in range(8) if not tag[j]); st[j] = st[j] * 2 + 1
    y[6] = (top, fcw, fsw, tag, st)
    assert compare(all_cases[0][0], x, tuple(y), 0, False), 'the comparison misses a changed x87 register'
    y = list(x); yy = list(x[8]); yy[3] = bytes([yy[3][0] ^ 1]) + yy[3][1:]; y[8] = yy
    assert compare(all_cases[0][0], x, tuple(y), 0, False), 'the comparison misses a changed ymm upper half'
    for mode, t, diffs in bad:
        s, d = diffs[0]
        print(f'DIFF ({mode}-bit) {t}: {len(diffs)}/{NST} states; state {s}: {d}')
    for mode, t, _ in unlifted:
        print(f'NOT LIFTED ({mode}-bit) {t}')
    n = len(all_cases)
    print(f'{n} forms x {NST} states = {total} runs: {n - len(bad) - len(unlifted)} forms identical, {len(bad)} differ, {len(unlifted)} not lifted')
    print('control: a changed register, a branch the other way and a changed x87 register are each caught')
    # the misaligned locked forms only test the fallback if a plain arm64 atomic at those offsets really faults
    probe = os.path.join(work, 'ualign')
    open(probe + '.c', 'w').write('''#include <stdint.h>
#include <stdlib.h>
int main(int argc, char **argv) { static _Alignas(64) uint8_t b[64]; int k = atoi(argv[1]); uint8_t *p = b + 128 % 16;
    if (k == 2) __atomic_fetch_add((uint16_t *)(p + 15), 1, __ATOMIC_SEQ_CST);
    if (k == 4) __atomic_fetch_add((uint32_t *)(p + 14), 1, __ATOMIC_SEQ_CST);
    if (k == 8) __atomic_fetch_add((uint64_t *)(p + 12), 1, __ATOMIC_SEQ_CST);
    if (k == 9) { uint64_t e = 0; __atomic_compare_exchange_n((uint64_t *)(p + 12), &e, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
    return 0; }
''')
    r = subprocess.run(['clang', '-arch', 'arm64', '-O1', probe + '.c', '-o', probe], capture_output=True, text=True)
    if r.returncode: raise SystemExit(f'ualign probe: {r.stderr[-600:]}')
    died = [k for k in (2, 4, 8, 9) if subprocess.run([probe, str(k)], capture_output=True).returncode < 0]
    assert died == [2, 4, 8, 9], f'a plain arm64 atomic across 16 bytes did not fault for {sorted({2, 4, 8, 9} - set(died))}'
    print('control: a plain arm64 atomic at the misaligned offsets faults (2, 4, 8 bytes and a compare-exchange), so those forms ran the locked fallback')
    for k, (_, why) in KNOWN.items():
        print(f'not compared, {k}: {why}')
    print('not compared, the sign of a NaN out of ' + ', '.join(NAN_KNOWN) + ': Rosetta flips it, the manual passes it unchanged')
    return 1 if bad or unlifted else 0


def compare(mode, x, a, undef, approx):
    xr, xf, xm, xx, xmem, xfault, xs87, xpath, xy = x
    ar, af, am, ax, amem, afault, as87, apath, ay = a
    if undef & NANSIGN:
        w = 8 if undef & NAN64 else 4
        xx, ax, xy, ay = nan_unsign(xx, w), nan_unsign(ax, w), nan_unsign(xy, w), nan_unsign(ay, w)
    if xfault or afault:
        if xfault == afault:
            return None
        return f'x86 {F_NAMES.get(xfault, xfault)}, arm64 {F_NAMES.get(afault, afault)}'
    out = []
    names = ['rax', 'rcx', 'rdx', 'rbx', 'rsp', 'rbp', 'rsi', 'rdi'] + [f'r{k}' for k in range(8, 16)]
    msk = 0xffffffff if mode == 32 else 0xffffffffffffffff
    for k in range(8 if mode == 32 else 16):
        if (xr[k] ^ ar[k]) & msk:
            out.append(f'{names[k]} {xr[k] & msk:#x} vs {ar[k] & msk:#x}')
    if xpath != apath:
        out.append(f'branch {"taken" if xpath else "not taken"} vs {"taken" if apath else "not taken"}')
    out += cmp87(xs87, as87, (undef >> 16) & 0x4700 if undef & X87 else 0x4700, approx and bool(undef & X87))
    fm = (ARITH | DF) & ~(undef & 0xffff)
    if (xf ^ af) & fm:
        out.append(f'flags {xf & fm:#x} vs {af & fm:#x} (bits {(xf ^ af) & fm:#x})')
    if (xm ^ am) & ~0x3f:
        out.append(f'mxcsr {xm:#x} vs {am:#x}')
    for k in range(8 if mode == 32 else 16):
        if xx[k] != ax[k]:
            if approx and not undef & X87 and close(xx[k], ax[k]):
                continue
            out.append(f'xmm{k} {xx[k][::-1].hex()} vs {ax[k][::-1].hex()}')
        if xy[k] != ay[k] and not (approx and not undef & X87 and close(xy[k], ay[k])):
            out.append(f'ymm{k} upper {xy[k][::-1].hex()} vs {ay[k][::-1].hex()}')
    if xmem != amem:
        o = next(i for i in range(MEM) if xmem[i] != amem[i])
        out.append(f'memory at +{o} {xmem[o]:02x} vs {amem[o]:02x}')
    return '; '.join(out) or None


def cmp87(x, a, cmask, approx):
    (xt, xc, xs, xtag, xst), (at, ac, as_, atag, ast) = x, a
    out = []
    if xt != at: out.append(f'x87 top {xt} vs {at}')
    if xc != ac: out.append(f'fcw {xc:#x} vs {ac:#x}')
    if (xs ^ as_) & cmask: out.append(f'C0-C3 {xs & cmask:#x} vs {as_ & cmask:#x}')
    if tuple(xtag) != tuple(atag): out.append(f'x87 tags {"".join(map(str, xtag))} vs {"".join(map(str, atag))}')
    for j in range(8):
        if xtag[j] or atag[j]: continue
        p, q = struct.pack('<d', xst[j]), struct.pack('<d', ast[j])
        if p == q: continue
        if approx and abs(xst[j] - ast[j]) <= 4 * 2 ** -52 * max(abs(xst[j]), abs(ast[j])): continue
        out.append(f'ST({(j - xt) & 7}) {p[::-1].hex()} vs {q[::-1].hex()}')
    return out


def close(p, q):
    """rcp/rsqrt: Intel promises a relative error within 1.5 * 2^-12, and the exact value differs by chip"""
    for (u,), (v,) in zip(struct.iter_unpack('<f', p), struct.iter_unpack('<f', q)):
        if u != u and v != v:
            continue
        if u == v:
            continue
        if abs(u - v) > 2 ** -11 * max(abs(u), abs(v)):
            return False
    return True


if __name__ == '__main__':
    sys.exit(main())
