#!/usr/bin/env python3
"""rt_swap.py: an Intel Mac app built on a language runtime gets that runtime's arm64 build of the same version
(docs/MAC64.md, batch 6). The app's own code for such a runtime is not x86-64 at all - JavaScript in an asar, Java
bytecode, .NET IL, a Node script - and the runtime's JIT generates code for the processor it runs on, so the native
answer is the runtime built for arm64, not the x86-64 one rewritten:

  electron  Contents/Frameworks/Electron Framework.framework: Electron (Chromium, V8, Node) of the same version;
            the app's main program and its helpers' programs are Electron's own launchers, renamed, and are replaced
            by the arm64 ones; Contents/Resources (app.asar, app.asar.unpacked) stays the app's
  jre       a bundled Java runtime (a folder with lib/libjli.dylib and a release file: Contents/runtime,
            Contents/PlugIns/*.jre, Contents/Home): Eclipse Temurin of the same version (the same feature release
            when that exact one has no arm64 build, which is said)
  dotnet    a self-contained .NET app (libcoreclr.dylib and libhostfxr.dylib beside its assemblies): Microsoft's
            osx-arm64 runtime pack of the same version from NuGet
  node      a node executable the app carries as a helper: Node.js of the same version. A Node with the app packed
            inside it (pkg, nexe) whose JavaScript is there as source (nexe always; pkg with --no-bytecode or source
            assets): Node for arm64 of the same version runs that source through a loader doing what pkg's or nexe's
            own Node does when it starts, and the program becomes a small arm64 launcher. Only when pkg packed V8
            bytecode alone (which only the x86-64 V8 that made it accepts) is the binary rewritten as a program, started
            with NODE_OPTIONS=--jitless (its JIT would ask for executable memory, which is refused)
  mono      Mono in a Xamarin.Mac app: libmonosgen-2.0.dylib (its MonoBundle) becomes Mono 6.12's arm64 build (the
            only Mono release with one; the app's class library must be 6.12's: its corlib version is checked); a
            Mono linked into the launcher is given up for that same arm64 build (build_m64 --redirect mono_: each
            mono_* function of the rewritten launcher jumps to the arm64 one). Mono's arm64 JIT compiles the app's IL
            either way; the launcher's xamarin_* functions are offered to it by name (--export-stubs)

What stays x86-64 after the swap - the app's own native modules (.node), JNI libraries, a jpackage or .NET apphost
launcher - is rewritten by tools/build_m64.py: a library loaded by the swapped runtime with --library (its exports
become arm64 entry points into the lifted code), a launcher as a program.

Every download is checked against the checksum its publisher gives for it (Electron's and Node's SHASUMS256.txt,
Adoptium's API, NuGet's package hash), fetched over HTTPS, and kept in DAISY's caches (DAISY_RT_CACHE moves it);
PINS holds the ones the tests use, checked against those values too. The verified downloads are listed in
<cache>/ledger.json.

  rt_swap.py detect <app>                       what runtimes the app carries (JSON)
  rt_swap.py swap <app copy> [--dry-run]        replace them in place; print JSON: what was swapped, and what
                                                x86-64 code is left (libraries to build with --library, programs)
  rt_swap.py fetch <kind> <version> <arch>      a runtime archive by itself (tests: the x86-64 one to build with)
  rt_swap.py --selftest"""
import sys; sys.dont_write_bytecode = True
import base64, hashlib, json, os, plistlib, re, shutil, subprocess, tarfile, tempfile, urllib.parse, urllib.request, zipfile

CACHE = os.environ.get('DAISY_RT_CACHE') or os.path.expanduser('~/Library/Caches/DAISY/runtimes')
UA = {'User-Agent': 'DAISY-runtime-fetch'}
# the archives the tests use: checked against these as well as against the publisher's list
PINS = {
    'electron-v28.3.3-darwin-arm64.zip': 'c310ab098d8849c4aa05f05b1c8521031241a046e023a911f964fd1db31c64c9',
    'electron-v28.3.3-darwin-x64.zip': '6bc63916b7fe52de7559e7631fef5c93315a18ee90a0d3d08168c91414b09ecf',
    'OpenJDK17U-jre_aarch64_mac_hotspot_17.0.11_9.tar.gz': '003d3e0a65a2f0633b8bfed42be133724b490acb323c174c708d3a446d5fc660',
    'OpenJDK17U-jre_x64_mac_hotspot_17.0.11_9.tar.gz': '232c40bebd6ddbb673862e86e7e6e09bcfe399e5a53c8a6b77bf1ceab8edefd0',
    'OpenJDK17U-jdk_aarch64_mac_hotspot_17.0.11_9.tar.gz': '09a162c58dd801f7cfacd87e99703ed11fb439adc71cfa14ceb2d3194eaca01c',
}
# Mono publishes no checksum for its packages: this one is pinned here, by size and SHA-256 measured from a download
# (rt_swap.py hash <url> prints both); unpinned, it is refused
MONO_PKG = dict(url='https://download.mono-project.com/archive/6.12.0/macos-10-universal/MonoFramework-MDK-6.12.0.206.macos10.xamarin.universal.pkg',
                size=370007450, sha256='80b0dbfa59ba9ed76dbf1393998e6a2ed2d1ccc8f5850c7a46fbe31a2aea88d8')
MONO_CORLIB = '1A5E0066-58DC-428A-B21C-0AD6CDAE2789'   # Mono 6.12's corlib version (mono/mini/main.c MONO_CORLIB_VERSION)


