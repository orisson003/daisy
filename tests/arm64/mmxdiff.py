#!/usr/bin/env python3
"""tests/arm64/mmxdiff.py: the 32-bit lifter's MMX (pe2mac/lift_a64.py Lifter.mmx, which the Windows route and Linux
i386 share) against the processor's own MMX, instruction by instruction.

Each form below is lifted by the real lifter into C, compiled for arm64 with runtime/arm64/x86cpu.h and run on a set of
inputs (mm0, mm1, xmm0, xmm1, eax); the same instruction is run by the processor (an x86_64 build with the instruction
in inline assembly: natively on an Intel Mac, under Rosetta on Apple silicon) on the same inputs. Every register the
instruction can change is printed by both and the two texts must be equal. A deliberately wrong lift (paddb lifted as
paddw) must be caught: the negative control.

  mmxdiff.py [work dir]      prints PASS n forms x m inputs, or the first differences; exit 0 / 1, 2 = could not run
Needs clang with both arches and an x86_64 runner (Rosetta on Apple silicon). Capstone is not needed: the operands are
made by hand (lift_a64.Reg / Imm), and a stand-in capstone module is used when the real one is not installed."""
import sys; sys.dont_write_bytecode = True
import os, random, subprocess, tempfile, types

H = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
try:
    import capstone  # noqa: F401
except ImportError:                     # only the X86_OP_* constants are read here: stable stand-ins do
    cs = types.ModuleType('capstone'); xc = types.ModuleType('capstone.x86_const'); _k = {}
    def _ga(n): return _k.setdefault(n, len(_k) + 1)
    xc.__getattr__ = _ga; cs.__getattr__ = _ga; cs.x86_const = xc
    sys.modules['capstone'] = cs; sys.modules['capstone.x86_const'] = xc
sys.path.insert(0, H)
from pe2mac import lift_a64 as L  # noqa: E402

BIN = '''paddb paddw paddd paddq paddsb paddsw paddusb paddusw psubb psubw psubd psubq psubsb psubsw psubusb psubusw
pmullw pmulhw pmulhuw pmuludq pmaddwd pmaddubsw pmulhrsw psadbw pavgb pavgw pminub pmaxub pminsw pmaxsw
pand pandn por pxor pcmpeqb pcmpeqw pcmpeqd pcmpgtb pcmpgtw pcmpgtd psllw pslld psllq psrlw psrld psrlq psraw psrad
packsswb packssdw packuswb punpcklbw punpcklwd punpckldq punpckhbw punpckhwd punpckhdq
phaddw phaddd phaddsw phsubw phsubd phsubsw pshufb psignb psignw psignd pabsb pabsw pabsd movq'''.split()
FORMS = [(m, 'mm0', 'mm1') for m in BIN]
FORMS += [(m, 'mm0', n) for m in ('psllw', 'pslld', 'psllq', 'psrlw', 'psrld', 'psrlq', 'psraw', 'psrad') for n in (0, 1, 7, 15, 16, 31, 33, 64)]
FORMS += [('palignr', 'mm0', 'mm1', n) for n in (0, 1, 3, 7, 8, 9, 15, 16, 20)]
FORMS += [('pshufw', 'mm0', 'mm1', n) for n in (0x1b, 0xe4, 0x00, 0xff)]
FORMS += [('pextrw', 'eax', 'mm1', n) for n in range(4)] + [('pinsrw', 'mm0', 'eax', n) for n in range(4)]
FORMS += [('pmovmskb', 'eax', 'mm1'), ('movd', 'eax', 'mm1'), ('movd', 'mm0', 'eax'), ('movq2dq', 'xmm0', 'mm1'),
          ('movdq2q', 'mm0', 'xmm1'), ('cvtps2pi', 'mm0', 'xmm1'), ('cvttps2pi', 'mm0', 'xmm1'), ('cvtpd2pi', 'mm0', 'xmm1'),
          ('cvttpd2pi', 'mm0', 'xmm1'), ('cvtpi2pd', 'xmm0', 'mm1'), ('cvtpi2ps', 'xmm0', 'mm1')]
SIZE = {'mm0': 8, 'mm1': 8, 'xmm0': 16, 'xmm1': 16, 'eax': 4}


def lift(form, lf, wrong=False):
    m, *ops = form
    o = [L.Imm(x) if isinstance(x, int) else L.Reg(x, SIZE[x]) for x in ops]
    if wrong and m == 'paddb': m = 'paddw'
    i = types.SimpleNamespace(mnemonic=m, operands=o, prefix=[0, 0, 0, 0], address=0, size=3, op_str='')
    lf.cur = i
    return lf.mmx(i, o)


