#!/usr/bin/env python3
"""mk.py <source folder> <out folder> [--sign <GNUPGHOME> <key uid>]: a synthetic Flatpak app and runtime in the formats tools/ostree.py reads, made
with its own GVariant writer (gv_build): an OSTree commit of the folder's app/ and runtime/ trees, a .flatpak bundle
of the app (one xz part and one uncompressed, small files spliced, one written in pieces), an archive-mode repository
holding both (the app's refs in a plain summary, the runtime's behind summary.idx and a gzip subsummary), a
.flatpakrepo and a .flatpakref naming it by file:// URL. For tools/elf2mac.py's selftest (flatpak arms)."""
import sys; sys.dont_write_bytecode = True
import gzip, hashlib, lzma, os, subprocess, zlib

SIGNER = None    # (GNUPGHOME, key uid): sign the summaries and the bundle's commit with GnuPG (set by --sign)


def gpg_sign(data):
    home, uid = SIGNER
    r = subprocess.run(['gpg', '--batch', '--quiet', '--homedir', home, '--local-user', uid, '--detach-sign', '-o', '-'],
                       input=data, capture_output=True, check=True)
    return r.stdout


def gpg_key():
    home, uid = SIGNER
    return subprocess.run(['gpg', '--batch', '--quiet', '--homedir', home, '--export', uid], capture_output=True, check=True).stdout
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', 'tools'))
import ostree as O  # noqa: E402


def be(v): return int.from_bytes(v.to_bytes(4, 'big'), 'little')


def commit_tree(src, objs):
    """the folder's tree as OSTree objects (objs: checksum -> (kind, data or file tuple)); (tree csum, meta csum)"""
    dm = O.gv_build(O.T_DIRMETA, (be(0), be(0), be(0o40755), []))
    mc = hashlib.sha256(dm).hexdigest(); objs[mc] = (O.DIRMETA, dm)
    files, dirs = [], []
    for name in sorted(os.listdir(src)):
        p = os.path.join(src, name)
        if os.path.islink(p):
            t = os.readlink(p); c = O.file_checksum(0, 0, 0o120777, b'', t)
            objs[c] = (O.FILE, (0o120777, b'', t)); files.append((name, bytes.fromhex(c)))
        elif os.path.isdir(p):
            tc, m = commit_tree(p, objs); dirs.append((name, bytes.fromhex(tc), bytes.fromhex(m)))
        else:
            data = open(p, 'rb').read(); mode = 0o100755 if os.access(p, os.X_OK) else 0o100644
            c = O.file_checksum(0, 0, mode, data); objs[c] = (O.FILE, (mode, data, '')); files.append((name, bytes.fromhex(c)))
    dt = O.gv_build(O.T_DIRTREE, (files, dirs))
    tc = hashlib.sha256(dt).hexdigest(); objs[tc] = (O.DIRTREE, dt)
    return tc, mc


def make_commit(src, subject):
    objs = {}
    tc, mc = commit_tree(src, objs)
    commit = ({}, b'', [], subject, '', 0, bytes.fromhex(tc), bytes.fromhex(mc))
    cd = O.gv_build(O.T_COMMIT, commit)
    cc = hashlib.sha256(cd).hexdigest()
    return cc, commit, objs


def varint(n):
    out = bytearray()
    while True:
        b = n & 0x7f; n >>= 7
        if n: out.append(b | 0x80)
        else: out.append(b); return bytes(out)


