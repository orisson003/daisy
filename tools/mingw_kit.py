#!/usr/bin/env python3
"""mingw_kit.py: the 32-bit Windows toolchain DAISY builds a 32-bit Unity game's Mono runtime and images with,
fetched only when such a game is converted (tools/unity_aot.sh, target win32).

  mingw_kit.py bin [--dry-run]     the toolchain's bin folder (fetched, checked and unpacked once); --dry-run: say only
  mingw_kit.py --selftest

The toolchain is llvm-mingw (clang, lld and the UCRT for Windows, built for macOS as one universal download; Apache 2.0
with LLVM exceptions, mingw-w64's headers and libraries under their own permissive licences). One release is pinned
here by file name, size and SHA-256; a download that is anything else is refused and nothing is unpacked. It is kept in
DAISY's caches (DAISY_MINGW_CACHE overrides the folder: a Mac whose internal disk is kept free points it elsewhere) and
used from there; it is never installed into the system. A Mac that already has a toolchain names it with
DAISY_MINGW_BIN, and this is not called.
"""
import sys; sys.dont_write_bytecode = True
import hashlib, os, shutil, tarfile, tempfile, urllib.request

# GitHub's published digest of the release asset (the API's "digest" field), with its size
PIN = dict(
    name='llvm-mingw-20261202-ucrt-macos-universal.tar.xz',
    url='https://github.com/mstorsjo/llvm-mingw/releases/download/20261202/llvm-mingw-20261202-ucrt-macos-universal.tar.xz',
    size=125008428,
    sha256='cbf33e0d169989c45f250c01e22f6db85471def1c53474a9b408419de2f2e4fa',
)
CACHE = os.environ.get('DAISY_MINGW_CACHE') or os.path.expanduser('~/Library/Caches/DAISY/mingw')
TOOL = 'i686-w64-mingw32-gcc'

def say(m): print(f'mingw_kit: {m}', file=sys.stderr, flush=True)

def _safe_extract(tf, where):
    """every member inside where, by name and by link (the toolchain's own links, bin/i686-w64-mingw32-gcc ->
    clang-target-wrapper.sh, stay inside and pass); Python's data filter as well where it has one"""
    for m in tf.getmembers():
        if m.name.startswith('/') or '..' in m.name.split('/'): raise SystemExit(f'mingw_kit: unexpected member {m.name}')
        if m.issym() or m.islnk():
            tgt = os.path.normpath(os.path.join(os.path.dirname(m.name), m.linkname) if m.issym() else m.linkname)
            if m.linkname.startswith('/') or tgt == '..' or tgt.startswith('../'):
                raise SystemExit(f'mingw_kit: a link that leaves the toolchain: {m.name} -> {m.linkname}')
        if not (m.isfile() or m.isdir() or m.issym() or m.islnk()): raise SystemExit(f'mingw_kit: unexpected member type: {m.name}')
    try: tf.extractall(where, filter='data')
    except TypeError: tf.extractall(where)   # Python before the data filter: the checks above are the guard

def _download(url, dst):
    """streamed to dst, hashed as it comes; (size, sha256)"""
    h = hashlib.sha256(); n = 0
    req = urllib.request.Request(url, headers={'User-Agent': 'DAISY'})
    with urllib.request.urlopen(req, timeout=600) as r, open(dst, 'wb') as f:
        while True:
            b = r.read(1 << 20)
            if not b: break
            f.write(b); h.update(b); n += len(b)
    return n, h.hexdigest()

def kit_bin(dry=False, get=None, cache=None):
    """the pinned toolchain's bin folder; get(url, dst) -> (size, sha256) is the selftest's stand-in for the network"""
    cache = cache or CACHE
    d = os.path.join(cache, PIN['name'][:-len('.tar.xz')]); ok = os.path.join(d, '.daisy-sha256'); b = os.path.join(d, 'bin')
    if os.path.isfile(ok) and open(ok).read().strip() == PIN['sha256'] and os.access(os.path.join(b, TOOL), os.X_OK): return b
    if dry: say(f'would fetch {PIN["url"]} ({PIN["size"] // 1048576} MB, SHA-256 {PIN["sha256"][:16]}...) into {cache}'); return b
    os.makedirs(cache, exist_ok=True)
    # one fetch at a time: two builds starting together each removed the other's finished folder before moving their
    # own in. The second waits, then finds the first one's toolchain and uses it.
    import fcntl  # noqa: PLC0415
    lk = open(os.path.join(cache, '.lock'), 'w')
    fcntl.flock(lk, fcntl.LOCK_EX)
    if os.path.isfile(ok) and open(ok).read().strip() == PIN['sha256'] and os.access(os.path.join(b, TOOL), os.X_OK):
        lk.close(); return b
    t = tempfile.mkdtemp(prefix='daisy-mingw.', dir=cache)
    try:
        arc = os.path.join(t, PIN['name'])
        say(f'fetching the 32-bit Windows toolchain ({PIN["size"] // 1048576} MB, once): {PIN["url"]}')
        n, sha = (get or _download)(PIN['url'], arc)
        if n != PIN['size'] or sha != PIN['sha256']:
            raise SystemExit(f'mingw_kit: {PIN["url"]} is not the pinned toolchain (size {n}, SHA-256 {sha}; pinned {PIN["size"]}, {PIN["sha256"]})')
        try: import lzma  # noqa: F401  (tarfile reads .xz through it)
        except ImportError: raise SystemExit('mingw_kit: this Python has no lzma module, so the .tar.xz cannot be read')
        u = os.path.join(t, 'u'); os.makedirs(u)
        with tarfile.open(arc) as tf: _safe_extract(tf, u)
        top = [x for x in os.listdir(u) if not x.startswith('.')]
        if len(top) != 1 or not os.access(os.path.join(u, top[0], 'bin', TOOL), os.X_OK):
            raise SystemExit(f'mingw_kit: the toolchain did not unpack as expected (top level {top}, no bin/{TOOL})')
        shutil.rmtree(d, ignore_errors=True); shutil.move(os.path.join(u, top[0]), d)
        with open(ok + '.tmp', 'w') as f: f.write(sha + '\n')
        os.replace(ok + '.tmp', ok)   # last: a toolchain without its record is fetched again, never half-used
    finally: shutil.rmtree(t, ignore_errors=True); lk.close()   # closing drops the lock
    say(f'the 32-bit Windows toolchain is in {d}')
    return b

