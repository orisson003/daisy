#!/usr/bin/env python3
"""featdiff.py <work folder>: which arm64 feature instructions the lift carries, proved against this Mac's processor.

For each feature tools/a64lift/la64.py may offer in AT_HWCAP, a few instructions of it are assembled (clang, aarch64
Linux target), lifted (la64, both slices) and run on random registers, flags and memory: natively on this Mac (an
arm64 Mac with the feature) and lifted (the arm64 slice here; the x86_64 slice under Rosetta when it is there). Every
x0-x5, v0-v3, NZCV and the 256 bytes of memory the instructions may touch are compared. One JSON line per feature:
{feature, lifts, native, same, x86_same, why}. A feature this Mac lacks has native false (no reference here)."""
import sys; sys.dont_write_bytecode = True
import os, json, subprocess
H = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(H, 'tools', 'a64lift'))
import la64  # noqa: E402

MARCH = 'armv8.7-a+crypto+sha3+sm4+rng+i8mm+bf16+rcpc+fp16fml+flagm'
# feature: (this Mac's sysctl name, uses memory at x1/x2/x4, instructions)
P = {
    'AES': ('FEAT_AES', 0, ['aese v0.16b, v1.16b', 'aesd v2.16b, v3.16b', 'aesmc v0.16b, v1.16b', 'aesimc v2.16b, v3.16b']),
    'PMULL': ('FEAT_PMULL', 0, ['pmull v0.1q, v1.1d, v2.1d', 'pmull2 v3.1q, v1.2d, v2.2d', 'pmull v0.8h, v1.8b, v2.8b', 'pmull2 v3.8h, v1.16b, v2.16b']),
    'SHA1': ('FEAT_SHA1', 0, ['sha1c q0, s1, v2.4s', 'sha1p q0, s1, v2.4s', 'sha1m q0, s1, v2.4s', 'sha1h s0, s1', 'sha1su0 v0.4s, v1.4s, v2.4s', 'sha1su1 v0.4s, v1.4s']),
    'SHA2': ('FEAT_SHA256', 0, ['sha256h q0, q1, v2.4s', 'sha256h2 q0, q1, v2.4s', 'sha256su0 v0.4s, v1.4s', 'sha256su1 v0.4s, v1.4s, v2.4s']),
    'CRC32': ('FEAT_CRC32', 0, ['crc32b w0, w1, w2', 'crc32h w0, w1, w2', 'crc32w w3, w1, w2', 'crc32x w0, w1, x2', 'crc32cb w0, w1, w2', 'crc32ch w3, w1, w2', 'crc32cw w0, w1, w2', 'crc32cx w0, w1, x2']),
    'ATOMICS': ('FEAT_LSE', 1, ['ldadd w0, w3, [x2]', 'ldaddal x0, x3, [x2]', 'ldclral x0, x3, [x2]', 'ldsetal w0, w3, [x2]', 'ldeoral x0, x3, [x2]',
                                'ldsmaxal x0, x3, [x2]', 'lduminal w0, w3, [x2]', 'swpal x0, x3, [x2]', 'casal x0, x3, [x2]', 'casalb w0, w3, [x2]',
                                'caspal x0, x1, x2, x3, [x4]', 'stadd w0, [x1]']),
    'FPHP': ('FEAT_FP16', 0, ['fadd h0, h1, h2', 'fmul h0, h1, h2', 'fcvtzs w0, h1', 'fsqrt h0, h1', 'fcmp h1, h2']),
    'ASIMDHP': ('FEAT_FP16', 0, ['fadd v0.8h, v1.8h, v2.8h', 'fmla v0.4h, v1.4h, v2.4h', 'fcmeq v0.8h, v1.8h, v2.8h', 'fmaxnm v3.8h, v1.8h, v2.8h']),
    'ASIMDRDM': ('FEAT_RDM', 0, ['sqrdmlah v0.4s, v1.4s, v2.4s', 'sqrdmlsh v0.8h, v1.8h, v2.8h']),
    'JSCVT': ('FEAT_JSCVT', 0, ['fjcvtzs w0, d1']),
    'FCMA': ('FEAT_FCMA', 0, ['fcmla v0.4s, v1.4s, v2.4s, #90', 'fcadd v0.4s, v1.4s, v2.4s, #90', 'fcmla v0.4s, v1.4s, v2.s[1], #180', 'fcadd v3.2d, v1.2d, v2.2d, #270']),
    'LRCPC': ('FEAT_LRCPC', 1, ['ldapr x0, [x1]', 'ldaprb w3, [x1]', 'ldaprh w0, [x2]']),
    'DCPOP': ('FEAT_DPB', 1, ['dc cvap, x1']),
    'SHA3': ('FEAT_SHA3', 0, ['eor3 v0.16b, v1.16b, v2.16b, v3.16b', 'rax1 v0.2d, v1.2d, v2.2d', 'xar v3.2d, v1.2d, v2.2d, #3', 'bcax v0.16b, v1.16b, v2.16b, v3.16b']),
    'SM3': ('FEAT_SM3', 0, ['sm3ss1 v0.4s, v1.4s, v2.4s, v3.4s']),
    'SM4': ('FEAT_SM4', 0, ['sm4e v0.4s, v1.4s']),
    'ASIMDDP': ('FEAT_DotProd', 0, ['sdot v0.4s, v1.16b, v2.16b', 'udot v3.2s, v1.8b, v2.8b', 'sdot v0.4s, v1.16b, v2.4b[1]']),
    'SHA512': ('FEAT_SHA512', 0, ['sha512h q0, q1, v2.2d', 'sha512h2 q0, q1, v2.2d', 'sha512su0 v0.2d, v1.2d', 'sha512su1 v0.2d, v1.2d, v2.2d']),
    'ASIMDFHM': ('FEAT_FHM', 0, ['fmlal v0.4s, v1.4h, v2.4h', 'fmlsl2 v3.4s, v1.4h, v2.4h']),
    'ILRCPC': ('FEAT_LRCPC2', 1, ['ldapur x0, [x1, #8]', 'stlur w3, [x2, #4]', 'ldapursb x0, [x1, #1]']),
    'FLAGM': ('FEAT_FlagM', 0, ['cfinv', 'rmif x0, #1, #2', 'rmif x1, #63, #15', 'setf8 w0', 'setf16 w1']),
    'SB': ('FEAT_SB', 0, ['sb']),
    'H2:DCPODP': ('FEAT_DPB2', 1, ['dc cvadp, x1']),
    'H2:FLAGM2': ('FEAT_FlagM2', 0, ['axflag', 'xaflag']),
    'H2:FRINT': ('FEAT_FRINTTS', 0, ['frint32x d0, d1', 'frint64z v0.4s, v1.4s']),
    'H2:I8MM': ('FEAT_I8MM', 0, ['smmla v0.4s, v1.16b, v2.16b', 'usdot v0.4s, v1.16b, v2.16b']),
    'H2:BF16': ('FEAT_BF16', 0, ['bfdot v0.4s, v1.8h, v2.8h', 'bfcvt h0, s1']),
}
N = 300   # random states per instruction


