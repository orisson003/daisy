"""Why does a lifted program stop at "no lifted code at <address>"? Replays the build's discovery for the unit that
holds the address, without lifting or compiling (seconds, little memory), and says whether the address is decoded,
a region start, a seed, and an entry. Run from the repository's top:

  python3 -B tests/linux-glift/entrycheck.py <program> <package root> <kit> <address>...

ENTRYCHECK_COMPARE=<folder> compares with what a build run with DAISY_GLIFT_DUMP=<folder> planned each unit from.
ENTRYCHECK_EMIT=1 also generates the unit's IR the way the build does (no compile) and looks in its entry table.

<program> and the folders are what tools/elf2mac.py build was given (--root, --kit); addresses as printed (moved).
For a 32-bit MIPS program the units are LinkMips's / MipsImage's. Prints the interpreter and the modules it used."""
import os
import sys
sys.dont_write_bytecode = True
sys.path.insert(0, 'tools')
import elf2mac as E   # noqa: E402


def main(a):
    prog, root, kit, want = a[0], a[1], a[2], [int(x, 16) for x in a[3:]]
    e = E.Elf(open(prog, 'rb').read(), prog)
    print('python', sys.version.split()[0], sys.executable)
    if e.cls == 32 and e.machine == 8:
        sys.path.insert(0, os.path.join('tools', 'glift'))
        import core, mips64   # noqa: E401
        core.WINDOW = True
        img = E.LinkMips(prog, root, kit, [], work=os.path.abspath(os.path.join('build', 'entrycheck'))) if e.interp else E.MipsImage(prog)
        units = [(p, [(f, b) for f, b in fs], m) for p, fs, _, m in img.units]
        L, seeds_all = mips64, img.seeds
    else:
        I = E.LIFT_ISA[e.machine]
        sys.path.insert(0, os.path.join('tools', I['dir']))
        import importlib
        import core   # noqa: F401
        L = importlib.import_module(I['mod'])
        link = E.Link(prog, root, kit, [], work=os.path.abspath(os.path.join('build', 'entrycheck')))
        units = [(p, [(m.path, m.bias) for m in mods], None) for p, mods, _ in link.units()]
        seeds_all = {link.base + x for x in link.seeds}
    import core
    print('modules', L.__file__, core.__file__)
    for pfx, files, _ in units:
        L.STARTS.clear()
        if hasattr(L, '_FILES'): L._FILES.clear()
        insns = []
        for f, b in files: insns += L.disassemble(f, b)
        insns.sort(key=lambda t: t[0])
        at = {x for x, n, _ in insns if n not in L.DATA}
        if not at or not any(min(at) <= w <= max(at) for w in want): continue
        cp = L.code_pointers(insns, at)
        seeds = {x for x in seeds_all if x in at} | cp
        _, entries = core.plan(insns, seeds, min(at), L.STARTS)
        for w in want:
            if min(at) <= w <= max(at):
                print(f'{pfx} {[os.path.basename(f) for f, _ in files]} {w:#x}: decoded {w in at}, region start {w in L.STARTS}, '
                      f'code pointer {w in cp}, seed {w in seeds}, entry {w in entries}')
        dump = os.environ.get('ENTRYCHECK_COMPARE')
        if dump and os.path.exists(os.path.join(dump, f'{pfx}.json.gz')):
            # the build's own inputs for this unit (DAISY_GLIFT_DUMP=<folder> on the build), against this replay's
            import gzip, json
            got = json.load(gzip.open(os.path.join(dump, f'{pfx}.json.gz'), 'rt'))
            lo, hi = min(at), max(at)
            mine = dict(insns={a for a, _, _ in insns}, seeds=seeds, starts={x for x in L.STARTS if lo <= x <= hi})
            for k in sorted(mine):
                bs = set(got[k]); only_b, only_m = sorted(bs - mine[k]), sorted(mine[k] - bs)
                print(f'{pfx} {k}: build {len(bs)}, replay {len(mine[k])}; only in the build {[hex(x) for x in only_b[:12]]}, '
                      f'only in the replay {[hex(x) for x in only_m[:12]]}')
        if os.environ.get('ENTRYCHECK_EMIT'):
            # the build's own IR generation for this unit (no compile): is the address in the table it writes?
            out, info = L.lift(insns, seeds, min(seeds or at), 'arm64', tab=f'la_entries_{pfx}')
            tab = out[-1][1]
            for w in want:
                if min(at) <= w <= max(at): print(f'{pfx} {w:#x}: in the emitted table {f"i64 {w}," in tab} ({info["entries"]} entries)')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