def selftest():
    global PIN
    ok = [0, 0]
    def arm(name, cond, got=''):
        ok[0 if cond else 1] += 1; print(('ok    ' if cond else 'FAIL  ') + name + ('' if cond else f'   (got {str(got)[:300]!r})'))
    arm('the pin names a .tar.xz release of llvm-mingw for macOS by size and SHA-256',
        PIN['url'].endswith('/' + PIN['name']) and PIN['name'].endswith('-macos-universal.tar.xz') and len(PIN['sha256']) == 64 and PIN['size'] > 5e7, PIN)
    T = tempfile.mkdtemp(prefix='mingw-kit-test.')
    try:
        # a stand-in toolchain, packed as the real one is (one top folder, bin with the tool as a link to a wrapper)
        import io, time
        top = PIN['name'][:-len('.tar.xz')]
        def pack(extra=()):
            bio = io.BytesIO()
            with tarfile.open(fileobj=bio, mode='w:xz') as w:
                for name, kind, val in [(f'{top}/bin', 'd', ''), (f'{top}/bin/clang-target-wrapper.sh', 'f', b'#!/bin/sh\necho clang\n'),
                                        (f'{top}/bin/{TOOL}', 'l', 'clang-target-wrapper.sh')] + list(extra):
                    ti = tarfile.TarInfo(name); ti.mtime = int(time.time())
                    if kind == 'd': ti.type = tarfile.DIRTYPE; ti.mode = 0o755; w.addfile(ti)
                    elif kind == 'l': ti.type = tarfile.SYMTYPE; ti.linkname = val; w.addfile(ti)
                    else: ti.size = len(val); ti.mode = 0o755; w.addfile(ti, io.BytesIO(val))
            return bio.getvalue()
        good = pack()
        def fake(data, asked):
            def get(url, dst):
                asked.append(url); open(dst, 'wb').write(data); return len(data), hashlib.sha256(data).hexdigest()
            return get
        real = dict(PIN)
        try:
            asked = []
            try: kit_bin(get=fake(b'not the toolchain', asked), cache=os.path.join(T, 'c1')); err = ''
            except SystemExit as e: err = str(e)
            arm('a download that is not the pinned toolchain is refused, and nothing is left unpacked',
                'is not the pinned toolchain' in err and asked == [PIN['url']] and not os.path.isdir(os.path.join(T, 'c1', top)), err)
            PIN = dict(real, size=len(good), sha256=hashlib.sha256(good).hexdigest())
            b = kit_bin(get=fake(good, []), cache=os.path.join(T, 'c2'))
            arm('the pinned toolchain unpacks into the cache and its bin folder holds the 32-bit compiler (a link inside it)',
                b == os.path.join(T, 'c2', top, 'bin') and os.access(os.path.join(b, TOOL), os.X_OK), b)
            asked = []
            b2 = kit_bin(get=fake(good, asked), cache=os.path.join(T, 'c2'))
            arm('the second use fetches nothing', b2 == b and asked == [], asked)
            os.remove(os.path.join(T, 'c2', top, '.daisy-sha256')); asked = []
            kit_bin(get=fake(good, asked), cache=os.path.join(T, 'c2'))
            arm('a copy without its record (a fetch cut short) is fetched again', asked == [PIN['url']], asked)
            bad = pack([(f'{top}/bin/evil', 'l', '../../../../etc/passwd')])
            PIN = dict(real, size=len(bad), sha256=hashlib.sha256(bad).hexdigest())
            try: kit_bin(get=fake(bad, []), cache=os.path.join(T, 'c3')); err = ''
            except SystemExit as e: err = str(e)
            arm('a link that leaves the toolchain is refused before anything is unpacked', 'leaves the toolchain' in err and not os.path.isdir(os.path.join(T, 'c3', top)), err)
        finally: PIN = real
    finally: shutil.rmtree(T, ignore_errors=True)
    print(f'mingw_kit.py selftest: {ok[0]} ok, {ok[1]} failed')
    return 1 if ok[1] else 0

def main(a):
    if a[:1] == ['--selftest']: return selftest()
    if a[:1] == ['bin']:
        print(kit_bin(dry='--dry-run' in a)); return 0
    print(__doc__); return 2

if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