def say(m): print(f'rt_swap: {m}', file=sys.stderr, flush=True)


def _get(url, timeout=60):
    with urllib.request.urlopen(urllib.request.Request(url, headers=UA), timeout=timeout) as r: return r.read()


def _sha(path, algo='sha256'):
    h = hashlib.new(algo)
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''): h.update(b)
    return h


def download(url, name, check, cache=None, get=None):
    """the archive at url, kept in the cache as name; check(path) -> (ok, what it was checked against). A download
    that fails its check is removed and refused"""
    cache = cache or CACHE; os.makedirs(cache, exist_ok=True)
    dst = os.path.join(cache, name)
    if os.path.isfile(dst):
        ok, why = check(dst)
        if ok: return dst
        os.remove(dst)
    tmp = dst + '.part'
    say(f'fetching {url}')
    if get: get(url, tmp)
    else:
        with urllib.request.urlopen(urllib.request.Request(url, headers=UA), timeout=300) as r, open(tmp, 'wb') as o: shutil.copyfileobj(r, o, 1 << 20)
    ok, why = check(tmp)
    if not ok:
        os.remove(tmp); raise SystemExit(f'rt_swap: {url} does not match {why}: refused')
    if name in PINS and _sha(tmp).hexdigest() != PINS[name]:
        os.remove(tmp); raise SystemExit(f'rt_swap: {name} does not match its pin in rt_swap.py: refused')
    os.replace(tmp, dst)
    led = os.path.join(cache, 'ledger.json')
    try: L = json.load(open(led))
    except (OSError, ValueError): L = {}
    L[name] = dict(url=url, checked=why, sha256=_sha(dst).hexdigest(), size=os.path.getsize(dst))
    json.dump(L, open(led + '.tmp', 'w'), indent=1); os.replace(led + '.tmp', led)
    return dst


def sha256_check(want):
    return lambda p: (_sha(p).hexdigest() == want, f'SHA-256 {want}')


# ---------------------------------------------------------------- the runtimes: where to get one, by kind
def fetch_electron(ver, arch, cache=None, get=None):
    a = {'arm64': 'arm64', 'x86_64': 'x64'}[arch]
    name = f'electron-v{ver}-darwin-{a}.zip'
    base = f'https://github.com/electron/electron/releases/download/v{ver}/'
    want = PINS.get(name)
    if not want:
        sums = _get(base + 'SHASUMS256.txt').decode()
        m = re.search(r'^([0-9a-f]{64}) \*?' + re.escape(name) + r'$', sums, re.M)
        if not m: raise SystemExit(f'rt_swap: Electron {ver} lists no {name}')
        want = m.group(1)
    return download(base + name, name, sha256_check(want), cache, get)


def temurin(ver, arch, image='jre'):
    """Adoptium's asset for a Java version string ("17.0.11+9", "1.8.0_402-b06") - (url, name, sha256, exact)"""
    a = {'arm64': 'aarch64', 'x86_64': 'x64'}[arch]
    m = re.match(r'1\.8\.0_(\d+)(?:-b(\d+))?', ver)
    rel = f'jdk8u{m.group(1)}-b{m.group(2) or "01"}' if m else 'jdk-' + ver
    feat = '8' if m else ver.split('.')[0].split('+')[0]
    def asset(q):
        try: d = json.loads(_get(q))
        except Exception: return None   # noqa: BLE001 - "no such release" comes back as an HTTP error
        d = d[0] if isinstance(d, list) and d else d
        b = (d or {}).get('binaries') or []
        return (b[0]['package']['link'], b[0]['package']['name'], b[0]['package']['checksum']) if b else None
    exact = asset(f'https://api.adoptium.net/v3/assets/release_name/eclipse/{urllib.parse.quote(rel)}?architecture={a}&os=mac&image_type={image}')
    if exact: return exact + (True,)
    later = asset(f'https://api.adoptium.net/v3/assets/latest/{feat}/hotspot?architecture={a}&os=mac&image_type={image}')
    if later: return later + (False,)
    raise SystemExit(f'rt_swap: Adoptium has no {image} {ver} (nor any of Java {feat}) for macOS {a}')


def fetch_java(ver, arch, image='jre', cache=None, get=None):
    url, name, sha, exact = temurin(ver, arch, image)
    if not exact: say(f'Java {ver} has no {arch} build at Adoptium: the latest of the same feature release ({name}) instead')
    return download(url, name, sha256_check(sha), cache, get), exact


def fetch_node(ver, arch, cache=None, get=None):
    a = {'arm64': 'arm64', 'x86_64': 'x64'}[arch]
    name = f'node-v{ver}-darwin-{a}.tar.gz'; base = f'https://nodejs.org/dist/v{ver}/'
    m = re.search(r'^([0-9a-f]{64})  ' + re.escape(name) + r'$', _get(base + 'SHASUMS256.txt').decode(), re.M)
    if not m: raise SystemExit(f'rt_swap: Node {ver} lists no {name}')
    return download(base + name, name, sha256_check(m.group(1)), cache, get)


def fetch_mono(cache=None, get=None):
    if not MONO_PKG['sha256']:
        raise SystemExit('rt_swap: Mono 6.12 (arm64) is not pinned yet: Mono publishes no checksum; pin it in rt_swap.py MONO_PKG '
                         f'from "rt_swap.py hash {MONO_PKG["url"]}"')
    return download(MONO_PKG['url'], os.path.basename(MONO_PKG['url']),
                    lambda p: (os.path.getsize(p) == MONO_PKG['size'] and _sha(p).hexdigest() == MONO_PKG['sha256'], f'the pin in rt_swap.py ({MONO_PKG["sha256"][:16]}...)'), cache, get)


