#!/usr/bin/env python3
"""shapes.py <elf>...: every distinct instruction shape in arm64 ELF files (mnemonic and operand kinds), one real
instance each, lifted for both slices (tools/a64lift/la64.py) and compiled: what of a library the lift would stop at,
in seconds, before the minutes a whole lift takes. Prints the unlifted shapes and each slice's compile result."""
import sys; sys.dont_write_bytecode = True
import os, re, collections, subprocess, tempfile, time
H = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(H, 'tools', 'a64lift'))
import la64  # noqa: E402


def key(mn, ops):
    o = []
    for x in ops:
        x = re.sub(r'\b0x[0-9a-f]+\b', 'A', x); x = re.sub(r'#-?(0x)?[0-9a-f.]+', '#', x)
        x = re.sub(r'\b([xwvqdshbz])([0-9]+|zr|sp)\b', lambda m: m.group(1) + (m.group(2) if m.group(2) in ('zr', 'sp') else 'N'), x)
        o.append(re.sub(r'\[\d+\]', '[i]', x))
    return mn + ' ' + ','.join(o)


def check(paths, compile_=True):
    unl, results = collections.defaultdict(list), []
    for path in paths:
        t = time.time()
        ins = la64.disassemble(path, 0)
        shapes = {}
        for a, mn, ops in ins:
            if mn not in la64.DATA: shapes.setdefault(key(mn, ops), (a, mn, ops))
        prog = []
        for k, (a, mn, ops) in enumerate(shapes.values()):
            b = 0x100000 + 16 * k
            if la64.branch_target(mn, ops) is not None: ops = list(ops[:-1]) + [hex(b + 4)]
            prog += [(b, mn, ops), (b + 4, 'ret', [])]
        for arch in ('arm64', 'x86_64'):
            mods, info = la64.lift(prog, {p[0] for p in prog[::2]}, prog[0][0], arch)
            for pc, w in info['unlifted']: unl[(arch, w.split(':')[0])].append(os.path.basename(path))
            if compile_:
                with tempfile.TemporaryDirectory() as d:
                    for n, txt in mods:
                        p_ = os.path.join(d, n); open(p_, 'w').write(txt)
                        r = subprocess.run(['clang', '-target', f'{arch}-apple-macos14.4', '-O1', '-c', p_, '-o', p_ + '.o',
                                            '-Wno-override-module'] + la64.cflags(arch), capture_output=True, text=True)
                        results.append((os.path.basename(path), arch, n, r.returncode, r.stderr[-400:]))
        print(f'{os.path.basename(path)}: {len(ins)} words, {len(shapes)} distinct shapes, {time.time() - t:.0f} s', flush=True)
    return unl, results


if __name__ == '__main__':
    if len(sys.argv) < 2: raise SystemExit(__doc__)
    unl, res = check(sys.argv[1:])
    for (arch, w), where in sorted(unl.items(), key=lambda kv: -len(kv[1])):
        print(f'  not lifted ({arch}): {w[:90]}  in {", ".join(sorted(set(where)))}')
    for f, arch, n, rc, err in res:
        print(f'  compile {f} {arch} {n}: ' + ('ok' if rc == 0 else 'FAILED ' + err))