def inputs(n):
    r = random.Random(1208); out = []
    def fl(): return int.from_bytes(__import__('struct').pack('<f', r.uniform(-3e9, 3e9) if r.random() < .8 else r.uniform(-9, 9)), 'little')
    def db(): return int.from_bytes(__import__('struct').pack('<d', r.uniform(-3e9, 3e9) if r.random() < .8 else r.uniform(-9, 9)), 'little')
    edge = [0, 0xffffffffffffffff, 0x8000000080000000, 0x7fff7fff7fff7fff, 0x8080808080808080, 0x0001000100010001]
    for k in range(n):
        mm0 = edge[k] if k < len(edge) else r.getrandbits(64)
        mm1 = edge[-1 - k] if k < len(edge) else r.getrandbits(64)
        if k % 3 == 0: x1 = (fl() | fl() << 32, fl() | fl() << 32)             # floats (cvtps2pi)
        elif k % 3 == 1: x1 = (db(), db())                                       # doubles (cvtpd2pi)
        else: x1 = (r.getrandbits(64), r.getrandbits(64))                         # any bits (NaN, out of range)
        out.append((mm0, mm1, (r.getrandbits(64), r.getrandbits(64)), x1, r.getrandbits(32)))
    return out


def asm_text(form):
    m, *ops = form
    return f'{m} ' + ', '.join(str(x) for x in ops)


def lifter():
    lf = object.__new__(L.Lifter); lf.bits = 32; lf.xloc = (); lf.nolock = False
    # the attributes Lifter.__init__ sets that these handlers read (no rw: the operands are made by hand)
    lf.W, lf.T, lf.A = 4, 'uint32_t', 'uint32_t'
    lf.gpr = ['eax', 'ecx', 'edx', 'ebx', 'esp', 'ebp', 'esi', 'edi']
    names = {}
    for r_ in lf.gpr:
        names[r_] = (r_, 4, False); names[r_[1:]] = (r_, 2, False)
    for r_ in ('eax', 'ecx', 'edx', 'ebx'):
        names[r_[1] + 'l'] = (r_, 1, False); names[r_[1] + 'h'] = (r_, 1, True)
    lf.names = names; lf.reg_index = {r_: k for k, r_ in enumerate(lf.gpr)}
    lf.AX, lf.CX, lf.DX, lf.SP, lf.SI, lf.DI, lf.BP, lf.BX = 'eax', 'ecx', 'edx', 'esp', 'esi', 'edi', 'ebp', 'ebx'
    lf.order, lf.unaligned, lf.precise = 'none', False, False
    lf.pe = types.SimpleNamespace(base=0)
    return lf


def build(work, forms, ins, wrong=False):
    """(arm64 C source, x86_64 C source)"""
    lf = lifter()
    load = ' '.join(f'uint32_t {r_} = c->r[{k}];' for k, r_ in enumerate(lf.gpr)) + ' uint8_t *const M = pe2_mem; (void)M;'
    sync = ' '.join(f'c->r[{k}] = {r_};' for k, r_ in enumerate(lf.gpr))
    a = ['#include "x86cpu.h"', '#include <stdio.h>', '#include <inttypes.h>', 'uint8_t *pe2_mem;',
         'static void show(const char *n, cpu_t *c) { printf("%s mm0 %016" PRIx64 " mm1 %016" PRIx64 " x0 %016" PRIx64 " %016" PRIx64 " eax %08x\\n", n, c->mm[0], c->mm[1], c->x[0].q[0], c->x[0].q[1], (unsigned)c->r[0]); }']
    for k, f in enumerate(forms):
        body = lift(f, lf, wrong)
        a.append(f'static void t{k}(cpu_t *c) {{ {load} {" ".join(body)} {sync} (void)eax; }}')
    a.append('int main(void) { static const uint64_t in[][7] = {')
    for mm0, mm1, x0, x1, eax in ins: a.append(f'  {{{mm0:#x}ull, {mm1:#x}ull, {x0[0]:#x}ull, {x0[1]:#x}ull, {x1[0]:#x}ull, {x1[1]:#x}ull, {eax:#x}ull}},')
    a.append('}; cpu_t c;')
    a.append(f'  for (unsigned j = 0; j < {len(ins)}; j++) {{')
    for k, f in enumerate(forms):
        a.append(f'    memset(&c, 0, sizeof c); c.mxcsr = 0x1f80; c.mm[0] = in[j][0]; c.mm[1] = in[j][1]; c.x[0].q[0] = in[j][2]; c.x[0].q[1] = in[j][3]; '
                 f'c.x[1].q[0] = in[j][4]; c.x[1].q[1] = in[j][5]; c.r[0] = (uint32_t)in[j][6]; t{k}(&c); show("{asm_text(f)}", &c);')
    a.append('  } return 0; }')
    x = ['#include <stdio.h>', '#include <inttypes.h>', '#include <string.h>',
         'typedef struct { uint64_t mm0, mm1, x0[2], x1[2]; uint32_t eax; } st_t;',
         'static void show(const char *n, st_t *s) { printf("%s mm0 %016" PRIx64 " mm1 %016" PRIx64 " x0 %016" PRIx64 " %016" PRIx64 " eax %08x\\n", n, s->mm0, s->mm1, s->x0[0], s->x0[1], s->eax); }']
    for k, f in enumerate(forms):
        x.append(f'static void t{k}(st_t *s) {{ __asm__ volatile("movq mm0, [%0]\\n movq mm1, [%0+8]\\n movdqu xmm0, [%0+16]\\n '
                 f'movdqu xmm1, [%0+32]\\n mov eax, [%0+48]\\n {asm_text(f)}\\n movq [%0], mm0\\n movq [%0+8], mm1\\n movdqu [%0+16], xmm0\\n '
                 f'mov [%0+48], eax\\n emms\\n" :: "r"(s) : "eax", "xmm0", "xmm1", "mm0", "mm1", "memory"); }}')
    x.append('int main(void) { static const uint64_t in[][7] = {')
    for mm0, mm1, x0, x1, eax in ins: x.append(f'  {{{mm0:#x}ull, {mm1:#x}ull, {x0[0]:#x}ull, {x0[1]:#x}ull, {x1[0]:#x}ull, {x1[1]:#x}ull, {eax:#x}ull}},')
    x.append('}; st_t s;')
    x.append(f'  for (unsigned j = 0; j < {len(ins)}; j++) {{')
    for k, f in enumerate(forms):
        x.append(f'    s.mm0 = in[j][0]; s.mm1 = in[j][1]; s.x0[0] = in[j][2]; s.x0[1] = in[j][3]; s.x1[0] = in[j][4]; s.x1[1] = in[j][5]; '
                 f's.eax = (uint32_t)in[j][6]; t{k}(&s); show("{asm_text(f)}", &s);')
    x.append('  } return 0; }')
    return '\n'.join(a) + '\n', '\n'.join(x) + '\n'


