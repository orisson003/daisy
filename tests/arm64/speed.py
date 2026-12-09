#!/usr/bin/env python3
"""Time the arm64 path against the x86-64 path and native builds (medians of 5 runs, wall clock).

    speed.py <work dir diff.sh used> <bench exe dir (build.sh <out>/bench)>

Three programs:
  - con32/con64, the diff.sh tests as built there: a short run, so mostly start-up (loading, mapping, the runtime)
  - bench32/bench64: the same source with -DBENCH (its kernels in a loop: integer and floating point work, calls
    through pointers, qsort calling back into the program), converted here
  - bench64n: bench64 without the qsort (no native -> program callbacks)
each as: native arm64 (con32.c built for macOS), native x86-64 under Rosetta, the DAISY x86-64 path (Rosetta), the
DAISY arm64 path under each memory order policy (DAISY_A64_ORDER tso, nostack, none), and for 64-bit also the arm64
path without precise fault state (DAISY_A64_PRECISE=0).
Every variant of a program must print the same text; a run that differs or fails is reported, not timed."""
import os
import statistics
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
RUNS = 5


def sh(cmd, env=None, cwd=None):
    r = subprocess.run(cmd, capture_output=True, text=True, env=env, cwd=cwd)
    if r.returncode:
        raise SystemExit(f'{" ".join(cmd)[:200]}: exit {r.returncode}\n{(r.stdout + r.stderr)[-1500:]}')
    return r.stdout


def timed(path, cwd):
    times, outs = [], set()
    for _ in range(RUNS):
        t = time.perf_counter()
        r = subprocess.run(['perl', '-e', 'alarm 600; exec @ARGV', path], capture_output=True, text=True, cwd=cwd)
        dt = time.perf_counter() - t
        if r.returncode:
            return None, f'exit {r.returncode}: {r.stderr.strip()[-300:]}'
        times.append(dt); outs.add(r.stdout)
    if len(outs) != 1:
        return None, 'runs printed different text'
    return statistics.median(times), outs.pop()


def main():
    work, bench = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    out = os.path.join(work, 'speed'); os.makedirs(out, exist_ok=True)
    py = os.environ.get('PYTHON', sys.executable)
    src = os.path.join(HERE, 'tests', 'arm64', 'con32.c')
    bn = os.environ.get('BENCH', '20000')
    env64 = dict(os.environ, DAISY_SYS=os.path.join(work, 'sys64'), DAISY_DATA=os.path.join(work, 'data64'))
    v = {}   # program -> [(variant, path, cwd)]
    # native builds of the same source
    for prog, flags, progs in (('con', [], ('con32', 'con64')), ('bench', [f'-DBENCH={bn}'], ('bench32', 'bench64')),
                               ('benchn', [f'-DBENCH={bn}', '-DBENCH_NOSORT'], ('bench64n',))):
        for a in ('arm64', 'x86_64'):
            exe = os.path.join(out, f'{prog}_native_{a}')
            sh(['clang', '-arch', a, '-O2', '-w'] + flags + [src, '-o', exe])
            for p in progs:
                v.setdefault(p, []).append((f'native {a}' + (' (Rosetta)' if a == 'x86_64' else ''), exe, out))
    # con32/con64 as diff.sh built them
    for a in ('x86_64', 'arm64'):
        v['con32'].append((f'DAISY {a}', os.path.join(work, a, 'con32_sse', 'con32_sse'), os.path.join(work, a, 'con32_sse')))
        v['con64'].append((f'DAISY {a}', os.path.join(work, f'w64_{a}', 'con64', 'bin'), os.path.join(work, f'w64_{a}', 'con64')))
    # bench32/bench64, converted here
    # arm64 under each memory order policy (DAISY_A64_ORDER, docs/ARM64.md 2), each in a folder of its own: the
    # 32-bit build keeps a lifted object while its sources are older, and does not know the policy it was lifted with
    for a, order in (('x86_64', 'tso'), ('arm64', 'tso'), ('arm64', 'nostack'), ('arm64', 'none')):
        o = os.path.join(out, f'b32_{a}_{order}'); g = os.path.join(out, 'g32'); os.makedirs(g, exist_ok=True)
        sh(['cp', os.path.join(bench, 'bench32.exe'), g])
        os.makedirs(os.path.join(o, 'data'), exist_ok=True); sh(['cp', os.path.join(bench, 'bench32.exe'), os.path.join(o, 'data')])   # it runs from data/
        sh([py, '-I', os.path.join(HERE, 'tools', 'build.py'), g, o, 'bench32.exe', '--arch', a], env=dict(os.environ, DAISY_A64_ORDER=order))
        v['bench32'].append((f'DAISY {a}' + (f' (order {order})' if a == 'arm64' else ''), os.path.join(o, 'bench32'), o))
    for b in ('bench64', 'bench64n'):
        for a, prec, order in (('x86_64', '1', 'tso'), ('arm64', '1', 'tso'), ('arm64', '1', 'nostack'), ('arm64', '1', 'none'), ('arm64', '0', 'tso')):
            o = os.path.join(out, f'{b}_{a}_{prec}_{order}'); g = os.path.join(out, 'g_' + b); os.makedirs(g, exist_ok=True)
            sh(['cp', os.path.join(bench, b + '.exe'), g])
            sh([py, '-I', os.path.join(HERE, 'tools', 'daisy64.py'), g, b + '.exe', b, '--arch', a],
               env=dict(env64, DAISY_OUT=o, DAISY_A64_PRECISE=prec, DAISY_A64_ORDER=order))
            v[b].append((f'DAISY {a}' + (f' (order {order})' if a == 'arm64' else '') + (' (no precise fault state)' if prec == '0' else ''),
                         os.path.join(o, 'bin'), o))
    print(f'medians of {RUNS} runs, wall clock, seconds (BENCH={bn})')
    for prog in ('con32', 'con64', 'bench32', 'bench64', 'bench64n'):
        res = [(name,) + timed(path, cwd) for name, path, cwd in v[prog]]
        texts = {r[2] for r in res if r[1] is not None}
        base = next((r[1] for r in res if r[0] == 'native arm64' and r[1]), None)
        print(f'{prog}:' + ('' if len(texts) <= 1 else '  ** the variants print different text **'))
        for name, t, o in res:
            if t is None:
                print(f'  {name:42s} FAILED: {o}')
            else:
                print(f'  {name:42s} {t:8.3f}' + (f'   {t / base:6.2f} x native arm64' if base else ''))
    return 0


if __name__ == '__main__':
    sys.exit(main())
