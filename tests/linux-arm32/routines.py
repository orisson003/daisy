#!/usr/bin/env python3
"""tests/linux-arm32/routines.py <armhf kit folder> [work folder]: real routines of the pinned armhf ld.so (Debian 13's
libc6 2.41-12+deb13u5, tools/elf2mac.py USERLAND_ARMHF) lifted on their own by tools/a32lift/la32.py, compiled with a
small harness and run on many inputs, every answer compared with Python's: strcmp (aligned and misaligned, equal,
prefix, differing bytes), memchr, __aeabi_uidivmod (libgcc's unrolled division). It found capstone's adc.w/sbc.w flag
report (158 of 405 divisions wrong): the lift of the code ld.so's symbol lookup runs, checked without running ld.so.
Light: one small compile. The addresses belong to that ld.so; another file is refused.
Exit 0 when every answer is right."""
import hashlib
LDSO_SHA256 = '91c054573d3755f9f53ca77145d5414b8198726dfc99ea92b5801f9c86812d00'
import sys, os, random, subprocess
H = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(H, 'tools', 'a32lift')); import la32 as L
import tempfile
LDSO = os.path.join(sys.argv[1], 'usr', 'lib', 'arm-linux-gnueabihf', 'ld-linux-armhf.so.3')
ldso = open(LDSO, 'rb').read()
if hashlib.sha256(ldso).hexdigest() != LDSO_SHA256: sys.exit(f'routines: {LDSO} is not the pinned ld.so (its addresses are)')
T = sys.argv[2] if len(sys.argv) > 2 else tempfile.mkdtemp(prefix='a32routines.'); os.makedirs(T, exist_ok=True)
FN = {'strcmp': 0x152d1, 'memchr': 0x146d1, 'uidivmod': 0x15f35}
code = [(0x146d0, 0x147c0), (0x152c0, 0x15600), (0x15cd8, 0x15f50)]
src = L.Src([(0, ldso)], code, set(FN.values()))
d = L.Disc(src); d.discover(); lf = L.Lifter(d); files = lf.emit('u', T)
print('lifted', lf.stats, 'unlifted', dict(lf.unimpl), 'problems', {k: len(v) for k, v in d.problems.items()})
random.seed(7); cases = []
def s_(n): return bytes(random.choice(b'abcdefGHIJ_.0123') for _ in range(n))
for _ in range(400):
    a = s_(random.randint(0, 40)); b = bytearray(a)
    r = random.random()
    if r < 0.4 and b: b[random.randrange(len(b))] = random.choice(b'abcxyz\x80\xff')
    elif r < 0.6: b = b[:random.randint(0, len(b))]
    elif r < 0.7: b = b + s_(random.randint(1, 5))
    cases.append(('strcmp', bytes(a), bytes(b), random.randrange(8), random.randrange(8)))
for _ in range(200):
    h = s_(random.randint(0, 60)); c = random.choice(h) if h and random.random() < 0.7 else random.choice(b'xyz~')
    cases.append(('memchr', h, c, random.randrange(8), random.randint(0, len(h))))
for _ in range(400):
    n = random.getrandbits(random.choice((8, 16, 31, 32))); m = random.getrandbits(random.choice((2, 4, 8, 16, 31, 32))) or 1
    cases.append(('uidivmod', n, m))
cases += [('uidivmod', 0xffffffff, 1), ('uidivmod', 0xffffffff, 0xffffffff), ('uidivmod', 7, 8), ('uidivmod', 0x80000000, 3), ('uidivmod', 1234, 1234)]
h = ['#include "u.h"', '#include <stdio.h>', '#include <stdlib.h>', 'uint8_t *pe2_mem; volatile int lx32_sig_flag;',
     'extern const lr32_moddesc u_mod;',
     'void lr32_go(cpu_t *c) { while (c->r[15] != 0xfffffff0u) { uint32_t k = c->r[15], j = 0;',
     '  while (j < u_mod.count && u_mod.map[j].key != k) j++;',
     '  if (j == u_mod.count) { printf("NOBLOCK %x\\n", k); exit(3); } u_mod.map[j].fn(c); return; } }',
     'void lr32_unlifted(cpu_t *c, uint32_t at, const char *w) { (void)c; printf("UNLIFTED %x %s\\n", at, w); exit(2); }',
     'void lr32_trap(cpu_t *c, uint32_t k, int s) { (void)c; printf("TRAP %x %d\\n", k, s); exit(2); }',
     'int lr32_svc(cpu_t *c) { (void)c; return 0; }',
     'static cpu_t C; static void call(uint32_t f, uint32_t a0, uint32_t a1, uint32_t a2) {',
     '  memset(&C, 0, sizeof C); C.r[0] = a0; C.r[1] = a1; C.r[2] = a2; C.r[13] = 0x1ff000; C.r[14] = 0xfffffff0u; C.r[15] = f; lr32_go(&C); }',
     'int main(void) { pe2_mem = calloc(1, 0x200000); FILE *f = fopen(getenv("LDSO"), "rb"); fread(pe2_mem, 1, 0x100000, f); fclose(f);']