def fetch_dotnet(ver, cache=None, get=None):
    pid = 'microsoft.netcore.app.runtime.osx-arm64'
    reg = json.loads(_get(f'https://api.nuget.org/v3/registration5-semver1/{pid}/{ver}.json'))
    cat = json.loads(_get(reg['catalogEntry']))
    want = cat['packageHash']; algo = cat.get('packageHashAlgorithm', 'SHA512').lower()
    name = f'{pid}.{ver}.nupkg'
    return download(f'https://api.nuget.org/v3-flatcontainer/{pid}/{ver}/{name}', name,
                    lambda p: (base64.b64encode(_sha(p, algo).digest()).decode() == want, f'NuGet {algo.upper()} {want[:16]}...'), cache, get)


# ---------------------------------------------------------------- what an app carries
def macho_archs(path):
    try:
        with open(path, 'rb') as f: h = f.read(8)
    except OSError: return set()
    if h[:4] == b'\xcf\xfa\xed\xfe': return {'x86_64' if int.from_bytes(h[4:8], 'little') == 0x01000007 else 'arm64' if int.from_bytes(h[4:8], 'little') == 0x0100000c else '?'}
    if h[:4] in (b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf'):
        r = subprocess.run(['lipo', '-archs', path], capture_output=True, text=True); return set(r.stdout.split())
    return set()


def macho_kind(path):
    """'exe', 'lib' or 'bundle' for a Mach-O, else None (the first slice's file type)"""
    try:
        with open(path, 'rb') as f: h = f.read(4096)
    except OSError: return None
    o = 0
    if h[:4] in (b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf'): o = int.from_bytes(h[16:20], 'big')
    if o:
        with open(path, 'rb') as f: f.seek(o); h = f.read(16)
    if h[:4] != b'\xcf\xfa\xed\xfe': return None
    return {2: 'exe', 6: 'lib', 8: 'bundle'}.get(int.from_bytes(h[12:16], 'little'))


def x86_files(root):
    """every Mach-O under root with x86-64 code and no arm64: (path, kind)"""
    out = []
    for d, ds, fs in os.walk(root):
        for f in fs:
            p = os.path.join(d, f)
            if os.path.islink(p) or not os.path.isfile(p): continue
            k = macho_kind(p)
            if k and 'x86_64' in macho_archs(p) and 'arm64' not in macho_archs(p): out.append((p, k))
    return sorted(out)


def detect(app):
    app = os.path.abspath(app); C = os.path.join(app, 'Contents'); found = []
    fw = os.path.join(C, 'Frameworks', 'Electron Framework.framework')
    if os.path.isdir(fw):
        pl = next((os.path.join(fw, x) for x in ('Resources/Info.plist', 'Versions/A/Resources/Info.plist') if os.path.isfile(os.path.join(fw, x))), None)
        ver = plistlib.load(open(pl, 'rb')).get('CFBundleVersion') if pl else None
        found.append(dict(kind='electron', version=ver, path=fw))
    for d, ds, fs in os.walk(C):
        if 'release' in fs and os.path.isfile(os.path.join(d, 'lib', 'libjli.dylib')):
            rel = dict(re.findall(r'^(\w+)="?([^"\n]*)"?', open(os.path.join(d, 'release'), errors='replace').read(), re.M))
            found.append(dict(kind='jre', version=rel.get('JAVA_RUNTIME_VERSION') or rel.get('JAVA_VERSION'), path=d, vendor=rel.get('IMPLEMENTOR', '')))
            ds[:] = []
        if 'libcoreclr.dylib' in fs and 'libhostfxr.dylib' in fs:
            ver = None
            for f in fs:
                if f.endswith('.deps.json'):
                    try: libs = json.load(open(os.path.join(d, f))).get('libraries', {})
                    except (OSError, ValueError): libs = {}
                    ver = next((k.split('/')[1] for k in libs if k.lower().startswith('runtimepack.microsoft.netcore.app.runtime.osx-')), ver)
            found.append(dict(kind='dotnet', version=ver, path=d))
    for p, k in x86_files(C):
        if os.path.basename(p) == 'libmonosgen-2.0.dylib':
            b = open(p, 'rb').read(); m = re.search(rb'(\d+\.\d+\.\d+\.\d+) \((?:[\w./-]+)', b)
            found.append(dict(kind='mono', version=m.group(1).decode() if m else 'unknown', path=p))
            continue
        if k != 'exe' or 'Electron Framework.framework' in p: continue
        b = open(p, 'rb').read()
        if b'mono_jit_init' in b and b'mono_runtime_invoke' in b and os.path.isdir(os.path.join(C, 'MonoBundle')):
            found.append(dict(kind='mono-static', version='linked in', path=p)); continue
        m = re.search(rb'https://nodejs\.org/download/release/v(\d+\.\d+\.\d+)/', b)
        if m and b'node_module_version' in b:
            found.append(dict(kind='node', version=m.group(1).decode(), path=p, packaged=b'PAYLOAD_POSITION' in b or b'// Pkg' in b or b'<nexe~~sentinel>' in b))
    # a launcher that names Mono's API because it links the libmonosgen being swapped is not Mono linked in
    if any(r['kind'] == 'mono' for r in found): found = [r for r in found if r['kind'] != 'mono-static']
    return found


# ---------------------------------------------------------------- swapping
def _unzip(path, where):
    # ditto keeps the framework symlinks and the extended attributes a zip of an app carries
    subprocess.run(['ditto', '-x', '-k', path, where], check=True)


def _untar(path, where):
    with tarfile.open(path) as tf:
        root = os.path.realpath(where)
        inside = lambda p: os.path.realpath(p) == root or os.path.realpath(p).startswith(root + os.sep)
        for m in tf.getmembers():
            if not inside(os.path.join(where, m.name)): raise SystemExit(f'rt_swap: {path} names a path outside its folder')
            # a link's target too: a symbolic link to /etc (or ../..) let a later member, or the program, write outside
            if m.issym() and (os.path.isabs(m.linkname) or not inside(os.path.join(where, os.path.dirname(m.name), m.linkname))):
                raise SystemExit(f'rt_swap: {path} holds a link that leaves its folder ({m.name} -> {m.linkname})')
            if m.islnk() and not inside(os.path.join(where, m.linkname)):
                raise SystemExit(f'rt_swap: {path} holds a hard link that leaves its folder ({m.name} -> {m.linkname})')
            if m.isdev(): raise SystemExit(f'rt_swap: {path} holds a device file ({m.name})')
        try: tf.extractall(where, filter='data')   # Python's own guard as well, where it has one
        except TypeError: tf.extractall(where)


def swap_electron(app, rt, get=None):
    zp = fetch_electron(rt['version'], 'arm64', get=get)
    w = tempfile.mkdtemp(prefix='electron-', dir=CACHE); _unzip(zp, w)
    E = os.path.join(w, 'Electron.app', 'Contents'); C = os.path.join(app, 'Contents')
    try:
        # the frameworks Electron ships (Electron Framework, Squirrel, Mantle, ReactiveObjC): whole
        for f in os.listdir(os.path.join(E, 'Frameworks')):
            src = os.path.join(E, 'Frameworks', f); dst = os.path.join(C, 'Frameworks', f)
            if f.endswith('.framework') and os.path.isdir(dst): shutil.rmtree(dst); subprocess.run(['ditto', src, dst], check=True)
        # the helpers keep their names and Info.plist (the app's); their programs are Electron's, by variant
        helpers = {}
        for f in os.listdir(os.path.join(E, 'Frameworks')):
            if f.startswith('Electron Helper') and f.endswith('.app'): helpers[f[len('Electron Helper'):-4]] = os.path.join(E, 'Frameworks', f, 'Contents', 'MacOS', f[:-4])
        for f in os.listdir(os.path.join(C, 'Frameworks')):
            m = re.match(r'(.*) Helper( \(\w+\))?\.app$', f)
            if not m: continue
            hp = os.path.join(C, 'Frameworks', f, 'Contents')
            exe = plistlib.load(open(os.path.join(hp, 'Info.plist'), 'rb')).get('CFBundleExecutable', f[:-4])
            src = helpers.get(m.group(2) or '')
            if src: shutil.copy2(src, os.path.join(hp, 'MacOS', exe))
        main = plistlib.load(open(os.path.join(C, 'Info.plist'), 'rb'))['CFBundleExecutable']
        shutil.copy2(os.path.join(E, 'MacOS', 'Electron'), os.path.join(C, 'MacOS', main))
    finally:
        shutil.rmtree(w, ignore_errors=True)
    return f'Electron {rt["version"]} for arm64'


def swap_jre(app, rt, get=None):
    tp, exact = fetch_java(rt['version'], 'arm64', 'jre', get=get)
    w = tempfile.mkdtemp(prefix='jre-', dir=CACHE); _untar(tp, w)
    try:
        home = next(os.path.join(d, 'Contents', 'Home') for d in (os.path.join(w, x) for x in os.listdir(w)) if os.path.isdir(os.path.join(d, 'Contents', 'Home')))
        shutil.rmtree(rt['path']); subprocess.run(['ditto', home, rt['path']], check=True)
    finally:
        shutil.rmtree(w, ignore_errors=True)
    return f'Java {rt["version"]} (Temurin{"" if exact else ", the nearest of the same release"}) for arm64'


def swap_dotnet(app, rt, get=None):
    if not rt.get('version'): raise SystemExit(f'rt_swap: the .NET runtime in {rt["path"]} names no version (no runtimepack in its deps.json)')
    np_ = fetch_dotnet(rt['version'], get=get)
    with zipfile.ZipFile(np_) as z:
        for n in z.namelist():
            m = re.match(r'runtimes/osx-arm64/(?:lib/net[\d.]+|native)/([^/]+)$', n)
            if m and os.path.exists(os.path.join(rt['path'], m.group(1))):
                with z.open(n) as s, open(os.path.join(rt['path'], m.group(1)), 'wb') as o: shutil.copyfileobj(s, o)
    return f'.NET {rt["version"]} for arm64'


def swap_mono(app, rt, get=None):
    mb = os.path.dirname(rt['path'])
    mono_corlib_check(app, rt['version'])
    pk = fetch_mono(get=get)
    w = tempfile.mkdtemp(prefix='mono-', dir=CACHE)
    try:
        subprocess.run(['pkgutil', '--expand-full', pk, os.path.join(w, 'x')], check=True, capture_output=True)
        lib = next(os.path.join(d, f) for d, _, fs in os.walk(os.path.join(w, 'x')) for f in fs if f == 'libmonosgen-2.0.1.dylib' or f == 'libmonosgen-2.0.dylib')
        subprocess.run(['lipo', lib, '-thin', 'arm64', '-output', rt['path']], check=True)
        # its companions in the bundle, by name, when the package has an arm64 one
        for f in os.listdir(mb):
            if f.endswith('.dylib') and f != os.path.basename(rt['path']) and 'x86_64' in macho_archs(os.path.join(mb, f)):
                src = next((os.path.join(d, f) for d, _, fs in os.walk(os.path.join(w, 'x')) for g in fs if g == f), None)
                if src and 'arm64' in macho_archs(src): subprocess.run(['lipo', src, '-thin', 'arm64', '-output', os.path.join(mb, f)], check=True)
    finally:
        shutil.rmtree(w, ignore_errors=True)
    return f'Mono {rt["version"]} -> Mono 6.12.0.206 for arm64'


def mono_corlib_check(app, version):
    corlib = next((os.path.join(d, f) for d, _, fs in os.walk(os.path.join(app, 'Contents')) for f in fs if f == 'mscorlib.dll'), None)
    if corlib and MONO_CORLIB.encode('utf-16le') not in open(corlib, 'rb').read() and MONO_CORLIB.encode() not in open(corlib, 'rb').read():
        raise SystemExit(f'rt_swap: this Xamarin.Mac app was built on Mono {version}, whose class library is not 6.12\'s; '
                         'Mono 6.12 is the only Mono with an arm64 build, and it does not run another version\'s mscorlib')


def _mono_lib(dst, get=None):
    """Mono 6.12's arm64 libmonosgen-2.0 from the pinned universal package, thinned, at dst"""
    pk = fetch_mono(get=get)
    w = tempfile.mkdtemp(prefix='mono-', dir=CACHE)
    try:
        subprocess.run(['pkgutil', '--expand-full', pk, os.path.join(w, 'x')], check=True, capture_output=True)
        lib = next(os.path.join(d, f) for d, _, fs in os.walk(os.path.join(w, 'x')) for f in fs if f in ('libmonosgen-2.0.1.dylib', 'libmonosgen-2.0.dylib'))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        subprocess.run(['lipo', lib, '-thin', 'arm64', '-output', dst], check=True)
    finally:
        shutil.rmtree(w, ignore_errors=True)


def swap_mono_static(app, rt, get=None):
    """Mono linked into the launcher: the arm64 libmonosgen goes into the MonoBundle, and the launcher is rewritten with
    its own Mono given up for it (build_m64 --redirect mono_: each mono_* function of the launcher jumps to the arm64
    one); Mono's own arm64 JIT then compiles the app's IL, as it does in a Xamarin.Mac app built for Apple silicon"""
    mono_corlib_check(app, 'linked in')
    _mono_lib(os.path.join(app, 'Contents', 'MonoBundle', 'libmonosgen-2.0.dylib'), get)
    return f'Mono linked into {os.path.basename(rt["path"])}: given up for Mono 6.12.0.206 for arm64 (MonoBundle/libmonosgen-2.0.dylib)'


# ---------------------------------------------------------------- Node with the app packed inside
PKG_PRELUDE = b'(function(process, require, console, EXECPATH_FD, PAYLOAD_POSITION, PAYLOAD_SIZE) {'
NEXE_SENTINEL = b'<nexe~~sentinel>'


def pkg_layout(b):
    """a pkg binary's payload and prelude (pkg's producer writes the base binary, the payload, the prelude, and
    overwrites the five placeholders in the base with their values padded with spaces) and whether its JavaScript is
    there as source: {payload, payload_size, prelude, prelude_size, source} or None"""
    pre = b.rfind(PKG_PRELUDE)
    if pre < 0: return None
    # PAYLOAD_POSITION is a 22-byte field and PAYLOAD_SIZE an 18-byte one (their placeholders' lengths), and they end
    # where the prelude starts
    fields = [(len(m.group(0)), int(m.group(1))) for m in re.finditer(rb'(?<![0-9 ])(\d+) *(?![0-9 ])', b[:pre]) if len(m.group(0)) in (18, 22)]
    f22 = {v for n, v in fields if n == 22 and v < pre}
    f18 = {v for n, v in fields if n == 18}
    pos = next((v for v in sorted(f22) if pre - v in f18), None)
    if pos is None: return None
    vfs = {}
    i = b.find(b'VIRTUAL_FILESYSTEM', pre)
    if i > 0:
        j = b.find(b'{', i)
        try: vfs = json.JSONDecoder().raw_decode(b[j:].decode('utf-8', 'replace'))[0]
        except ValueError: vfs = {}
    js = [v for k, v in vfs.items() if k.endswith(('.js', '.cjs', '.mjs')) and isinstance(v, dict)]
    # pkg's stores: "0" bytecode (STORE_BLOB), "1" source (STORE_CONTENT)
    return dict(payload=pos, payload_size=pre - pos, prelude=pre, prelude_size=len(b) - pre, source=bool(js) and all('1' in v for v in js))


def nexe_layout(b):
    """a nexe binary's bundled JavaScript (always source) and resources: the footer <nexe~~sentinel> and two doubles,
    the code's and the resources' sizes, with the code and the resources right before the footer"""
    import struct as st
    f = b.rfind(NEXE_SENTINEL)
    if f < 0 or f + 32 > len(b): return None
    cs, rs = (int(x) for x in st.unpack_from('<dd', b, f + 16))
    start = f - rs - cs
    if start < 0 or cs <= 0: return None
    return dict(content=start, content_size=cs, resources=start + cs, resources_size=rs, source=True)


PKG_LOADER = """// written by DAISY (tools/rt_swap.py): the app's pkg payload run on Node for arm64. What pkg's own Node does when it
// starts: read the prelude from the payload file, call it as pkg calls it, then run the entry point it sets
'use strict';
const fs = require('fs'), path = require('path'), vm = require('vm');
const payload = path.join(__dirname, 'payload');
const fd = fs.openSync(payload, 'r');
const L = %LAYOUT%;
const pre = Buffer.alloc(L.prelude_size); fs.readSync(fd, pre, 0, L.prelude_size, L.prelude);
process.argv.splice(1, 1, 'PKG_DUMMY_ENTRYPOINT');
const prelude = vm.runInThisContext(pre.toString(), { filename: 'pkg/prelude/bootstrap.js' });
prelude(process, require, console, fd, L.payload, L.payload_size);
require('module').runMain();
"""
NEXE_LOADER = """// written by DAISY (tools/rt_swap.py): the app's nexe bundle run on Node for arm64. What nexe's own Node does when it
// starts: the layout of the bundle in the payload file as process.__nexe, then the bundled code
'use strict';
const fs = require('fs'), path = require('path'), vm = require('vm');
const payload = path.join(__dirname, 'payload');
const L = %LAYOUT%;
const stat = fs.statSync(payload), fd = fs.openSync(payload, 'r');
Object.defineProperty(process, '__nexe', { value: { layout: { stat, contentSize: L.content_size, contentStart: L.content, resourceStart: L.resources, resourceSize: L.resources_size } } });
const code = Buffer.alloc(L.content_size); fs.readSync(fd, code, 0, L.content_size, L.content);
process.argv.splice(1, 1);
Object.defineProperty(process, 'execPath', { value: payload, writable: true });   // nexe reads its resources from execPath
vm.runInThisContext(code.toString(), { filename: payload, displayErrors: true });
"""
LAUNCHER_C = """/* written by DAISY (tools/rt_swap.py): the program, now Node for arm64 running the app's own payload */
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(int argc, char **argv) {
    char exe[PATH_MAX], d[PATH_MAX], node[PATH_MAX + 64], js[PATH_MAX + 64]; uint32_t n = sizeof exe;
    if (_NSGetExecutablePath(exe, &n) || !realpath(exe, d)) return 127;
    *strrchr(d, '/') = 0;
    snprintf(node, sizeof node, "%s/../Resources/daisy-node/%s/node", d, NAME);
    snprintf(js, sizeof js, "%s/../Resources/daisy-node/%s/loader.js", d, NAME);
    char **a = calloc((size_t)argc + 2, sizeof *a); a[0] = argv[0]; a[1] = js;
    for (int i = 1; i < argc; i++) a[i + 1] = argv[i];
    execv(node, a);
    perror("the app's Node (arm64)"); return 127;
}
"""


def swap_node_packed(app, rt, get=None):
    """the app's JavaScript as source (nexe always; pkg with --no-bytecode or source assets): Node for arm64 of the same
    version runs it, through a loader doing what pkg's or nexe's own Node does when it starts, and the program becomes
    a small arm64 launcher. Bytecode only (pkg's default): None (swap() leaves the binary to be rewritten, --jitless)"""
    b = open(rt['path'], 'rb').read()
    nexe = NEXE_SENTINEL in b
    lay, loader = (nexe_layout(b), NEXE_LOADER) if nexe else (pkg_layout(b), PKG_LOADER)
    if not lay or not lay['source']: return None
    name = os.path.basename(rt['path'])
    dst = os.path.join(app, 'Contents', 'Resources', 'daisy-node', name); os.makedirs(dst, exist_ok=True)
    tp = fetch_node(rt['version'], 'arm64', get=get)
    with tarfile.open(tp) as tf:
        m = next(x for x in tf.getmembers() if x.name.endswith('/bin/node'))
        with tf.extractfile(m) as s, open(os.path.join(dst, 'node'), 'wb') as o: shutil.copyfileobj(s, o)
    os.chmod(os.path.join(dst, 'node'), 0o755)
    shutil.copy2(rt['path'], os.path.join(dst, 'payload'))
    open(os.path.join(dst, 'loader.js'), 'w').write(loader.replace('%LAYOUT%', json.dumps(lay)))
    src = os.path.join(dst, 'launcher.c'); open(src, 'w').write(LAUNCHER_C)
    r = subprocess.run(['clang', '-arch', 'arm64', '-O1', f'-DNAME="{name}"', src, '-o', rt['path']], capture_output=True, text=True)
    os.remove(src)
    if r.returncode: raise SystemExit(f'rt_swap: the launcher for {name} did not build: {r.stderr[-400:]}')
    return f'Node {rt["version"]} for arm64 running {name}\'s packed source ({"nexe" if nexe else "pkg"})'


def swap_node(app, rt, get=None):
    if rt.get('packaged'):
        r = swap_node_packed(app, rt, get)
        if r: return r
        rt['bytecode_only'] = True
        return f'Node {rt["version"]} with the app packed inside as V8 bytecode ({os.path.basename(rt["path"])}): rewritten, started with NODE_OPTIONS=--jitless'
    tp = fetch_node(rt['version'], 'arm64', get=get)
    with tarfile.open(tp) as tf:
        m = next(x for x in tf.getmembers() if x.name.endswith('/bin/node'))
        with tf.extractfile(m) as s, open(rt['path'], 'wb') as o: shutil.copyfileobj(s, o)
    os.chmod(rt['path'], 0o755)
    return f'Node {rt["version"]} for arm64'


SWAP = {'electron': swap_electron, 'jre': swap_jre, 'dotnet': swap_dotnet, 'node': swap_node, 'mono': swap_mono, 'mono-static': swap_mono_static}


def swap(app, dry=False, get=None):
    rts = detect(app); done = []
    for rt in rts:
        if not rt.get('version'): raise SystemExit(f'rt_swap: {rt["kind"]} at {rt["path"]}: its version could not be read')
        if dry: done.append(f'would replace {rt["kind"]} {rt["version"]} ({rt["path"]})'); continue
        done.append(SWAP[rt['kind']](app, rt, get=get))
    left = x86_files(os.path.join(app, 'Contents')) if not dry else []
    main = plistlib.load(open(os.path.join(app, 'Contents', 'Info.plist'), 'rb')).get('CFBundleExecutable')
    mp = os.path.join(app, 'Contents', 'MacOS', main or '')
    return dict(runtimes=rts, swapped=done, args=program_args(app, rts, mp),
                main_native=bool(main) and 'arm64' in macho_archs(mp) and 'x86_64' not in macho_archs(mp),
                libraries=[p for p, k in left if k in ('lib', 'bundle')],
                programs=[p for p, k in left if k == 'exe'])


def program_args(app, rts, mp):
    """what the rewrite of a program left x86-64 needs (build_m64 arguments): a packed Node whose bytecode only its own
    V8 reads runs that V8 without its JIT; a Xamarin.Mac launcher gives its own Mono up for the arm64 one (when linked
    in) and offers its xamarin_* functions to Mono by name either way (DllImport("__Internal"))"""
    args = {}
    for rt in rts:
        if rt['kind'] == 'node' and rt.get('bytecode_only'): args[rt['path']] = ['--env', 'NODE_OPTIONS=--jitless']
        if rt['kind'] == 'mono-static':
            args[rt['path']] = ['--redirect', 'mono_', '--preload', os.path.relpath(os.path.join(app, 'Contents', 'MonoBundle', 'libmonosgen-2.0.dylib'), os.path.dirname(rt['path'])), '--export-stubs']
        if rt['kind'] == 'mono': args[mp] = ['--export-stubs']
    return args


def selftest():
    fails = [0]
    def arm(name, ok, got=''):
        print(('ok   ' if ok else 'FAIL ') + name + ('' if ok else f': {got}')); fails[0] += not ok
    arm('every pin is a SHA-256', all(re.fullmatch(r'[0-9a-f]{64}', v) for v in PINS.values()), PINS)
    with tempfile.TemporaryDirectory() as t:
        global CACHE
        old, CACHE = CACHE, t
        try:
            def bad(url, dst): open(dst, 'wb').write(b'not the archive')
            try:
                download('https://example.invalid/x.zip', 'x.zip', sha256_check('0' * 64), t, get=bad)
                arm('negative control: a download that does not match its checksum is refused', False, 'accepted')
            except SystemExit as e: arm('negative control: a download that does not match its checksum is refused', 'refused' in str(e), e)
            arm('the refused download is not left in the cache', not [x for x in os.listdir(t) if x.startswith('x.zip')], os.listdir(t))
            def good(url, dst): open(dst, 'wb').write(b'archive')
            p = download('https://example.invalid/y.zip', 'y.zip', sha256_check(hashlib.sha256(b'archive').hexdigest()), t, get=good)
            L = json.load(open(os.path.join(t, 'ledger.json')))
            arm('a download that matches is kept and listed in the ledger with what it was checked against',
                os.path.isfile(p) and L['y.zip']['sha256'] == hashlib.sha256(b'archive').hexdigest() and 'SHA-256' in L['y.zip']['checked'], L)
            def pinned_bad(url, dst): open(dst, 'wb').write(b'other')
            try:
                download('https://example.invalid/e.zip', 'electron-v28.3.3-darwin-arm64.zip', lambda p: (True, 'a list'), t, get=pinned_bad)
                arm('negative control: a pinned archive that the publisher list accepts but the pin does not is refused', False, 'accepted')
            except SystemExit as e: arm('negative control: a pinned archive that the publisher list accepts but the pin does not is refused', 'pin' in str(e), e)
        finally:
            CACHE = old
        # detection, on folders shaped like the apps
        a = os.path.join(t, 'E.app', 'Contents'); fw = os.path.join(a, 'Frameworks', 'Electron Framework.framework', 'Resources')
        os.makedirs(fw); plistlib.dump({'CFBundleVersion': '28.3.3'}, open(os.path.join(fw, 'Info.plist'), 'wb'))
        j = os.path.join(a, 'runtime', 'Contents', 'Home'); os.makedirs(os.path.join(j, 'lib'))
        open(os.path.join(j, 'release'), 'w').write('IMPLEMENTOR="Eclipse Adoptium"\nJAVA_VERSION="17.0.11"\nJAVA_RUNTIME_VERSION="17.0.11+9"\n')
        open(os.path.join(j, 'lib', 'libjli.dylib'), 'wb').write(b'')
        n = os.path.join(a, 'MonoBundle'); os.makedirs(n)
        for f in ('libcoreclr.dylib', 'libhostfxr.dylib'): open(os.path.join(n, f), 'wb').write(b'')
        json.dump({'libraries': {'runtimepack.Microsoft.NETCore.App.Runtime.osx-x64/8.0.6': {}}}, open(os.path.join(n, 'App.deps.json'), 'w'))
        got = {(r['kind'], r['version']) for r in detect(os.path.join(t, 'E.app'))}
        arm('Electron, a bundled JRE and a self-contained .NET runtime are found with their versions',
            got == {('electron', '28.3.3'), ('jre', '17.0.11+9'), ('dotnet', '8.0.6')}, got)
        # programs that keep their runtime inside: a packaged Node and a Xamarin.Mac launcher with Mono linked in (small
        # x86-64 programs holding the strings detection reads)
        x = os.path.join(t, 'X.app', 'Contents'); os.makedirs(os.path.join(x, 'MacOS')); os.makedirs(os.path.join(x, 'MonoBundle'))
        src = os.path.join(t, 's.c')
        for name, text in (('Packed', 'https://nodejs.org/download/release/v18.5.0/ node_module_version // PAYLOAD_POSITION //'),
                           ('XamApp', 'mono_jit_init mono_runtime_invoke')):
            open(src, 'w').write(f'const char s[] = "{text}"; int main(void) {{ return s[0]; }}\n')
            subprocess.run(['clang', '-arch', 'x86_64', src, '-o', os.path.join(x, 'MacOS', name)], capture_output=True)
        plistlib.dump({'CFBundleExecutable': 'XamApp'}, open(os.path.join(x, 'Info.plist'), 'wb'))
        if os.path.isfile(os.path.join(x, 'MacOS', 'XamApp')):
            rts = detect(os.path.join(t, 'X.app'))
            got = {(r['kind'], r.get('packaged', False)) for r in rts}
            arm('a packaged Node and a launcher with Mono linked in are found', got == {('node', True), ('mono-static', False)}, got)
            for r in rts:
                if r['kind'] == 'node': r['bytecode_only'] = True
            a = program_args(os.path.join(t, 'X.app'), rts, os.path.join(x, 'MacOS', 'XamApp'))
            xa = a.get(os.path.join(x, 'MacOS', 'XamApp'), [])
            arm('the Mono launcher is rewritten with its mono_* sent to MonoBundle/libmonosgen and its exports offered; no interpreter',
                xa == ['--redirect', 'mono_', '--preload', '../MonoBundle/libmonosgen-2.0.dylib', '--export-stubs'] and 'interpreter' not in str(a), a)
            arm('a bytecode-only packed Node runs its own V8 without the JIT', a.get(os.path.join(x, 'MacOS', 'Packed')) == ['--env', 'NODE_OPTIONS=--jitless'], a)
        else: arm('the x86-64 fixtures built (clang)', False)
        arm('Mono 6.12 is pinned by size and SHA-256', MONO_PKG['size'] > 0 and re.fullmatch(r'[0-9a-f]{64}', MONO_PKG['sha256'] or ''), MONO_PKG)
        # pkg: the base (with the two filled placeholder fields among its bytes), the payload, the prelude with its
        # virtual file system; source (store "1") or bytecode only (store "0")
        for src_, want in ((True, True), (False, False)):
            vfs = {'/snapshot/app/index.js': {'0': [0, 10], '1': [10, 20]} if src_ else {'0': [0, 10]}}
            base = bytearray(b'\x00' * 300); base[10:32] = b'300'.ljust(22); base[40:58] = b'100'.ljust(18)
            blob = bytes(base) + b'P' * 100 + PKG_PRELUDE + b' const VIRTUAL_FILESYSTEM = ' + json.dumps(vfs).encode() + b'; })'
            L = pkg_layout(blob)
            arm(f'pkg layout: payload 300+100, prelude at 400, source {want}', L and (L['payload'], L['payload_size'], L['prelude'], L['source']) == (300, 100, 400, want), L)
        import struct as st
        blob = b'BINARY' + b'console.log(1)' + b'RES' + NEXE_SENTINEL + st.pack('<dd', 14, 3)
        L = nexe_layout(blob)
        arm('nexe layout: the code before the resources before the footer', L and (L['content'], L['content_size'], L['resources'], L['resources_size']) == (6, 14, 20, 3), L)
        arm('negative control: a binary with no pkg prelude has no pkg layout', pkg_layout(b'\x00' * 300 + b'300'.ljust(22)) is None)
        os.makedirs(os.path.join(t, 'Plain.app', 'Contents', 'MacOS'))
        arm('negative control: an app with none of them has nothing to swap', detect(os.path.join(t, 'Plain.app')) == [], detect(os.path.join(t, 'Plain.app')))
    print(f'rt_swap selftest: {fails[0]} failed'); return 1 if fails[0] else 0


def main(a):
    if a[:1] == ['--selftest']: return selftest()
    if a[:1] == ['detect'] and len(a) == 2: print(json.dumps(detect(a[1]), indent=1)); return 0
    if a[:1] == ['swap'] and len(a) >= 2: print(json.dumps(swap(a[1], dry='--dry-run' in a), indent=1)); return 0
    if a[:1] == ['hash'] and len(a) == 2:
        with tempfile.TemporaryDirectory() as t:
            p = os.path.join(t, 'f'); urllib.request.urlretrieve(a[1], p)
            print(f'size={os.path.getsize(p)} sha256={_sha(p).hexdigest()}'); return 0
    if a[:1] == ['fetch'] and len(a) == 4:
        k, v, arch = a[1:]
        p = {'electron': lambda: fetch_electron(v, arch), 'jre': lambda: fetch_java(v, arch, 'jre')[0], 'jdk': lambda: fetch_java(v, arch, 'jdk')[0],
             'node': lambda: fetch_node(v, arch), 'dotnet': lambda: fetch_dotnet(v)}[k]()
        print(p); return 0
    print(__doc__); return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