def bundle(src, ref, appmeta, path):
    cc, commit, objs = make_commit(src, 'app')
    order = [c for c, (k, _) in objs.items() if k != O.FILE] + [c for c, (k, _) in objs.items() if k == O.FILE]
    halves = [order[:len(order) // 2], order[len(order) // 2:]]
    meta, headers = {'ref': ('s', ref), 'metadata': ('s', appmeta), 'ostree.endianness': ('y', ord('l'))}, []
    for i, part in enumerate(halves):
        modes, payload, ops, objects = [(0, 0, 0)], bytearray(), bytearray(), bytearray()
        for c in part:
            k, v = objs[c]
            objects += bytes([{O.FILE: 1, O.DIRTREE: 2, O.DIRMETA: 3}[k]]) + bytes.fromhex(c)
            if k != O.FILE:
                ops += b'S' + varint(len(v)) + varint(len(payload)); payload += v; continue
            mode, data, t = v
            m = (be(0), be(0), be(mode))
            if m not in modes: modes.append(m)
            mi = modes.index(m)
            body = t.encode() if t else data
            if len(body) > 64 and not t:     # in pieces: open, write, write, close
                ops += b'o' + varint(mi) + varint(0) + varint(len(body))
                h = len(body) // 2
                for piece in (body[:h], body[h:]):
                    ops += b'w' + varint(len(piece)) + varint(len(payload)); payload += piece
                ops += b'c'
            else:
                ops += b'S' + varint(mi) + varint(0) + varint(len(body)) + varint(len(payload)); payload += body
        pv = O.gv_build(O.T_PART, (modes, [[]], bytes(payload), bytes(ops)))
        raw = (b'x' + lzma.compress(pv)) if i == 0 else (b'\0' + pv)
        meta[f'{O.delta_path(cc)}/{i}'] = ('(yay)', (raw[0], raw[1:]))
        headers.append((0, hashlib.sha256(raw).digest(), len(raw), len(pv), bytes(objects)))
    if SIGNER:   # flatpak build-bundle --gpg-keys with a signed commit: the key, and the commit's detached signature
        meta['gpg-keys'] = ('ay', gpg_key())
        meta[f'{O.delta_path(cc)}/commitmeta'] = ('a{sv}', {'ostree.gpgsigs': ('aay', [gpg_sign(O.gv_build(O.T_COMMIT, commit))])})
    sb = O.gv_build(O.T_SUPERBLOCK, (meta, 0, b'', bytes.fromhex(cc), commit, b'', headers, []))
    open(path, 'wb').write(sb)
    return cc


def repo(root, refs, indexed=()):
    """refs: {ref: (src, subject)}; the refs named in indexed go in summary.idx + subsummaries, the rest in summary"""
    plain, sub = [], {}
    for ref, (src, subj) in refs.items():
        cc, commit, objs = make_commit(src, subj)
        objs[cc] = (O.COMMIT, O.gv_build(O.T_COMMIT, commit))
        for c, (k, v) in objs.items():
            d = os.path.join(root, 'objects', c[:2]); os.makedirs(d, exist_ok=True)
            if k != O.FILE:
                open(os.path.join(d, f'{c[2:]}.{k}'), 'wb').write(v); continue
            mode, data, t = v
            hv = O.gv_build(O.T_ZFILEHDR, (int.from_bytes(len(data).to_bytes(8, 'big'), 'little'), be(0), be(0), be(mode), 0, t, []))
            co = zlib.compressobj(6, zlib.DEFLATED, -15); z = co.compress(data) + co.flush()
            open(os.path.join(d, f'{c[2:]}.filez'), 'wb').write(len(hv).to_bytes(4, 'big') + b'\0' * 4 + hv + z)
        entry = (ref, (0, bytes.fromhex(cc), {}))
        (sub.setdefault(ref.split('/')[2], []) if ref in indexed else plain).append(entry)
    sm = O.gv_build(O.T_SUMMARY, (sorted(plain), {}))
    open(os.path.join(root, 'summary'), 'wb').write(sm)
    if SIGNER: open(os.path.join(root, 'summary.sig'), 'wb').write(O.gv_build('a{sv}', {'ostree.gpgsigs': ('aay', [gpg_sign(sm)])}))
    if sub:
        idx = {}
        for arch, ents in sub.items():
            s = O.gv_build(O.T_SUMMARY, (sorted(ents + plain), {}))
            dg = hashlib.sha256(s).hexdigest(); os.makedirs(os.path.join(root, 'summaries'), exist_ok=True)
            open(os.path.join(root, 'summaries', dg + '.gz'), 'wb').write(gzip.compress(s))
            idx[arch] = (bytes.fromhex(dg), [], {})
        ib = O.gv_build(O.T_SUMMARY_IDX, (idx, {}))
        open(os.path.join(root, 'summary.idx'), 'wb').write(ib)
        if SIGNER: open(os.path.join(root, 'summary.idx.sig'), 'wb').write(O.gv_build('a{sv}', {'ostree.gpgsigs': ('aay', [gpg_sign(ib)])}))


if __name__ == '__main__':
    args = sys.argv[1:]
    if '--sign' in args:
        k = args.index('--sign'); SIGNER = (args[k + 1], args[k + 2]); del args[k:k + 3]
    src, out = args[:2]
    os.makedirs(out, exist_ok=True)
    meta = open(os.path.join(src, 'app', 'metadata')).read()
    bundle(os.path.join(src, 'app'), 'app/org.example.Hello/x86_64/stable', meta, os.path.join(out, 'hello.flatpak'))
    refs = {'app/org.example.Hello/x86_64/stable': (os.path.join(src, 'app'), 'app'),
            'runtime/org.example.Platform/x86_64/1': (os.path.join(src, 'runtime'), 'runtime')}
    if os.path.isdir(os.path.join(src, 'sdk')): refs['runtime/org.example.Sdk/x86_64/1'] = (os.path.join(src, 'sdk'), 'sdk')
    repo(os.path.join(out, 'repo'), refs, indexed=('runtime/org.example.Platform/x86_64/1',))
    url = 'file://' + os.path.abspath(os.path.join(out, 'repo'))
    import base64
    gk = f'GPGKey={base64.b64encode(gpg_key()).decode()}\n' if SIGNER else ''
    open(os.path.join(out, 'example.flatpakrepo'), 'w').write(f'[Flatpak Repo]\nTitle=Example\nUrl={url}\n{gk}')
    open(os.path.join(out, 'hello.flatpakref'), 'w').write(
        f'[Flatpak Ref]\nName=org.example.Hello\nBranch=stable\nUrl={url}\nIsRuntime=false\n{gk}'
        f'RuntimeRepo=file://{os.path.abspath(os.path.join(out, "example.flatpakrepo"))}\n')
    print('made', out)
