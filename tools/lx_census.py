#!/usr/bin/env python3
"""lx_census.py <program> --root <unpacked package folder> [--dlopen a.so,b.so] [--layer lx_x11.c] [--json out]: what a Linux program and
its libraries ask of the Linux route, read from the files alone (nothing is compiled, linked or run): the offline half
of a toolkit batch (docs/LINUX.md 5c, Qt).

For the program, its DT_NEEDED closure and the libraries it loads with dlopen (Qt's platform plugin), each found in the
package folder the way tools/elf2mac.py's Link finds it:
  modules      every library: lifted (a file in the package), bridged (BRIDGES: the Mac's or DAISY's own), absent
               (ABSENT_LIBS: a stand-in answering "not there"), or missing (not in the package)
  unresolved   every symbol a module imports that no module of the closure defines, by the soname it comes from
  layer        for each bridged soname the X11 layer answers itself (libX11, libxcb, libXext, GLX), the functions
               the program's libraries import from it that linux/lx_x11.c does not answer yet: what would stop the
               program by name when called (the bridge's stub resolves every declared name at link time; the layer
               answers at run time)
  extensions   the X extension libraries (libxcb-*, libX*) in the closure and what each is: lifted on top of core
               XCB (icccm, image, keysyms, util, render-util: client-side helpers), or a protocol extension that the
               layer does not offer (shm, randr, xkb, xinput, sync, ...)"""
import sys; sys.dont_write_bytecode = True
import json, os, re
H = os.path.dirname(os.path.dirname(os.path.abspath(__file__))); sys.path.insert(0, os.path.join(H, 'tools'))
import elf2mac  # noqa: E402

# the userland kit's libraries (tools/elf2mac.py USERLAND: Debian's glibc, libstdc++, libgcc), not the package's
GLIBC = {'libc.so.6', 'libm.so.6', 'libdl.so.2', 'libpthread.so.0', 'librt.so.1', 'libresolv.so.2', 'ld-linux-x86-64.so.2',
         'libstdc++.so.6', 'libgcc_s.so.1', 'libutil.so.1', 'libanl.so.1', 'libmvec.so.1'}
# client-side XCB helpers: they send nothing but core requests through libxcb, so they are lifted with the program
XCB_HELPERS = {'libxcb-icccm.so.4', 'libxcb-image.so.0', 'libxcb-keysyms.so.1', 'libxcb-util.so.1', 'libxcb-render-util.so.0',
               'libxcb-cursor.so.0', 'libxcb-ewmh.so.2'}


def layer_names(path=os.path.join(H, 'linux', 'lx_x11.c')):
    """{bridge name: {function}} the X11 layer answers (its dispatch table rows {"xcb", "xcb_connect", fn})"""
    out = {}
    for lib, fn in re.findall(r'\{\s*"(\w+)",\s*"(\w+)",\s*\w+\s*\}', open(path).read()):
        out.setdefault(lib, set()).add(fn)
    return out