def threednow_stops():
    """3DNow! is stopped by name, never lifted as something else"""
    lf = lifter(); o = [L.Reg('mm0', 8), L.Reg('mm1', 8)]
    i = types.SimpleNamespace(mnemonic='pfadd', operands=o, prefix=[0, 0, 0, 0], address=0, size=3, op_str='')
    try: lf.insn(0, i); return False
    except L.Unlifted as ex: return str(ex) == '3DNow! pfadd'


def run(work, ins_n=24):
    """(status, message): status 0 pass, 1 differences, 2 could not run"""
    if not threednow_stops(): return 1, '3DNow! pfadd was not stopped by name'
    ins = inputs(ins_n)
    try: arm_c, x86_c = build(work, FORMS, ins)
    except L.Unlifted as ex: return 1, f'the lifter refused an MMX form: {ex}'
    wrong_c, _ = build(work, FORMS, ins, wrong=True)
    for name, src in (('lifted.c', arm_c), ('cpu.c', x86_c), ('wrong.c', wrong_c)): open(os.path.join(work, name), 'w').write(src)
    inc = ['-I', os.path.join(H, 'runtime', 'arm64')]
    cmds = [(['clang', '-arch', 'arm64', '-O1', '-w'] + inc + [os.path.join(work, 'lifted.c'), '-o', os.path.join(work, 'lifted')], 'lifted'),
            (['clang', '-arch', 'arm64', '-O1', '-w'] + inc + [os.path.join(work, 'wrong.c'), '-o', os.path.join(work, 'wrong')], 'wrong'),
            (['clang', '-arch', 'x86_64', '-O1', '-w', '-mssse3', '-masm=intel', os.path.join(work, 'cpu.c'), '-o', os.path.join(work, 'cpu')], 'cpu')]
    for cmd, what in cmds:
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode: return (1 if what != 'cpu' else 2), f'{what}.c did not compile: {r.stderr[-800:]}'
    pre = [] if os.uname().machine == 'x86_64' else ['arch', '-x86_64']
    if os.uname().machine == 'x86_64': return 2, 'an Intel Mac runs the x86 side but not the arm64 lifted side: run this on Apple silicon'
    outs = {}
    for what, cmd in (('cpu', pre + [os.path.join(work, 'cpu')]), ('lifted', [os.path.join(work, 'lifted')]), ('wrong', [os.path.join(work, 'wrong')])):
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        if r.returncode: return 2 if what == 'cpu' else 1, f'{what} exited with {r.returncode}: {r.stderr[-300:]}'
        outs[what] = r.stdout.splitlines()
    diffs = [(a, b) for a, b in zip(outs['cpu'], outs['lifted']) if a != b]
    caught = any(a != b for a, b in zip(outs['cpu'], outs['wrong']))
    if len(outs['cpu']) != len(outs['lifted']) or diffs:
        return 1, f'{len(diffs)} of {len(outs["cpu"])} differ; first: cpu    {diffs[0][0] if diffs else "?"}\n                         lifted {diffs[0][1] if diffs else "?"}'
    if not caught: return 1, 'the control (paddb lifted as paddw) was not caught'
    return 0, f'PASS {len(FORMS)} MMX forms x {ins_n} inputs: the lifted code gives the processor\'s results (control caught); 3DNow! stops by name'


if __name__ == '__main__':
    w = sys.argv[1] if len(sys.argv) > 1 else tempfile.mkdtemp(prefix='mmxdiff-')
    os.makedirs(w, exist_ok=True)
    st, msg = run(w)
    print(msg)
    sys.exit(st)