for k, cse in enumerate(cases):
    if cse[0] == 'strcmp':
        _, a, b, oa, ob = cse; pa, pb = 0x180000 + oa, 0x190000 + ob
        h.append(f'  memset(pe2_mem + 0x180000, 0x55, 0x20000); memcpy(pe2_mem + {pa}, "{a.hex()}", 0); ')
        h.append('  { static const uint8_t A[] = {' + ','.join(map(str, a + b'\0')) + '}, B[] = {' + ','.join(map(str, b + b'\0')) + '};'
                 f' memcpy(pe2_mem + {pa}, A, sizeof A); memcpy(pe2_mem + {pb}, B, sizeof B); call({FN["strcmp"]}u, {pa}u, {pb}u, 0); printf("%d %d\\n", {k}, (int)C.r[0]); }}')
    elif cse[0] == 'memchr':
        _, hs, c, oa, n = cse; p = 0x180000 + oa
        h.append('  { static const uint8_t A[] = {' + ','.join(map(str, hs + b'\0')) + '};'
                 f' memset(pe2_mem + 0x180000, 0x55, 0x1000); memcpy(pe2_mem + {p}, A, sizeof A); call({FN["memchr"]}u, {p}u, {c}u, {n}u); printf("%d %d\\n", {k}, C.r[0] ? (int)(C.r[0] - {p}u) : -1); }}')
    else:
        _, n, m = cse
        h.append(f'  call({FN["uidivmod"]}u, {n}u, {m}u, 0); printf("%d %u %u\\n", {k}, C.r[0], C.r[1]);')
h.append('  return 0; }')
open(os.path.join(T, 'h.c'), 'w').write('\n'.join(h) + '\n')
lin = os.path.join(H, 'linux')
r = subprocess.run(['clang', '-O1', '-w', '-I', T, '-I', lin, os.path.join(T, 'h.c'), os.path.join(lin, 'lr32_excl.c')] + files + ['-o', os.path.join(T, 'h')], capture_output=True, text=True)
if r.returncode: print(r.stderr[-1500:]); sys.exit(1)
out = subprocess.run([os.path.join(T, 'h')], capture_output=True, text=True, env=dict(os.environ, LDSO=LDSO))
lines = out.stdout.split('\n'); bad = {}
got = {}
for ln in lines:
    p = ln.split()
    if len(p) >= 2 and p[0].isdigit(): got[int(p[0])] = p[1:]
    elif ln.strip(): print('HARNESS:', ln)
for k, cse in enumerate(cases):
    g = got.get(k)
    if cse[0] == 'strcmp':
        want = (cse[1] > cse[2]) - (cse[1] < cse[2]); ok = g is not None and ((int(g[0]) > 0) - (int(g[0]) < 0)) == want
    elif cse[0] == 'memchr':
        i = cse[1][:cse[4]].find(bytes([cse[2]])); ok = g is not None and int(g[0]) == i
    else:
        ok = g is not None and int(g[0]) == cse[1] // cse[2] and int(g[1]) == cse[1] % cse[2]
    if not ok: bad.setdefault(cse[0], []).append((cse, g))
for f_ in FN: print(f_, 'cases', sum(c[0] == f_ for c in cases), 'wrong', len(bad.get(f_, [])), [(c[1:], g) for c, g in bad.get(f_, [])[:3]])
nbad = sum(len(v) for v in bad.values())
print('routines: ' + ('all right' if not nbad else f'{nbad} wrong'))
sys.exit(1 if nbad else 0)
