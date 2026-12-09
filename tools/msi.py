#!/usr/bin/env python3
"""msi.py <installer.msi> <out folder>: a Windows Installer package unpacked as it would install, without running it.

7-Zip opens an MSI as its storage: the files come out under their table keys (F_GameExe_123), flat, with no folders,
and the game's program cannot be found by name. This reads the package's own tables (vendor/pymsi, MIT, with its
cabinet and LZX reader; vendor/olefile, BSD) and writes every file under its long name in its folder, the way the
installer lays it out, then writes .daisy-shortcuts.json: the program each Start-menu or Desktop shortcut starts and
its arguments, which intake.py ranks as the installer's own word on which program is the game.

Names come from the tables, so each is checked: a part that is empty, "." or "..", or holds a separator, is refused,
and nothing is written outside the out folder.
"""
import json, os, re, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vendor'))


def long_name(n):
    """DefaultDir and FileName hold "SHORT~1|Long Name" (and "target:source"): the long name of the source side"""
    n = (n or '').split(':', 1)[-1]
    return n.split('|', 1)[-1]


def safe(part):
    p = part.strip()
    if not p or p in ('.', '..') or '/' in p or '\\' in p or '\0' in p: return None
    return re.sub(r'[\x00-\x1f]', '_', p)


def unpack(src, out):
    import pymsi
    pkg = pymsi.Package(src) if not hasattr(pymsi.Package, '__fspath__') else pymsi.Package(src)
    msi = pymsi.Msi(pkg, load_data=True, strict=False)
    rows = {r['Directory']: r for r in (pkg.get('Directory').iter(True) if pkg.get('Directory') else [])}
    # every cabinet folder decompressed once
    for media in msi.medias.values():
        if media.cabinet and media.cabinet.disks:
            for disk in media.cabinet.disks.values():
                for d in disk:
                    for fo in d.folders: fo.decompress()
    paths = {}

    def dpath(did, seen=()):
        """a directory's path below the package root, from DefaultDir long names ("." is its parent itself)"""
        if did in paths: return paths[did]
        r = rows.get(did)
        if r is None or did in seen: paths[did] = ''; return ''
        par = r.get('Directory_Parent')
        if not par or par == did: paths[did] = ''; return ''   # TARGETDIR / SourceDir: the root
        base = dpath(par, seen + (did,)); nm = long_name(r.get('DefaultDir', ''))
        if nm in ('.', ''): paths[did] = base; return base
        s = safe(nm)
        if s is None: raise SystemExit(f'msi.py: directory {did} has an unsafe name {nm!r}')
        paths[did] = os.path.join(base, s) if base else s
        return paths[did]

    files, n = {}, 0
    for f in msi.files.values():
        comp = f.component; rel_dir = dpath(comp.directory.id)
        nm = safe(long_name(f.name))
        if nm is None: raise SystemExit(f'msi.py: file {f.id} has an unsafe name {f.name!r}')
        rel = os.path.join(rel_dir, nm) if rel_dir else nm
        if f.media is None: continue   # not in a cabinet (installed from beside the package)
        dst = os.path.realpath(os.path.join(out, rel))
        if not dst.startswith(os.path.realpath(out) + os.sep): raise SystemExit(f'msi.py: {rel} leaves the folder')
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        with open(dst, 'wb') as h: h.write(f.resolve().decompress())
        files[f.id] = rel; n += 1
    # shortcuts: "[DIRID]name.exe" (a formatted path) or a feature name (an advertised shortcut: the component's key file)
    sc = []
    for s in msi.shortcuts.values():
        t = s.target or ''; rel = None
        m = re.fullmatch(r'\[([A-Za-z0-9_.]+)\](.+)', t)
        if m and m.group(1) in rows: rel = os.path.join(dpath(m.group(1)), m.group(2).lstrip('\\/').replace('\\', '/'))
        elif m and m.group(1) == '#' + m.group(2): rel = None
        elif re.fullmatch(r'\[#([A-Za-z0-9_.]+)\]', t): rel = files.get(t[2:-1])
        else: rel = files.get(getattr(s, 'component', None) and s.component.key_path or '')
        if rel and rel.lower().endswith('.exe'): sc.append(dict(path=rel, arguments=s.arguments or '', name=long_name(s.name)))
    json.dump(dict(shortcuts=sc), open(os.path.join(out, '.daisy-shortcuts.json'), 'w'))
    print(f'msi.py: {n} files, {len(sc)} shortcuts to programs')
    return n


if __name__ == '__main__':
    if len(sys.argv) != 3: sys.exit(__doc__.splitlines()[0])
    os.makedirs(sys.argv[2], exist_ok=True)
    sys.exit(0 if unpack(sys.argv[1], sys.argv[2]) else 1)