def census(exe, root, dlopen=(), layer=None):
    root = os.path.realpath(root)
    files = {}
    for d, _, fs in os.walk(root):
        for f in fs:
            p = os.path.join(d, f)
            if os.path.isfile(p) and ('.so' in f or os.access(p, os.X_OK)): files.setdefault(f, []).append(p)
    libdirs = elf2mac.MACH['x86_64']['libdirs']
    def find(name, by):
        dirs = [os.path.dirname(by)] + [os.path.join(root, d.lstrip('/')) for d in libdirs]
        for d in dirs:
            p = os.path.join(d, name)
            if os.path.isfile(p): return p
        hits = files.get(name, [])
        return hits[0] if hits else None
    mods, kinds, order, missing = {}, {}, [], []
    def add(name, by, path=None):
        if name in kinds: return
        if name in GLIBC: kinds[name] = 'kit (glibc, libstdc++: the userland kit)'; return
        if name in elf2mac.BRIDGES: kinds[name] = 'bridged (' + elf2mac.BRIDGES[name]['name'] + ')'; return
        if name in elf2mac.ABSENT_LIBS: kinds[name] = 'absent: ' + elf2mac.ABSENT_LIBS[name]; return
        p = path or find(name, by)
        if not p: kinds[name] = 'missing'; missing.append((name, os.path.basename(by))); return
        m = elf2mac.Module(p, open(p, 'rb').read())
        kinds[name] = 'lifted'; mods[name] = m; order.append(name)
        for n in m.e.needed: add(n, p)
    add(os.path.basename(exe), exe, exe)
    for n in dlopen:
        hits = files.get(n, [])
        if hits: add(n, hits[0], hits[0])
        else: kinds[n] = 'missing'; missing.append((n, 'dlopen'))
    defined = set()
    for m in mods.values():
        for nm, val, sz, typ, bind, shn in m.syms:
            if shn and nm: defined.add(nm)
    # imports by the soname that provides them (the version's file), else "unversioned"
    want = {}
    for name, m in mods.items():
        for k, (nm, val, sz, typ, bind, shn) in enumerate(m.syms):
            if shn or not nm or bind == 0: continue
            vi = m.versym[k] & 0x7fff
            src = m.vneed[vi][0] if vi in m.vneed else None
            want.setdefault(nm, set()).add((src, name))
    lay = layer_names(layer) if layer else layer_names()
    zero = {n for fns, data in elf2mac.BRIDGE_ZERO.values() for n in fns + data}   # answered 0 by the bridge itself
    layer_of = {'libX11.so.6': 'x11', 'libxcb.so.1': 'xcb', 'libXext.so.6': 'xext', 'libGLX.so.0': 'glx', 'libGL.so.1': 'glx'}
    unresolved, layer_missing = {}, {}
    for nm, srcs in sorted(want.items()):
        if nm in defined: continue
        src = next((s for s, _ in srcs if s), None)
        users = sorted({u for _, u in srcs})
        if src is None:   # unversioned: the needed library whose names it has (an absent one's prefix, a bridge's export pattern)
            cand = [n for u in users for n in mods[u].e.needed]
            src = next((n for n in cand if n in elf2mac.ABSENT_LIBS and nm.startswith(elf2mac.ABSENT_PREFIX.get(n, ('\x00',)))), None) \
                or next((n for n in cand if n in elf2mac.BRIDGES and re.fullmatch(elf2mac.BRIDGES[n]['export'], nm)), None) \
                or next((n for n in cand if n in GLIBC), '(unversioned)')
        k = kinds.get(src, 'not in the closure')
        if k.startswith('bridged'):
            ln = layer_of.get(src)
            if ln and nm not in lay.get(ln, set()) and nm not in zero and not (ln == 'glx' and not nm.startswith('glX')):
                layer_missing.setdefault(src, []).append((nm, users))
            continue
        if k.startswith('absent'): continue
        unresolved.setdefault(src, []).append((nm, users))
    ext = {}
    for n, k in sorted(kinds.items()):
        if re.match(r'lib(xcb-|X(?!11\.)|xkbcommon-x11)', n):
            ext[n] = (k if not k.startswith('lifted') else ('lifted: a client-side helper on core XCB' if n in XCB_HELPERS
                       else 'lifted, but a PROTOCOL EXTENSION the layer does not offer: make it absent'))
    return dict(modules={n: kinds[n] for n in sorted(kinds)}, order=order, missing=missing,
                unresolved={s: v for s, v in sorted(unresolved.items())}, layer=layer_missing, extensions=ext)


def report(r, out=sys.stdout):
    lifted = [n for n, k in r['modules'].items() if k == 'lifted']
    p = lambda *a: print(*a, file=out)
    p(f'modules: {len(r["modules"])} ({len(lifted)} lifted, '
      f'{sum(k.startswith("bridged") for k in r["modules"].values())} bridged, {sum(k.startswith("absent") for k in r["modules"].values())} absent, '
      f'{len(r["missing"])} missing)')
    for n, by in r['missing']: p(f'  MISSING {n} (needed by {by})')
    p('X extension libraries:')
    for n, k in r['extensions'].items(): p(f'  {n}: {k}')
    p('unresolved (no module defines them), by the library they come from:')
    for s, v in r['unresolved'].items(): p(f'  {s}: {len(v)}: ' + ', '.join(n for n, _ in v[:40]) + (' ...' if len(v) > 40 else ''))
    p('the X11 layer does not answer yet (a stop by name when called):')
    for s, v in r['layer'].items(): p(f'  {s}: {len(v)}: ' + ', '.join(n for n, _ in v))


def main(a):
    if len(a) < 3 or '--root' not in a: print(__doc__); return 2
    exe = a[0]; root = a[a.index('--root') + 1]
    dl = a[a.index('--dlopen') + 1].split(',') if '--dlopen' in a else []
    r = census(exe, root, dl, a[a.index('--layer') + 1] if '--layer' in a else None)
    if '--json' in a: json.dump(r, open(a[a.index('--json') + 1], 'w'), indent=1, default=list)
    report(r); return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