def sysctl(name):
    r = subprocess.run(['sysctl', '-n', 'hw.optional.arm.' + name], capture_output=True, text=True)
    return r.returncode == 0 and r.stdout.strip() == '1'


HARNESS = r'''
#include "la_cpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
__thread uint64_t __arm_sp, __arm_excl_addr, __arm_excl_lo, __arm_excl_hi, __arm_tpidr2, __arm_svcr, __arm_sprr, __arm_fpcr;
__thread uint64_t __arm_xr[96] __attribute__((aligned(16)));
__thread uint8_t __arm2x86_native_hint, __arm2x86_async_carry, __arm2x86_rf[208] __attribute__((aligned(16)));
__thread uint8_t __arm2x86_amx_x[512], __arm2x86_amx_y[512], __arm2x86_amx_z[4096];
uint64_t __arm_tsd_off;
void la_go(la_cpu *c) { (void)c; }                       /* the ret after each instruction: back to the harness */
int la_svc(la_cpu *c, uint64_t n) { (void)c; (void)n; abort(); }
void la_trap(la_cpu *c, uint64_t pc, int s) { (void)c; (void)s; printf("TRAP %llx\n", (unsigned long long)pc); exit(3); }
void la_unlifted(la_cpu *c, uint64_t pc, const char *w) { (void)c; printf("UNLIFTED %llx %s\n", (unsigned long long)pc, w); exit(3); }
void la_nocode(la_cpu *c, uint64_t pc) { (void)c; printf("NOCODE %llx\n", (unsigned long long)pc); exit(3); }
uint64_t la_cntvct(void) { return 0; }
uint64_t la_rndr(void) { return 0x5eed; }
void *__arm2x86_lookup(uint64_t a) { printf("LOOKUP %llx\n", (unsigned long long)a); exit(3); }
void __arm2x86_unimplemented(uint64_t a) { printf("UNIMPL %llx\n", (unsigned long long)a); exit(3); }
void __arm2x86_trap(uint64_t a) { printf("TRAP %llx\n", (unsigned long long)a); exit(3); }
void __arm2x86_nofeature(uint64_t a, uint64_t f) { (void)f; printf("NOFEATURE %llx\n", (unsigned long long)a); exit(3); }
void __arm2x86_set_fpcr(uint64_t v) { (void)v; }
uint64_t __arm2x86_cntpct(void) { return 0; }
typedef struct { uint64_t x[8]; uint8_t v[4][16]; uint64_t nzcv; } st_t;
static uint64_t rs = 88172645463325252ull;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static uint8_t mem[2][256] __attribute__((aligned(64)));
static void put(const char *who, int k, int t, const st_t *s, int b) {
    printf("%s %d %d", who, k, t);
    for (int i = 0; i < 6; i++) {
        uint64_t v = s->x[i], base = (uint64_t)(uintptr_t)mem[b];
        if (v >= base && v < base + 256) printf(" B+%llx", (unsigned long long)(v - base)); else printf(" %llx", (unsigned long long)v);
    }
    for (int i = 0; i < 4; i++) { printf(" "); for (int j = 15; j >= 0; j--) printf("%02x", s->v[i][j]); }
    printf(" %llx ", (unsigned long long)(s->nzcv >> 28 & 15));
    for (int j = 0; j < 256; j++) printf("%02x", mem[b][j]);
    printf("\n");
}
'''


def run(work, arch_list):
    os.makedirs(work, exist_ok=True)
    have = {f: sysctl(n) for f, (n, _, _) in P.items()}
    out = []
    for f, (sc, usesmem, lines) in P.items():
        res = dict(feature=f, lifts=False, native=have[f] and os.uname().machine == 'arm64', same=None, x86_same=None, why='')
        d = os.path.join(work, f.replace(':', '_')); os.makedirs(d, exist_ok=True)
        # each instruction at its own address, followed by ret
        src = '.text\n' + ''.join(f'.p2align 6\n{ln}\nret\n' for ln in lines)
        open(os.path.join(d, 'p.s'), 'w').write(src)
        r = subprocess.run(['clang', '--target=aarch64-linux-gnu', f'-march={MARCH}', '-c', 'p.s', '-o', 'p.o'], cwd=d, capture_output=True, text=True)
        if r.returncode: res['why'] = 'does not assemble: ' + r.stderr.strip().splitlines()[0][:120]; out.append(res); continue
        ins = la64.disassemble(os.path.join(d, 'p.o'), 0x10000)
        ins = [t for t in ins if t[1] != 'nop']
        starts = [a for a, m, _ in ins if m != 'ret']
        words = []
        raw = subprocess.run(la64.objdump() + ['-d', '--triple=arm64-apple-macosx', os.path.join(d, 'p.o')], capture_output=True, text=True).stdout
        for ln in raw.splitlines():
            t = ln.split()
            if len(t) >= 3 and t[0].endswith(':') and len(t[1]) == 8 and t[2] not in ('ret', 'nop'):
                try: words.append(int(t[1], 16))
                except ValueError: pass
        whys = []
        built = {}
        for a in arch_list:
            mods, info = la64.lift(ins, set(starts), starts[0], a)
            if info['unlifted']: whys += [f'{a}: ' + w[:110] for _, w in info['unlifted']]; continue
            files = []
            for n_, t in mods:
                p_ = os.path.join(d, f'{a}-{n_}'); open(p_, 'w').write(t); files.append(p_)
            c = ['#define NI %d\n' % len(starts), HARNESS]
            c += [f'void R_{x:x}(la_cpu *);\n' for x in starts]
            c.append('static void (*const lifted[])(la_cpu *) = {' + ', '.join(f'R_{x:x}' for x in starts) + '};\n')
            c.append('static const uint64_t addr[] = {' + ', '.join(f'{x:#x}ull' for x in starts) + '};\n')
            if a == 'arm64' and res['native']:
                c += [f'void nat{k}(st_t *);\n' for k in range(len(starts))]
                c.append('static void (*const native[])(st_t *) = {' + ', '.join(f'nat{k}' for k in range(len(starts))) + '};\n')
            c.append(r'''int main(void) {
    for (int k = 0; k < NI; k++) for (int t = 0; t < %d; t++) {
        st_t s; for (int i = 0; i < 8; i++) s.x[i] = rnd(); for (int i = 0; i < 4; i++) for (int j = 0; j < 16; j += 8) { uint64_t r = rnd(); memcpy(&s.v[i][j], &r, 8); }
        s.nzcv = (rnd() & 15) << 28;
        if (t %% 3 == 0) for (int i = 0; i < 4; i++) for (int j = 0; j < 16; j++) s.v[i][j] = (uint8_t)(rnd() & 0x81);   /* small, signed zeros, denormals */
        uint8_t m0[256]; for (int j = 0; j < 256; j++) m0[j] = (uint8_t)rnd();
        for (int b = 0; b < 2; b++) memcpy(mem[b], m0, 256);
        st_t sn = s, sl = s;
        if (%d) { sn.x[1] = (uint64_t)(uintptr_t)mem[0] + 64; sn.x[2] = sn.x[1] + 32; sn.x[4] = sn.x[1] + 64;
                  sl.x[1] = (uint64_t)(uintptr_t)mem[1] + 64; sl.x[2] = sl.x[1] + 32; sl.x[4] = sl.x[1] + 64; }
''' % (N, usesmem))
            if a == 'arm64' and res['native']:
                c.append('        native[k](&sn); put("N", k, t, &sn, 0);\n')
            c.append(r'''        la_cpu cp; memset(&cp, 0, sizeof cp); memcpy(cp.x, sl.x, 8 * 8); memcpy(cp.v, sl.v, 64);
        for (int f = 0; f < 4; f++) cp.nzcv[f] = (uint8_t)(sl.nzcv >> (31 - f) & 1);
        cp.pc = addr[k]; lifted[k](&cp);
        memcpy(sl.x, cp.x, 8 * 8); memcpy(sl.v, cp.v, 64);
        sl.nzcv = 0; for (int f = 0; f < 4; f++) sl.nzcv |= (uint64_t)cp.nzcv[f] << (31 - f);
        put("L", k, t, &sl, 1);
    }
    return 0;
}
''')
            open(os.path.join(d, f'h-{a}.c'), 'w').write(''.join(c))
            objs = []
            cmd = ['clang', '-arch', a, '-mmacosx-version-min=14.4', '-O1', '-w', '-I', os.path.join(H, 'linux'), f'h-{a}.c'] + \
                  [os.path.basename(x) for x in files] + [os.path.join(H, 'linux', 'la_neon.c')] + la64.cflags(a) + ['-o', f'h-{a}']
            if a == 'arm64' and res['native']:
                asm = ['.text']
                for k, w in enumerate(words):
                    asm += [f'.globl _nat{k}', '.p2align 2', f'_nat{k}:', 'stp x19, x30, [sp, #-16]!', 'mov x19, x0',
                            'ldp x0, x1, [x19]', 'ldp x2, x3, [x19, #16]', 'ldp x4, x5, [x19, #32]',
                            'ldp q0, q1, [x19, #64]', 'ldp q2, q3, [x19, #96]', 'ldr x9, [x19, #128]', 'msr nzcv, x9',
                            f'.inst {w:#x}', 'mrs x9, nzcv', 'str x9, [x19, #128]',
                            'stp x0, x1, [x19]', 'stp x2, x3, [x19, #16]', 'stp x4, x5, [x19, #32]',
                            'stp q0, q1, [x19, #64]', 'stp q2, q3, [x19, #96]', 'ldp x19, x30, [sp], #16', 'ret']
                open(os.path.join(d, 'nat.s'), 'w').write('\n'.join(asm) + '\n')
                cmd.append('nat.s')
            r = subprocess.run(cmd, cwd=d, capture_output=True, text=True)
            if r.returncode: whys.append(f'{a} compile: ' + r.stderr.strip()[-200:]); continue
            pre = ['arch', '-x86_64'] if a == 'x86_64' else []
            r = subprocess.run(pre + [os.path.join(d, f'h-{a}')], capture_output=True, text=True, timeout=120)
            if r.returncode: whys.append(f'{a} run rc={r.returncode}: ' + r.stdout[-200:] + r.stderr[-200:]); continue
            built[a] = r.stdout
        res['lifts'] = not whys and 'arm64' in built
        if 'arm64' in built and res['native']:
            nat = [ln[2:] for ln in built['arm64'].splitlines() if ln.startswith('N ')]
            lif = [ln[2:] for ln in built['arm64'].splitlines() if ln.startswith('L ')]
            bad = [(x, y) for x, y in zip(nat, lif) if x != y]
            res['same'] = not bad and len(nat) == len(lif) == N * len(starts)
            if bad:
                k = int(bad[0][0].split()[0]); whys.append(f'{len(bad)} of {len(nat)} differ, first in `{lines[k]}`: native {bad[0][0][:150]} / lifted {bad[0][1][:150]}')
            if 'x86_64' in built:
                lx = [ln[2:] for ln in built['x86_64'].splitlines() if ln.startswith('L ')]
                bx = [(x, y) for x, y in zip(nat, lx) if x != y]
                res['x86_same'] = not bx and len(lx) == len(nat)
                if bx:
                    k = int(bx[0][0].split()[0]); whys.append(f'x86_64: {len(bx)} differ, first in `{lines[k]}`')
        res['why'] = ' | '.join(whys)[:600]
        out.append(res)
    return out


if __name__ == '__main__':
    if len(sys.argv) != 2: raise SystemExit(__doc__)
    rosetta = subprocess.run(['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0
    for r in run(sys.argv[1], ['arm64'] + (['x86_64'] if rosetta else [])): print(json.dumps(r))
