#!/usr/bin/env python3
"""intake.py <installer, archive or folder> <output folder>: unpack a game the user owns and pick its program.
Prints one JSON line: {folder, exe, bits, top, engine, candidates, ...}. Folders may be a Steam download (steamapps/common/<game>).
DAISY_EXE=<program> (absolute, or relative to the game's folder) converts that program instead of the one picked here.
intake.py --list <folder>: the ranked programs only ({candidates, plausible}), nothing unpacked, for the app to show.
intake.py --check-exe <folder> <program>: prints the program's path if it is a Windows program inside the folder.
intake.py --selftest: synthetic game folders, one named arm per rule.
Linux programs (an ELF, an AppImage, .deb, .rpm, snap, makeself .run, or a tarball/folder holding ELF programs and no
Windows one) are unpacked and ranked by elf2mac.py; the JSON then says kind "linux" (docs/LINUX.md section 8)."""
import sys; sys.dont_write_bytecode = True   # no .pyc cache: it records the folder the tools ran from
import sys, os, re, subprocess, json, glob, struct, shutil, zlib, zipfile
# never the game, whatever else says so: removing, repairing or installing Windows parts, crash and cheat services
HARDEST = {'unins', 'redist', 'vcredist', 'dxsetup', 'prereq', 'dotnet', 'easyanticheat', 'eac_', 'battleye', 'beservice', '_be.exe', 'start_protected_game'}
SKIP = ('unins', 'crash', 'redist', 'setup', 'vcredist', 'dxsetup', 'prereq', 'dotnet', 'launcher', 'config', 'updater', 'server', 'editor', 'helper', 'touchup', 'start_protected_game', 'easyanticheat', 'eac_', 'battleye', 'beservice', '_be.exe')
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import anticheat
def inno_head(g, n=32 << 20):
    try:
        with open(g, 'rb') as h: return b'Inno Setup Setup Data' in h.read(n)
    except OSError: return False
def inno_text(f, n=64 << 20):
    """'Inno Setup' anywhere in the first 64 MB, read in pieces (a self-extractor that stores an installer)"""
    try:
        with open(f, 'rb') as h:
            prev = b''
            while h.tell() < n:
                c = h.read(1 << 20)
                if not c: return False
                if b'Inno Setup' in prev[-16:] + c: return True
                prev = c
    except OSError: return False
    return False
def unpack(f, d, depth=0):
    os.makedirs(d, exist_ok=True)
    # the marker sits in the setup loader near the start: reading a whole 20-60 GB archive for it ran out of memory
    if inno_head(f, 64 << 20) or inno_text(f):
        r = subprocess.run([sys.executable, '-I', '-B', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'inno.py'), f, d], capture_output=True, text=True)
        if not r.returncode: return
        # not one after all: a self-extracting archive that stores an Inno installer uncompressed also holds the
        # text (TrackMania Nations Forever), so the general unpackers below get their turn
        inno_err = (r.stderr or r.stdout).strip()[-300:]
    else: inno_err = ''
    # an MSI through its own tables (msi.py): real names and folders, and its shortcuts; 7-Zip gave table keys
    if f.lower().endswith('.msi'):
        r = subprocess.run([sys.executable, '-I', '-B', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'msi.py'), f, d], capture_output=True, text=True)
        if r.returncode == 0 and any(x != '.daisy-shortcuts.json' for x in os.listdir(d)): return
        print(f'intake: msi.py: {(r.stderr or r.stdout).strip()[-300:]}; trying 7-Zip', file=sys.stderr)
    # 7-Zip's exit 1 is a warning (a file it could not set the time of, data after the archive's end): what it unpacked
    # is kept and used; a file whose name starts with "-" is given as a path ("./-x"), never read as an option
    fa = f if not os.path.basename(f).startswith('-') else os.path.join(os.path.dirname(f) or '.', os.path.basename(f))
    if fa.startswith('-'): fa = './' + fa
    for c in [['7zz', 'x', '-y', '-o' + d, '--', fa], ['/usr/bin/tar', '-xf', fa, '-C', d], ['unshield', '-d', d, 'x', fa]]:
        if not shutil.which(c[0]): continue
        shutil.rmtree(d); os.makedirs(d)
        rc_ = subprocess.run(c, capture_output=True).returncode
        if (rc_ == 0 or (rc_ == 1 and c[0] == '7zz')) and os.listdir(d):
            if rc_: print(f'intake: 7-Zip warned while unpacking {os.path.basename(f)}; what it unpacked is used', file=sys.stderr)
            break
    else: sys.exit(inno_err or 'cannot unpack ' + f)
    if depth < 2:   # an archive or a first-stage installer may hold the real one
        for g in glob.glob(glob.escape(d) + '/**/*', recursive=True):
            if exes(d): break
            n = os.path.basename(g).lower()
            # an archive, an MSI, or a setup program (a zip holding GameInstaller.exe was converted as the game)
            if n.endswith(('.msi', '.cab', '.7z', '.zip', '.rar')) or (n.endswith('.exe') and (re.search(r'setup|install', n) or inno_head(g))):
                try: unpack(g, g + '_x', depth + 1)
                except SystemExit as x: print(f'intake: {os.path.basename(g)} not unpacked ({x})', file=sys.stderr)
            # a self-extracting archive around an Inno Setup installer (TrackMania Nations Forever): the inner
            # installer is skipped as a setup program, so it is unpacked here instead of being run
            # The marker sits in the setup data right after the small loader program, so the head of the file is
            # read, whatever its size: TMNF's inner installer is far larger than the 64 MB this used to stop at, so
            # it was never unpacked and the outer setup program was converted and run instead
            elif g.lower().endswith('.exe') and inno_head(g): unpack(g, g + '_x', depth + 1)
def pe(f):
    try:
        with open(f, 'rb') as h: b = h.read(4096)
        o = struct.unpack_from('<I', b, 60)[0]; return {0x8664: 64, 0x14c: 32}.get(struct.unpack_from('<H', b, o + 4)[0]) if b[:2] == b'MZ' and b[o:o+4] == b'PE\0\0' else None
    except Exception: return None
# a game's own tools, shipped beside it (Valve's map compilers outweigh portal2.exe and were picked as the game)
TOOLS = {'vbsp', 'vvis', 'vrad', 'hlmv', 'hammer', 'hammerplusplus', 'studiomdl', 'vtex', 'vpk', 'bspzip', 'captioncompiler',
         'shadercompile', 'height2normal', 'motionmapper', 'qc_eyes', 'dmxconvert', 'dmxedit', 'glview', 'demoinfo', 'vbspinfo',
         'mksheet', 'normal2ssbump', 'splitskybox', 'vtf2tga', 'tgadiff', 'vice', 'unrealcef', 'crashreportclient', 'ue4prereqsetup_x64',
         'addoninstaller', 'elementviewer', 'makescenesimage', 'hlfaceposer', 'srcds', 'srcds_console', 'vmpi_service', 'vmpi_transfer', 'captioncompiler'}
def gui(f):
    """a windowed program (subsystem 2) outranks a console one beside it: Xash3D's model tool mdldec.exe is bigger
    than the game and was picked"""
    try:
        with open(f, 'rb') as h: d = h.read(4096)
        o = struct.unpack_from('<I', d, 0x3c)[0]; return struct.unpack_from('<H', d, o + 24 + 68)[0] == 2
    except Exception: return False
# the DLLs a game program loads to draw, play sound or read a pad: a tool, launcher or helper beside it loads none,
# and a bigger one of those (autorun.exe, a settings program, a browser subprocess) outranked the game on size alone
GFX = re.compile(r'^(d3d\d*|d3dx\d.*|dxgi|ddraw|opengl32|vulkan-1|sdl2?|sdl3|glfw3?|fna3d|xinput.*|dinput8?|dsound|xaudio2.*|'
                 r'openal32|fmod.*|bass|steam_api(64)?|unityplayer|gameassembly|mono.*|libgdx.*|allegro.*|sfml-graphics.*)\.dll$', re.I)
def imports(f):
    """the names of the DLLs a PE program imports (its import directory), [] when it cannot be read"""
    try:
        with open(f, 'rb') as h:
            b = h.read(4096); o = struct.unpack_from('<I', b, 0x3c)[0]
            n, opt = struct.unpack_from('<HH', b, o + 6)[0], struct.unpack_from('<H', b, o + 20)[0]
            dd = o + 24 + (112 if struct.unpack_from('<H', b, o + 24)[0] == 0x20b else 96)
            rva = struct.unpack_from('<I', b, dd + 8)[0]
            secs = [struct.unpack_from('<IIII', b, o + 24 + opt + 40 * i + 8) for i in range(min(n, 96))]   # vsize, va, rawsize, rawptr
            def off(r):
                for vs, va, rs, rp in secs:
                    if va <= r < va + max(vs, rs): return rp + r - va
                return None
            def rd(r, k):
                x = off(r)
                if x is None: return b''
                h.seek(x); return h.read(k)
            out = []
            for i in range(256):
                d = rd(rva + 20 * i, 20)
                if len(d) < 20 or d == b'\0' * 20: break
                nm = rd(struct.unpack_from('<I', d, 12)[0], 128).split(b'\0')[0]
                if nm: out.append(nm.decode('latin-1').lower())
            return out
    except Exception: return []
def norm(s): return re.sub(r'[^a-z0-9]', '', s.lower())
REDIST_DIR = re.compile(r'(^|/)(_commonredist|commonredist|redist|redistributables?|_redist|directx|dotnet|vcredist|prereq[a-z]*)(/|$)')
REDIST_EXE = re.compile(r'(ndp\d|vc_?redist|dxsetup|dotnetfx|oalinst|physx|xnafx|dxwebsetup)')
# What a SKIP name says the program is, for the reason shown to the user. A SKIP program is listed (the user may still
# choose it) but never picked on its own: a folder holding only those is not a game (a plug-in installer's leftovers).
SKIPWHY = (('unins', 'an uninstaller'), ('crash', 'a crash reporter'), ('launcher', 'a launcher'), ('updater', 'an updater'),
           ('setup', 'a setup program'), ('config', 'a settings tool'), ('server', 'a server'), ('editor', 'an editor'),
           ('prereq', 'a prerequisites installer'), ('redist', 'a redistributable installer'))
# Helpers that 1.2 did not know by name: ranked below every other program, but still picked when nothing else is there.
SOFT = re.compile(r'autorun|cefsubprocess|cefprocess|webhelper|subprocess|installer|gamecfg|cfg$|patcher|benchmark|bugreport|errorreport|reporter|settings|dedicated|update|repair|register|activat|modmanager|overlay|dxdiag|manual|readme')
# The same, read from the program's own version resource: a launcher called PlayX.exe says "X Launcher" there.
DESC = re.compile(r'\b(launcher|updater|auto[- ]?update|patcher|crash|bug ?report|error ?report|uninstall|setup|installer|configurat|config|settings|benchmark|server|editor|redistributable|anti-?cheat)', re.I)
def u16(b, o): return struct.unpack_from('<H', b, o)[0]
def u32(b, o): return struct.unpack_from('<I', b, o)[0]
def vinfo(f):
    """ProductName, FileDescription, OriginalFilename and InternalName from the program's version resource. Only the
    header and the resource directory are read (seeks), never the whole program."""
    try:
        with open(f, 'rb') as h:
            d = h.read(4096); p = u32(d, 0x3c); o = p + 24; dd = o + (112 if u16(d, o) == 0x20b else 96)
            base = u32(d, dd + 16); so = o + u16(d, p + 20)   # data directory 2: the resource table
            if not base: return {}
            secs = [struct.unpack_from('<IIII', d, so + 40 * i + 8) for i in range(u16(d, p + 6))]
            def rd(rva, n):
                for vs, va, rs, ro in secs:
                    if va <= rva < va + max(vs, rs): h.seek(ro + rva - va); return h.read(n)
                raise ValueError('outside every section')
            def ents(off):   # one resource directory: (id, offset) per entry
                hd = rd(base + off, 16); k = u16(hd, 12) + u16(hd, 14); e = rd(base + off + 16, 8 * k)
                return [struct.unpack_from('<II', e, 8 * i) for i in range(k)]
            off = next(x for i, x in ents(0) if i == 16)   # RT_VERSION
            for _ in range(2):   # its name, then its language: the first of each
                if not off & 0x80000000: return {}
                off = ents(off & 0x7fffffff)[0][1]
            if off & 0x80000000: return {}
            rva, n = struct.unpack_from('<II', rd(base + off, 8))
            s = rd(rva, min(n, 1 << 16)); s = s[:len(s) & ~1].decode('utf-16-le', 'replace')
    except Exception: return {}
    r = {}
    for k in ('ProductName', 'FileDescription', 'OriginalFilename', 'InternalName'):
        # key, its padding, then the value; an empty value is followed by the next entry's binary header, which is
        # not printable text and is dropped
        m = re.search(k + '\x00+([^\x00]+)', s)
        if m and m.group(1).strip().isprintable(): r[k] = m.group(1).strip()
    return r
# The app's name. A folder a build tool made (Unity's "Build", "bin/x64/Release") named the app "Build.app"; the
# program's own name is in its version resource (ProductName, FileDescription), a Unity game's in <name>_Data/app.info
# (company, then product). Then the program's file name, then the folders the user dropped, whichever is not generic.
GENERIC = {'data', 'bin', 'bin64', 'bin32', 'x64', 'x86', 'x8664', 'amd64', 'arm64', 'win64', 'win32', 'windows', 'windowsnoeditor',
           'windowsclient', 'windowsserver', 'binaries', 'program', 'programs', 'app', 'apps', 'files', 'game', 'games', 'release', 'debug',
           'build', 'builds', 'output', 'out', 'dist', 'publish', 'shipping', 'tmp', 'temp', 'downloads', 'desktop', 'documents',
           'launcher', 'start', 'play', 'run', 'main', 'client', 'setup', 'install', 'installer', 'portable', 'new folder', 'newfolder'}
VGENERIC = re.compile(r'^(unity( ?player)?|unity game|game|application|launcher|setup|install(er)?|program|app|main|client|'
                      r'.*operating system|.*\.(exe|dll)|bootstrapper|unreal engine.*|ue4|ue5|electron|nw\.js|java\(tm\).*)$', re.I)
def _tclean(s):
    s = re.sub(r'[™®©]|\((tm|r|c)\)', '', s or '', flags=re.I)
    s = re.sub(r'\s+', ' ', s.replace('/', ' ').replace(':', ' -').replace('\\', ' ')).strip(' .-')
    return s[:60].strip()
def _tok(s): return bool(s) and not VGENERIC.match(s) and norm(s) not in GENERIC and len(norm(s)) >= 2
def title(folder, exe, drop='', bare=False):
    ex = exe if os.path.isabs(exe) else os.path.join(folder, exe)
    v = vinfo(ex)
    # a single program dropped by itself is named by what it is (FileDescription): two tools of one product
    # (Compil32 and ISCC, both "Inno Setup") stay two apps
    for k in (('FileDescription', 'ProductName') if bare else ('ProductName', 'FileDescription')):
        s = _tclean(v.get(k, ''))
        if _tok(s): return s
    stem = os.path.splitext(os.path.basename(ex))[0]
    try:
        with open(os.path.join(os.path.dirname(ex), stem + '_Data', 'app.info'), encoding='utf-8', errors='replace') as h:
            ln = h.read(4096).splitlines()
        s = _tclean(ln[1] if len(ln) > 1 else '')
        if _tok(s): return s
    except OSError: pass
    if _tok(_tclean(stem)): return _tclean(stem)
    # the folders: from the program's own up to what was dropped (a folder), or a bare program's folder
    d, top = os.path.dirname(os.path.abspath(ex)), os.path.abspath(folder)
    cands = []
    while True:
        cands.append(os.path.basename(d))
        if d == top or len(d) <= len(top) or d == os.path.dirname(d): break
        d = os.path.dirname(d)
    if drop and os.path.isdir(drop): cands.append(os.path.basename(os.path.abspath(drop)))
    elif drop and bare: cands.append(os.path.basename(os.path.dirname(os.path.abspath(drop))))
    for c in cands:
        if _tok(_tclean(c)): return _tclean(c)
    return _tclean(stem) or 'game'
def lnk(p):
    """the program a Windows shortcut starts: its LinkInfo path (C:\\Games\\X\\x.exe) and relative path; a shortcut
    that keeps only a shell item list has the .exe names written inside it, which are read instead"""
    try:
        with open(p, 'rb') as h: b = h.read(1 << 16)
        if b[:4] != b'L\0\0\0': return []
        fl = u32(b, 0x14); i = 0x4c; r = []
        def cs(o): return b[o:b.index(b'\0', o)].decode('latin-1')
        if fl & 1: i += 2 + u16(b, i)   # the shell item list
        if fl & 2:   # LinkInfo
            sz, hs, lf = struct.unpack_from('<III', b, i)
            if lf & 1:
                if hs >= 0x24 and u32(b, i + 28):
                    o = e = i + u32(b, i + 28)
                    while b[e:e + 2] not in (b'\0\0', b''): e += 2
                    r.append(b[o:e].decode('utf-16-le', 'replace'))
                lb, sfx = u32(b, i + 16), u32(b, i + 24)
                if lb: r.append(cs(i + lb) + (cs(i + sfx) if sfx else ''))
            i += sz
        w = 2 if fl & 0x80 else 1
        for bit in (4, 8, 0x10, 0x20, 0x40):   # name, relative path, working folder, arguments, icon
            if fl & bit:
                n = u16(b, i); s = b[i + 2:i + 2 + n * w].decode('utf-16-le' if w == 2 else 'latin-1', 'replace'); i += 2 + n * w
                if bit == 8: r.append(s)
        if not any(x.lower().endswith('.exe') for x in r):
            for t in (b.decode('latin-1'), b[:len(b) & ~1].decode('utf-16-le', 'replace'), b[1:][:(len(b) - 1) & ~1].decode('utf-16-le', 'replace')):
                r += re.findall(r'[\w .()\[\]\\:-]+\.exe', t, re.I)
        return [x for x in r if x.lower().endswith('.exe')]
    except Exception: return []
def egmanifest(p):
    """Epic's own install manifest (.egstore/*.manifest): its LaunchExeString. The binary form is a header (magic
    0x44BEC00C, header size, sizes, SHA-1, stored-as flags) then the data, zlib-compressed when flag 1 is set; the data
    opens with the meta block: size, version, feature level, is-file-data, app id, app name, build version, launch exe."""
    try:
        with open(p, 'rb') as h: d = h.read(64 << 20)
        if d[:1] == b'{': return str(json.loads(d).get('LaunchExeString', ''))
        if u32(d, 0) != 0x44BEC00C: return ''
        hs, comp = u32(d, 4), u32(d, 12); body = d[hs:hs + comp]
        if d[36] & 1: body = zlib.decompress(body)
        def fs(o):   # an FString: i32 length, negative for UTF-16, then the text and its terminator
            n = struct.unpack_from('<i', body, o)[0]; o += 4
            if n < 0: return body[o:o - 2 * n].decode('utf-16-le').rstrip('\0'), o - 2 * n
            return body[o:o + n].decode('latin-1').rstrip('\0'), o + n
        o = 4 + 1 + 4 + 1 + 4
        for _ in range(2): _, o = fs(o)
        return fs(o)[0]
    except Exception: return ''
def match(target, base, cands, root):
    """the candidates a launch entry names. Entries are Windows paths, relative to their own file (GOG, Epic) or
    absolute on the machine the installer ran on (shortcuts), so the candidate sharing the longest tail of path parts
    wins; among equals, one under the entry's own folder"""
    t = [x for x in re.split(r'[\\/]+', str(target).strip().strip('"').lower()) if x not in ('', '.', '..')]
    if not t or not t[-1].endswith('.exe'): return []
    best, hit = 0, []
    for g in cands:
        c = os.path.relpath(g, root).lower().split(os.sep); k = 0
        while k < min(len(c), len(t)) and c[-1 - k] == t[-1 - k]: k += 1
        if k and k > best: best, hit = k, [g]
        elif k and k == best: hit.append(g)
    under = [g for g in hit if os.path.normpath(g).lower().startswith(os.path.normpath(base).lower() + os.sep)]
    return under or hit
def rank(d):
    """Every Windows program in the folder, best first: [{g, b, score, tier, why}]. tier 2 = may be the game,
    1 = a helper by name or description (picked only when nothing else is there), 0 = a SKIP or tool name (listed for
    the user, never picked). The game's own launch data ranks first, then engine layout, then the older rules."""
    root = os.path.normpath(d); F = {k: [] for k in ('exe', 'gog', 'item', 'egm', 'lnk', 'vdf', 'acf', 'appid', 'msisc')}
    for q, ds, fs in os.walk(root):
        ds[:] = sorted(x for x in ds if not x.startswith('.') or x.lower() == '.egstore')   # glob's rule: no hidden folders
        for n in sorted(fs):
            l = n.lower(); p = os.path.join(q, n)
            if n == '.daisy-shortcuts.json': F['msisc'].append(p); continue   # msi.py: the MSI's own shortcuts
            if n.startswith('.'): continue   # AppleDouble ._x.exe files on external disks
            # .EXE as well: glob matched the extension case-sensitively, so GAME.EXE was never seen
            if l.endswith('.exe'): F['exe'].append(p)
            elif l.startswith('goggame-') and l.endswith('.info'): F['gog'].append(p)
            elif l.endswith('.item'): F['item'].append(p)
            elif l.endswith('.manifest') and os.path.basename(q).lower() == '.egstore': F['egm'].append(p)
            elif l.endswith('.lnk'): F['lnk'].append(p)
            elif l == 'installscript.vdf': F['vdf'].append(p)
            elif l.startswith('appmanifest_') and l.endswith('.acf'): F['acf'].append(p)
            elif l == 'steam_appid.txt': F['appid'].append(p)
    cands = {}
    for g in F['exe']:
        n = os.path.basename(g).lower(); b = pe(g)
        # installers of Windows parts that Steam and other stores keep beside a game (.NET, Visual C++, DirectX)
        if not b or REDIST_DIR.search(os.path.relpath(os.path.dirname(g), root).lower().replace(os.sep, '/')) or REDIST_EXE.match(n): continue
        cands[g] = b
    names = {norm(os.path.basename(root))}; credit = {}
    def give(target, base, bit, why):
        for g in match(target, base, cands, root):
            if bit > credit.get(g, (0, ''))[0]: credit[g] = (bit, why)
    def text(p, n=1 << 20):
        try:
            with open(p, encoding='utf-8-sig', errors='replace') as h: return h.read(n)
        except OSError: return ''
    def js(p):
        try: j = json.loads(text(p)); return j if isinstance(j, dict) else {}
        except ValueError: return {}
    # GOG: goggame-<id>.info, playTasks; the primary one is what GOG Galaxy's Play button runs
    for p in F['gog']:
        j = js(p); names.add(norm(str(j.get('name', '')))); t = [x for x in j.get('playTasks') or [] if isinstance(x, dict) and x.get('path')]
        for x in [x for x in t if x.get('isPrimary')] or [x for x in t if x.get('category', 'game') == 'game'][:1]:
            give(x['path'], os.path.dirname(p), 1 << 46, "GOG's launch entry")
            # its arguments (a DOSBox game's -conf files): the program needs them to start the game at all
            if x.get('arguments'):
                for g in match(x['path'], os.path.dirname(p), cands, root): LAUNCH_ARGS[g] = str(x['arguments'])
    # Epic: the launcher's .item (LaunchExecutable) and the game's own .egstore manifest (LaunchExeString)
    for p in F['item']:
        j = js(p)
        if j.get('LaunchExecutable'):
            names.add(norm(str(j.get('DisplayName', '')))); give(j['LaunchExecutable'], os.path.dirname(p), 1 << 46, "Epic's launch entry")
            if j.get('LaunchCommand'):
                for g in match(j['LaunchExecutable'], os.path.dirname(p), cands, root): LAUNCH_ARGS[g] = str(j['LaunchCommand'])
    for p in F['egm']:
        x = egmanifest(p)
        if x: give(x, os.path.dirname(os.path.dirname(p)), 1 << 46, "Epic's launch entry")
    # an installer's Start-menu or Desktop shortcut, extracted with the game
    for p in F['lnk']:
        for x in lnk(p): give(x, os.path.dirname(p), 1 << 45, "the installer's shortcut")
    for p in F['msisc']:   # an MSI's Shortcut table (msi.py): the program its Start-menu entry starts, with its arguments
        for sc in js(p).get('shortcuts') or []:
            if not isinstance(sc, dict) or not sc.get('path'): continue
            give(sc['path'], os.path.dirname(p), 1 << 45, "the installer's shortcut")
            if sc.get('arguments'):
                for g in match(sc['path'], os.path.dirname(p), cands, root): LAUNCH_ARGS[g] = str(sc['arguments'])
    # Steam: installscript.vdf names the game's program (firewall and registry entries); appmanifest has its name
    for p in F['vdf']:
        for x in re.findall(r'"([^"]*\.exe)"', text(p), re.I): give(x, os.path.dirname(p), 1 << 44, "named in Steam's install script")
    for p in F['acf']:
        m = re.search(r'"name"\s+"([^"]+)"', text(p))
        if m: names.add(norm(m.group(1)))
    names.discard('')
    # Unreal: <Project>/Binaries/Win64/<Project>-Win64-Shipping.exe is the game; the small <Project>.exe above it only
    # starts it. Either is a working launch, the -Shipping one is preferred, and a launch entry naming the stub counts
    # for the program it starts.
    ship = {g for g in cands if os.path.basename(g).lower()[:-4].endswith('-shipping')
            and re.search(r'binaries[\\/]win(64|32)$', os.path.dirname(g).lower())}
    stub = {}
    for s in ship:
        r0 = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(s))))
        for g in cands:
            if g not in ship and os.path.dirname(g) == r0:
                stub[g] = s
                if g in credit and credit[g][0] > credit.get(s, (0, ''))[0]: credit[s] = (credit[g][0], credit[g][1] + ', through its Unreal stub')
    appid = {os.path.dirname(p) for p in F['appid']}
    r = []
    for g, b in cands.items():
        n = os.path.basename(g).lower(); stem = n[:-4]; s = os.path.getsize(g); v = vinfo(g); why = []; bits = 0
        hard = next((k for k in SKIP if k in n), None) or (stem in TOOLS and 'tool')
        desc = v.get('FileDescription', '')
        vm = any(norm(x) in names for x in (v.get('ProductName', ''), desc, os.path.splitext(v.get('OriginalFilename', ''))[0], os.path.splitext(v.get('InternalName', ''))[0]) if x)
        sw = SOFT.search(stem); dw = DESC.search(desc) if desc and norm(desc) not in names else None
        if g in credit: bits |= credit[g][0]; why.append(credit[g][1])
        dat = glob.glob(glob.escape(g[:-4]) + '_Data')
        if g in ship: bits |= 1 << 43; why.append('the Unreal game program')
        elif g in stub: why.append('Unreal stub that starts ' + os.path.basename(stub[g]))
        if dat: bits |= 1 << 43; why.append(f'Unity program ({os.path.basename(dat[0])} beside it)')
        elif 'shipping' in n and g not in ship: bits |= 1 << 40
        # a Source engine game: its launcher sits above bin\\engine.dll
        if os.path.isfile(os.path.join(os.path.dirname(g), 'bin', 'engine.dll')): bits |= 1 << 42; why.append('Source engine game')
        # the program named after the game's folder (or its store name) is the game, even when a tool beside it is bigger
        if norm(stem) in names: bits |= 1 << 41; why.append('named after the game')
        elif vm: bits |= 1 << 40; why.append('its version info names the game')
        if os.path.dirname(g) in appid: bits |= 1 << 38; why.append('beside steam_appid.txt')
        w = gui(g); bits |= (1 << 39) if w else 0; why.append('windowed' if w else 'console program')
        im = [x for x in imports(g) if GFX.match(x)]
        if im: bits |= 1 << 36; why.append('loads ' + im[0])
        # the 64-bit build of a pair: one megabyte of size used to decide it, so a bigger 32-bit build won
        if b == 64: bits |= 1 << 37
        bits += s
        # A word that marks a helper is a guess from the name; a store's launch entry, the engine's own layout or the
        # game's own name is evidence, and it wins: Crashlands ("crash"), Observer ("server"), ManualSamuel ("manual")
        # and Dispatcher ("patcher") were never picked.
        strong = (credit.get(g, (0,))[0] >= 1 << 45 or g in ship or bool(dat) or norm(stem) in names
                  or os.path.isfile(os.path.join(os.path.dirname(g), 'bin', 'engine.dll')))
        if strong and (hard or sw or dw) and hard not in HARDEST: hard = None; sw = dw = None
        tier = 0 if hard else 1 if sw or dw else 2
        if hard: why.insert(0, 'looks like ' + (dict(SKIPWHY).get(hard) or ("one of the engine's tools" if hard == 'tool' else 'a helper')) + ', not the game')
        elif dw: why.insert(0, f'its version info says "{desc}"')
        elif sw: why.insert(0, f'"{sw.group(0)}" in its name suggests a helper')
        r.append(dict(g=g, b=b, score=(tier << 48) + bits, tier=tier, soft0=bool(hard) and hard not in HARDEST and hard not in ('setup', 'crash'),
                      why=', '.join(why[:3]) + f', {b}-bit, {s / 1048576:.1f} MB'))
    return sorted(r, key=lambda c: (c['score'], c['g']), reverse=True)
LAUNCH_ARGS = {}   # program -> the arguments a store's launch entry starts it with (rank fills it)
def winargs(cmd):
    """a Windows command line split as CommandLineToArgvW splits it, then joined for W64_ARGS: with commas, or
    with \\x1f (marked by a leading \\x1f) when an argument holds a comma"""
    out, cur, q, i, have = [], '', False, 0, False
    while i < len(cmd):
        c = cmd[i]
        if c == '\\':
            n = 0
            while i < len(cmd) and cmd[i] == '\\': n += 1; i += 1
            if i < len(cmd) and cmd[i] == '"': cur += '\\' * (n // 2); have = True
            else: cur += '\\' * n; have = True
            if i < len(cmd) and cmd[i] == '"' and n % 2: cur += '"'; i += 1
            continue
        if c == '"': q = not q; have = True
        elif c in ' \t' and not q:
            if have: out.append(cur); cur, have = '', False
        else: cur += c; have = True
        i += 1
    if have: out.append(cur)
    return ('\x1f' + '\x1f'.join(out)) if any(',' in t for t in out) else ','.join(out)
def exes(d):
    """the programs that may be picked on their own, best first: (score, path, bits). When every program looks like a
    helper (a game folder of one launcher-named program), the best windowed one that is never a game's (HARDEST) is
    the pick, so the conversion runs instead of stopping on "no Windows program"."""
    R = rank(d); e = [(c['score'], c['g'], c['b']) for c in R if c['tier']]
    if e: return e
    return [(c['score'], c['g'], c['b']) for c in R if c.get('soft0') and gui(c['g'])][:1]
def listed(root, R, top=None, n=12):
    """the candidates for the JSON and the app: {exe (relative to the game's folder), score, why}, best first, with
    the program actually used first"""
    rr = os.path.realpath(root)
    r = [dict(exe=os.path.relpath(os.path.realpath(c['g']), rr), score=c['score'], why=c['why']) for c in R]
    if top:
        t = os.path.relpath(os.path.realpath(top), rr); i = next((k for k, c in enumerate(r) if c['exe'] == t), None)
        c = r.pop(i) if i is not None else dict(exe=t, score=0, why='')
        if os.environ.get('DAISY_EXE'): c['why'] = 'chosen by you' + (', ' + c['why'] if c['why'] else '')
        r.insert(0, c)
    return r[:n]
def chosen(folder, p):
    """DAISY_EXE: the program the user chose, absolute or relative to the game's folder. It must be inside the folder
    (everything the game reads comes from there) and be a 32-bit or 64-bit Windows program, or a Linux program (ELF):
    a folder of Linux programs is checked here too, before intake routes it to elf2mac."""
    q = os.path.realpath(p if os.path.isabs(p) else os.path.join(folder, p)); rf = os.path.realpath(folder)
    if not q.startswith(rf + os.sep): sys.exit(f"the chosen program {p} is not inside the game's folder")
    if not os.path.isfile(q) or not (pe(q) or is_elf(q)): sys.exit(f'the chosen program {p} is not a 32-bit or 64-bit Windows program')
    return os.path.join(folder, os.path.relpath(q, rf))   # in the folder's own spelling, as the rules below compare paths
# ---------------------------------------------------------------- Linux programs (docs/LINUX.md section 8)
# elf2mac.py unpacks and ranks them; this only decides when a drop is Linux and gives its answer intake's JSON shape.
# The Windows rules run first wherever the input could be either (a tarball, a zip, a folder): a Linux route is taken
# only when no Windows program was found, so no Windows game changes route.
def _elf2mac():
    """tools/elf2mac.py, or None in a kit that does not ship it: the Windows route must not depend on it"""
    try:
        import elf2mac; return elf2mac
    except ImportError: return None
def is_elf(p):
    try:
        with open(p, 'rb') as h: return h.read(4) == b'\x7fELF'
    except OSError: return False
def linux_sniff(p):
    """what a dropped file is, from its first bytes only: 'package' for the kinds that can only be Linux (an ELF or
    AppImage, .deb, .rpm, snap or squashfs, makeself .run, Flatpak), 'tar' for a tarball (it may hold a Windows game),
    '' for anything else"""
    if os.path.isdir(p): return ''
    try:
        with open(p, 'rb') as h: b = h.read(20000)
    except OSError: return ''
    n = os.path.basename(p).lower()
    if b[:4] in (b'\x7fELF', b'\xed\xab\xee\xdb', b'hsqs') or n.endswith(('.flatpak', '.flatpakref')): return 'package'
    if b[:8] == b'!<arch>\n' and b[8:21] == b'debian-binary': return 'package'
    if b[:2] == b'#!' and (b'makeself' in b.lower() or n.endswith('.run')): return 'package'
    if b[257:262] == b'ustar' or b[:2] == b'\x1f\x8b' or b[:6] == b'\xfd7zXZ\0' or b[:3] == b'BZh' or b[:4] == b'\x28\xb5\x2f\xfd': return 'tar'
    return ''
def linux(src, out, sniff, need=True, res=None):
    """a Linux program or package -> intake's JSON (folder, exe, bits, candidates with why) with kind "linux". folder
    is the package's root (it stands for "/" when the program runs) and exe the program's path inside it, which is
    what `elf2mac.py build <folder>/<exe> <out> --root <folder>` takes. need=False: None when there is no ELF program
    (a tarball or folder that is neither Windows nor Linux keeps intake's own message). res: elf2mac.unpack's answer
    when the tarball was already unpacked by it."""
    elf2mac = _elf2mac()
    if elf2mac is None:
        if need: sys.exit('this DAISY cannot convert Linux programs yet (tools/elf2mac.py is not in its kit)')
        return None
    home = os.path.expanduser('~'); generic = ('/', home) + tuple(os.path.join(home, x) for x in ('Downloads', 'Desktop', 'Documents'))
    if res is not None:
        pass
    elif sniff == 'package' and elf2mac.identify(src)['kind'] == 'elf' and os.path.dirname(os.path.abspath(src)) not in generic:
        # a loose program: its own folder is the package (the libraries it needs sit beside it), as for a Windows .exe
        f0 = os.path.dirname(os.path.abspath(src)); res = dict(kind='elf', root=f0, name=elf2mac._pkg_name(src, {}))
        res.update(elf2mac.rank(f0, res['name'])); res['candidates'].sort(key=lambda c: c['path'] != os.path.relpath(os.path.abspath(src), f0))
    elif sniff == 'package':
        res = elf2mac.unpack(src, out, deps=True)     # a .deb brings its Debian dependencies (elf2mac.deb_deps)
    elif os.path.isdir(src) and getattr(elf2mac, 'flatpak_app', None) and elf2mac.flatpak_app(src):
        res = elf2mac.unpack(src, out)    # an installed Flatpak app: files/ is the root, its runtime the library kit
    else:   # a dropped folder, or what the general tools made of an archive elf2mac did not read (zip, 7z, a zstd tarball)
        root = src if os.path.isdir(src) else out
        if not os.path.isdir(root): return None
        res = dict(kind='folder', root=os.path.abspath(root), name=elf2mac._pkg_name(src, {})); res.update(elf2mac.rank(root, res['name']))
    root, C = res['root'], res['candidates']
    if os.environ.get('DAISY_EXE', '').strip():   # the user's choice: an ELF program inside the package
        p = os.environ['DAISY_EXE'].strip()
        q = os.path.realpath(p if os.path.isabs(p) else os.path.join(root, p)); rr = os.path.realpath(root)
        if not q.startswith(rr + os.sep): sys.exit(f"the chosen program {p} is not inside the package")
        if not is_elf(q): sys.exit(f'the chosen program {p} is not a Linux program')
        rel = os.path.relpath(q, rr); c = next((x for x in C if x['path'] == rel), None)
        C = [dict(c or dict(path=rel, score=0, why='', machine='', type=''), why='chosen by you' + (', ' + c['why'] if c and c['why'] else ''))] + [x for x in C if x['path'] != rel]
        print(f'intake: converting the chosen program {rel}', file=sys.stderr)
    if res.get('java') and not os.environ.get('DAISY_EXE', '').strip():
        # a Java program: the jar is compiled ahead of time into a Mac program (tools/java2mac.py), never its bundled
        # Linux java lifted
        return dict(kind='java', package=res['kind'], folder=root, jar=res['java'][0], title=res.get('name', ''), top=root,
                    candidates=[dict(exe=res['java'][0], score=1000, why='the .desktop entry runs it with java -jar')])
    if not C:
        if need: sys.exit('no Linux program found in ' + os.path.basename(src.rstrip('/')))
        return None
    g = os.path.join(root, C[0]['path']); facts = elf2mac.identify(g)
    machine = facts.get('machine') or C[0].get('machine')
    return dict(kind='linux', package=res['kind'], folder=root, exe=C[0]['path'], bits=facts.get('cls') or (32 if machine == 'i386' else 64),
                machine=machine, type=facts.get('type'), route=facts.get('route', ''), top=root,
                title=res.get('name', '') if _tok(_tclean(res.get('name', ''))) else os.path.basename(C[0]['path']),   # a folder called Build or bin names nothing
                needed=facts.get('needed') or [], skipped=len(res.get('skipped') or []), collisions=res.get('collisions') or [],
                kit=res.get('kit') or '', runtime=res.get('runtime') or '',
                candidates=[dict(exe=c['path'], score=c['score'], why=c['why']) for c in C[:12]])
def sections(f):
    try:
        with open(f, 'rb') as h: b = h.read(4096)
        o = struct.unpack_from('<I', b, 60)[0]; n, opt = struct.unpack_from('<H', b, o + 6)[0], struct.unpack_from('<H', b, o + 20)[0]
        return [b[o + 24 + opt + 40 * i:o + 32 + opt + 40 * i].rstrip(b'\0').decode('latin-1').lower() for i in range(n)]
    except Exception: return []
def _exes_12(d):
    """the 1.2 ranking, unchanged, so the arms below can show which picks it got wrong"""
    r = []; root = norm(os.path.basename(os.path.normpath(d)))
    for g in glob.glob(glob.escape(d) + '/**/*.exe', recursive=True):
        n = os.path.basename(g).lower(); b = pe(g)
        if not b or any(k in n for k in SKIP) or n[:-4] in TOOLS: continue
        if REDIST_DIR.search(os.path.relpath(os.path.dirname(g), d).lower().replace(os.sep, '/')) or REDIST_EXE.match(n): continue
        s = os.path.getsize(g); dat = glob.glob(glob.escape(g[:-4]) + '_Data')
        src = os.path.isfile(os.path.join(os.path.dirname(g), 'bin', 'engine.dll'))
        r.append((s + (1 << 39 if gui(g) else 0) + (1 << 40 if dat or 'shipping' in n else 0) + (1 << 41 if root and norm(n[:-4]) == root else 0) + (1 << 42 if src else 0) + (b == 64) * (1 << 20), g, b))
    return sorted(r, reverse=True)
def _fake_pe(path, bits=64, gui=True, size=0, info=None, imports=()):
    """a program with only what the ranking reads: MZ, PE\\0\\0, machine, subsystem, and a version resource"""
    vi = rs = b''
    if info:
        def st(k, v):   # one String entry: wLength, wValueLength, wType=1, key, padding, value, padding
            x = struct.pack('<HHH', 0, len(v) + 1, 1) + (k + '\0').encode('utf-16-le'); x += b'\0' * (-len(x) % 4)
            x += (v + '\0').encode('utf-16-le'); x += b'\0' * (-len(x) % 4); return struct.pack('<H', len(x)) + x[2:]
        vi = 'VS_VERSION_INFO\0StringFileInfo\0040904b0\0'.encode('utf-16-le') + b''.join(st(k, v) for k, v in info.items())
        hd = struct.pack('<IIHHHH', 0, 0, 0, 0, 0, 1)   # root: RT_VERSION -> name -> language -> data
        rs = (hd + struct.pack('<II', 16, 0x80000018) + hd + struct.pack('<II', 1, 0x80000030) + hd + struct.pack('<II', 0x409, 0x48)
              + struct.pack('<IIII', 0x1058, len(vi), 0, 0) + vi)
    opt = 240 if bits == 64 else 224; dd = 112 if bits == 64 else 96
    mz = bytearray(0x40); mz[:2] = b'MZ'; struct.pack_into('<I', mz, 0x3c, 0x40)
    # an import directory naming each DLL (descriptors, then the names), at RVA 0x8000 in a section of its own
    idt = b''
    if imports:
        names = b''; offs = []
        for x in imports: offs.append(len(names)); names += x.encode() + b'\0'
        base = 20 * (len(imports) + 1)
        idt = b''.join(struct.pack('<IIIII', 0, 0, 0, 0x8000 + base + k, 0) for k in offs) + b'\0' * 20 + names
    coff = b'PE\0\0' + struct.pack('<HHIIIHH', 0x8664 if bits == 64 else 0x14c, (1 if rs else 0) + (1 if idt else 0), 0, 0, 0, opt, 0x22)
    o = bytearray(opt); struct.pack_into('<H', o, 0, 0x20b if bits == 64 else 0x10b); struct.pack_into('<H', o, 68, 2 if gui else 3)
    struct.pack_into('<I', o, dd - 4, 16)
    if rs: struct.pack_into('<II', o, dd + 16, 0x1000, len(rs))
    if idt: struct.pack_into('<II', o, dd + 8, 0x8000, len(idt))
    sec = struct.pack('<8sIIIIIIHHI', b'.rsrc', len(rs), 0x1000, len(rs), 0x400, 0, 0, 0, 0, 0x40000040) if rs else b''
    io = 0x400 + (len(rs) + 0x1ff) // 0x200 * 0x200
    if idt: sec += struct.pack('<8sIIIIIIHHI', b'.idata', len(idt), 0x8000, len(idt), io, 0, 0, 0, 0, 0x40000040)
    h = bytes(mz) + coff + bytes(o) + sec; h += b'\0' * (0x400 - len(h)) + rs
    if idt: h += b'\0' * (io - len(h)) + idt
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'wb') as f: f.write(h); f.truncate(max(size, len(h)))   # sparse: the size costs no disk
def _fake_lnk(path, target):
    """a shortcut with only a LinkInfo local base path, as an installer's Start-menu entry has"""
    h = bytearray(0x4c); struct.pack_into('<I', h, 0, 0x4c); struct.pack_into('<I', h, 0x14, 2)
    lb = target.encode('latin-1') + b'\0'
    li = struct.pack('<IIIIIII', 0x1c + len(lb) + 1, 0x1c, 1, 0, 0x1c, 0, 0x1c + len(lb)) + lb + b'\0'
    with open(path, 'wb') as f: f.write(bytes(h) + li)
def _fake_egstore(path, exe):
    meta = struct.pack('<IBIBI', 0, 0, 18, 1, 0)
    for s in ('Wisp', '1.0.0', exe, ''): meta += struct.pack('<i', len(s) + 1) + s.encode() + b'\0'
    z = zlib.compress(meta); hd = struct.pack('<IIII', 0x44BEC00C, 41, len(meta), len(z)) + b'\0' * 20 + b'\1' + struct.pack('<I', 18)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'wb') as f: f.write(hd + z)
def selftest():
    import tempfile
    T = tempfile.mkdtemp(prefix='intake-selftest.'); bad = []; MB = 1 << 20
    def mk(rel, **kw): _fake_pe(os.path.join(T, rel), **kw)
    def put(rel, s):
        p = os.path.join(T, rel); os.makedirs(os.path.dirname(p), exist_ok=True); open(p, 'w').write(s)
    def say(ok, name, detail):
        print(('ok    ' if ok else 'FAIL  ') + name + ': ' + detail)
        if not ok: bad.append(name)
    def arm(name, folder, want, new=False):
        d = os.path.join(T, folder); e = exes(d); got = os.path.relpath(e[0][1], d) if e else None
        detail = f'picked {got}'
        ok = got == want
        if new:   # the 1.2 ranking must have got this one wrong, or the arm proves nothing about the change
            o = _exes_12(d); old = os.path.relpath(o[0][1], d) if o else None; detail += f'; 1.2 picked {old}'; ok = ok and old != want
        say(ok, name, detail + ('' if got == want else f' (want {want})'))
    try:
        # names with a helper word inside them, the game's own (review 12-07: each was never picked)
        mk('Crashlands/Crashlands.exe', bits=32, size=8 * MB); mk('Crashlands/crashpad_handler.exe', size=2 * MB)
        arm('a game whose name holds "crash" (Crashlands) is picked when named after its folder', 'Crashlands', 'Crashlands.exe', new=True)
        mk('Observer/Observer.exe', size=MB // 3); mk('Observer/Observer/Binaries/Win64/Observer-Win64-Shipping.exe', size=70 * MB)
        arm('an Unreal game whose name holds "server" (Observer) is picked by its -Shipping layout', 'Observer', 'Observer/Binaries/Win64/Observer-Win64-Shipping.exe', new=True)
        mk('MS Release/ManualSamuel.exe', size=1 * MB); os.makedirs(os.path.join(T, 'MS Release/ManualSamuel_Data'))
        mk('MS Release/tracker.exe', size=4 * MB)
        arm('a Unity game whose name holds "manual" beats an unlisted bigger program', 'MS Release', 'ManualSamuel.exe')
        # a 32/64-bit pair: the 64-bit build, even when the 32-bit one is bigger
        mk('Twinpeak/Twinpeak32.exe', bits=32, size=14 * MB); mk('Twinpeak/Twinpeak64.exe', size=11 * MB)
        arm('the 64-bit build of a pair wins over a bigger 32-bit build', 'Twinpeak', 'Twinpeak64.exe')
        # helpers nobody listed: the game loads Direct3D, they load nothing a game needs
        mk('Kiln Saga/kiln.exe', size=6 * MB, imports=['KERNEL32.dll', 'd3d11.dll', 'XINPUT1_3.dll'])
        mk('Kiln Saga/autorun.exe', size=9 * MB, imports=['KERNEL32.dll', 'USER32.dll'])
        mk('Kiln Saga/GameCfg.exe', size=8 * MB, imports=['KERNEL32.dll', 'USER32.dll'])
        mk('Kiln Saga/Tools/UnrealCEFSubProcess.exe', size=30 * MB, imports=['KERNEL32.dll'])
        arm('helpers bigger than the game (autorun, a settings program, a browser subprocess) lose to the program that loads Direct3D', 'Kiln Saga', 'kiln.exe', new=True)
        mk('Toolbox/Toolbox.exe', size=9 * MB, imports=['KERNEL32.dll', 'USER32.dll']); mk('Toolbox/render.exe', size=3 * MB, imports=['d3d9.dll'])
        arm('the graphics signal does not outrank the program named after the folder', 'Toolbox', 'Toolbox.exe')
        # every program looks like a helper: the windowed launcher-named one is converted rather than nothing
        mk('Solo/GameLauncher.exe', size=5 * MB); mk('Solo/unins000.exe', size=1 * MB)
        arm('a folder whose only program is launcher-named still converts it (never the uninstaller)', 'Solo', 'GameLauncher.exe', new=True)
        mk('Clean/unins000.exe', size=1 * MB); mk('Clean/vcredist_x64.exe', size=14 * MB)
        arm('an uninstaller and a redistributable alone are never a pick', 'Clean', None)
        # GOG: the primary play task is the DX9 build; the bigger DX11 build beside it is a second task
        mk('Tomb Raider GOTY/bin/tomb_dx9.exe', bits=32, size=2 * MB); mk('Tomb Raider GOTY/bin/tomb_dx11.exe', bits=32, size=6 * MB)
        put('Tomb Raider GOTY/goggame-1207658930.info', json.dumps({'gameId': '1207658930', 'name': 'Tomb Raider', 'playTasks': [
            {'category': 'game', 'isPrimary': True, 'name': 'Tomb Raider', 'path': 'bin\\tomb_dx9.exe', 'type': 'FileTask'},
            {'category': 'game', 'name': 'Tomb Raider DX11', 'path': 'bin\\tomb_dx11.exe', 'type': 'FileTask'}]}))
        arm("GOG's primary play task wins over a bigger build of the same game", 'Tomb Raider GOTY', 'bin/tomb_dx9.exe', new=True)
        mk('DosQuest/DOSBOX/dosbox.exe', bits=32, size=3 * MB)
        put('DosQuest/goggame-1.info', json.dumps({'name': 'DosQuest', 'playTasks': [{'category': 'game', 'isPrimary': True, 'path': 'DOSBOX\\dosbox.exe',
            'arguments': '-conf "..\\dosboxQuest.conf" -noconsole -c "exit"', 'workingDir': 'DOSBOX'}]}))
        exes(os.path.join(T, 'DosQuest')); _ga = [v for k, v in LAUNCH_ARGS.items() if k.endswith('dosbox.exe')]
        say(_ga == ['-conf "..\\dosboxQuest.conf" -noconsole -c "exit"'], "GOG's launch arguments ride with the program (a DOSBox game's -conf)", str(_ga))
        _w = winargs(_ga[0] if _ga else ''); _w2 = winargs('-c "mount c .,x" "a\\\\" b')
        say(_w == '-conf,..\\dosboxQuest.conf,-noconsole,-c,exit' and _w2 == '\x1f-c\x1fmount c .,x\x1fa\\\x1fb',
            'launch arguments are split as Windows splits them (quotes, backslashes; a comma inside one switches the separator)', repr((_w, _w2)))
        # Epic: the launcher's .item names the program; a bigger map tool sits beside it
        mk('HollowEpic/HollowRun.exe', size=3 * MB); mk('HollowEpic/mapper.exe', size=9 * MB)
        put('HollowEpic/7B2A.item', json.dumps({'DisplayName': 'Hollow Run', 'LaunchExecutable': 'HollowRun.exe', 'InstallLocation': 'C:\\Program Files\\Epic Games\\Hollow'}))
        arm("Epic's .item LaunchExecutable wins over a bigger tool", 'HollowEpic', 'HollowRun.exe', new=True)
        mk('WispInstall/Bin/WispGame.exe', size=2 * MB); mk('WispInstall/Bin/WispTool.exe', size=5 * MB)
        _fake_egstore(os.path.join(T, 'WispInstall/.egstore/0001.manifest'), 'Bin/WispGame.exe')
        arm("Epic's .egstore manifest (binary, zlib) names the program", 'WispInstall', 'Bin/WispGame.exe', new=True)
        # Unity: X.exe beside X_Data; the crash handler and a bigger tracker are not the game
        mk('MuddyRacing/Muddy.exe', size=1 * MB); os.makedirs(os.path.join(T, 'MuddyRacing/Muddy_Data'))
        mk('MuddyRacing/UnityCrashHandler64.exe', size=3 * MB); mk('MuddyRacing/tracker.exe', size=4 * MB)
        arm('Unity: the program beside its _Data folder', 'MuddyRacing', 'Muddy.exe')
        # Unreal: the stub at the top is named after the folder, which 1.2 ranked above the -Shipping program
        mk('Proj/Proj.exe', size=MB // 3); mk('Proj/Proj/Binaries/Win64/Proj-Win64-Shipping.exe', size=80 * MB)
        mk('Proj/Engine/Binaries/Win64/CrashReportClient.exe', size=20 * MB)
        arm('Unreal: the -Shipping program wins over its stub named after the folder', 'Proj', 'Proj/Binaries/Win64/Proj-Win64-Shipping.exe', new=True)
        mk('Grove/Grove.exe', size=MB // 3); mk('Grove/Grove/Binaries/Win64/Grove-Win64-Shipping.exe', size=60 * MB)
        put('Grove/G1.item', json.dumps({'DisplayName': 'Grove', 'LaunchExecutable': 'Grove.exe'}))
        arm("Unreal: Epic launching the stub still converts the -Shipping program", 'Grove', 'Grove/Binaries/Win64/Grove-Win64-Shipping.exe', new=True)
        # launchers bigger than the game: by name, and by version info only
        mk('Lantern/Launcher.exe', size=40 * MB); mk('Lantern/lantern_game.exe', size=5 * MB)
        arm('a launcher.exe bigger than the game is never picked', 'Lantern', 'lantern_game.exe')
        mk('Ember/PlayEmber.exe', size=30 * MB, info={'ProductName': 'Ember', 'FileDescription': 'Ember Launcher', 'OriginalFilename': 'PlayEmber.exe'})
        mk('Ember/bin/ember_x64.exe', size=10 * MB, info={'ProductName': 'Ember', 'FileDescription': 'Ember', 'OriginalFilename': 'ember_x64.exe'})
        arm('a launcher known only by its version info ("Ember Launcher") goes below the game', 'Ember', 'bin/ember_x64.exe', new=True)
        # crash reporters: by name, and by version info only
        mk('Quill/CrashReporter.exe', size=50 * MB); mk('Quill/QuillGame.exe', size=5 * MB)
        arm('a crash reporter bigger than the game is never picked', 'Quill', 'QuillGame.exe')
        mk('QuillTwo/bs64.exe', size=20 * MB, info={'ProductName': 'BugSplat', 'FileDescription': 'BugSplat Crash Reporter'}); mk('QuillTwo/q.exe', size=5 * MB)
        arm('a crash reporter known only by its version info goes below the game', 'QuillTwo', 'q.exe', new=True)
        # uninstallers: never picked, still listed; a folder of nothing else has no game
        mk('Fen/unins000.exe', bits=32, size=3 * MB); mk('Fen/fen_game.exe', bits=32, size=1 * MB)
        arm('an uninstaller bigger than the game is never picked', 'Fen', 'fen_game.exe')
        mk('OnlyUnins/unins000.exe', bits=32, size=3 * MB)
        r = rank(os.path.join(T, 'OnlyUnins'))
        say(not exes(os.path.join(T, 'OnlyUnins')) and len(r) == 1 and r[0]['tier'] == 0 and 'uninstaller' in r[0]['why'],
            'a folder holding only an uninstaller picks nothing but lists it', f"listed {[(os.path.basename(c['g']), c['why']) for c in r]}")
        # an installer's shortcut: absolute path on the machine it was made on; the folder name matches nothing
        mk('MarshFiles/bin/marsh.exe', size=2 * MB); mk('MarshFiles/bin/mtool.exe', size=7 * MB)
        _fake_lnk(os.path.join(T, 'MarshFiles/Marsh.lnk'), 'C:\\Games\\Marsh\\bin\\marsh.exe')
        arm("an installer shortcut's target wins over a bigger program", 'MarshFiles', 'bin/marsh.exe', new=True)
        # the older rules, kept
        mk('Hexen/hexen.exe', bits=32, size=1 * MB); mk('Hexen/glbsp.exe', bits=32, size=3 * MB)
        arm("the program named after the folder wins over a bigger tool", 'Hexen', 'hexen.exe')
        mk('Xash/xash.exe', bits=32, size=1 * MB); mk('Xash/mdldec.exe', bits=32, gui=False, size=4 * MB)
        arm('a windowed program wins over a bigger console tool', 'Xash', 'xash.exe')
        mk('Portal 2/portal2.exe', bits=32, size=MB // 2); put('Portal 2/bin/engine.dll', 'x'); mk('Portal 2/bin/vbsp.exe', bits=32, size=3 * MB)
        mk('Portal 2/bin/shadercompile.exe', bits=32, size=3 * MB)
        arm('Source: the launcher above bin\\engine.dll wins over the map tools', 'Portal 2', 'portal2.exe')
        mk('Cave/game/cave64.exe', size=3 * MB); put('Cave/game/steam_appid.txt', '480'); mk('Cave/tools/viewer.exe', size=6 * MB)
        arm('Steam: the program beside steam_appid.txt wins over a bigger one', 'Cave', 'game/cave64.exe', new=True)
        mk('Trek/t64.exe', size=2 * MB, info={'ProductName': 'Trek', 'FileDescription': 'Trek'}); mk('Trek/viewer.exe', size=5 * MB)
        arm("the version info naming the game wins over a bigger program", 'Trek', 't64.exe', new=True)
        mk('Rift/RIFT.EXE', bits=32, size=2 * MB); mk('Rift/docs/viewer.exe', bits=32, size=1 * MB)
        arm('an upper-case GAME.EXE is seen (glob matched .exe case-sensitively)', 'Rift', 'RIFT.EXE', new=True)
        # the whole program: candidates in the JSON, DAISY_EXE, --list, --check-exe
        me = os.path.abspath(__file__)
        def run(args, exe=None):
            env = {k: v for k, v in os.environ.items() if k != 'DAISY_EXE'}
            if exe is not None: env['DAISY_EXE'] = exe
            p = subprocess.run([sys.executable, '-I', '-B', me] + args, capture_output=True, text=True, env=env, timeout=60)
            try: j = json.loads(p.stdout.strip().splitlines()[-1])
            except (ValueError, IndexError): j = {}
            return p.returncode, j, p.stderr.strip()
        tomb = os.path.join(T, 'Tomb Raider GOTY')
        rc, j, err = run([tomb, tomb]); c = j.get('candidates') or [{}]
        say(rc == 0 and j.get('exe') == 'tomb_dx9.exe' and c[0].get('exe') == 'bin/tomb_dx9.exe' and 'GOG' in c[0].get('why', '') and len(c) == 2,
            'the JSON lists the candidates best first, exe is the first', f"rc {rc}, exe {j.get('exe')}, candidates {[(x.get('exe'), x.get('why')) for x in c]} {err[-200:]}")
        hexen = os.path.join(T, 'Hexen')
        rc, j, err = run([hexen, hexen], exe='glbsp.exe'); c = j.get('candidates') or [{}]
        say(rc == 0 and j.get('exe') == 'glbsp.exe' and c[0].get('exe') == 'glbsp.exe' and c[0].get('why', '').startswith('chosen by you'),
            'DAISY_EXE relative to the folder replaces the pick', f"rc {rc}, exe {j.get('exe')}, first {c[0]}")
        rc, j, err = run([hexen, hexen], exe=os.path.join(hexen, 'glbsp.exe'))
        say(rc == 0 and j.get('exe') == 'glbsp.exe', 'DAISY_EXE absolute replaces the pick', f"rc {rc}, exe {j.get('exe')}")
        rc, j, err = run([hexen, hexen], exe='../Fen/fen_game.exe')
        say(rc != 0 and 'not inside' in err, 'DAISY_EXE outside the game folder is refused', f'rc {rc}: {err[-120:]}')
        put('Hexen/notes.exe', 'not a program')
        rc, j, err = run([hexen, hexen], exe='notes.exe')
        say(rc != 0 and 'not a 32-bit or 64-bit' in err, 'DAISY_EXE that is not a Windows program is refused', f'rc {rc}: {err[-120:]}')
        rc, j, err = run(['--list', tomb]); c = j.get('candidates') or [{}]
        say(rc == 0 and j.get('plausible') == 2 and [x.get('exe') for x in c] == ['bin/tomb_dx9.exe', 'bin/tomb_dx11.exe'],
            '--list ranks without converting', f"rc {rc}, plausible {j.get('plausible')}, {[x.get('exe') for x in c]}")
        rc, j, err = run(['--list', os.path.join(T, 'Tomb Raider GOTY/goggame-1207658930.info')])
        say(rc == 0 and j.get('candidates') == [], '--list of a file (an installer) lists nothing', f"rc {rc}, {j}")
        p = subprocess.run([sys.executable, '-I', '-B', me, '--check-exe', hexen, 'hexen.exe'], capture_output=True, text=True, timeout=60)
        say(p.returncode == 0 and p.stdout.strip() == os.path.join(hexen, 'hexen.exe'), '--check-exe prints the program inside the folder', f'rc {p.returncode}: {p.stdout.strip()[-80:]}')
        # Linux programs (elf2mac.py): routed only when no Windows program is there, in intake's JSON shape
        import elf2mac as X, tarfile, io
        def putb(rel, data):
            q = os.path.join(T, rel); os.makedirs(os.path.dirname(q), exist_ok=True); open(q, 'wb').write(data); return q
        def tgz(rel, files):
            bio = io.BytesIO()
            with tarfile.open(fileobj=bio, mode='w:gz') as t:
                for n, d in files:
                    ti = tarfile.TarInfo(n); ti.size = len(d); ti.mode = 0o755; t.addfile(ti, io.BytesIO(d))
            return putb(rel, bio.getvalue())
        static, lib = X._elf(etype=2), X._elf(etype=3, soname='libfoo.so.1')
        data = X._tar_pack([('./usr/bin/hello', static, 0o755), ('./usr/lib/x86_64-linux-gnu/libfoo.so.1', lib, 0o644)], 'xz')
        ctrl = X._tar_pack([('./control', b'Package: hello\nVersion: 2.10\nArchitecture: amd64\n', 0o644)], 'gz')
        deb = putb('pkgs/hello_2.10_amd64.deb', X._ar_pack([('debian-binary', b'2.0\n'), ('control.tar.gz', ctrl), ('data.tar.xz', data)]))
        rc, j, err = run([deb, os.path.join(T, 'out-deb')]); c = j.get('candidates') or [{}]
        say(rc == 0 and j.get('kind') == 'linux' and j.get('package') == 'deb' and j.get('exe') == 'usr/bin/hello' and j.get('bits') == 64
            and j.get('route') == 'lift-x86_64' and j.get('title') == 'hello' and c[0].get('exe') == 'usr/bin/hello' and c[0].get('why')
            and os.path.isfile(os.path.join(j.get('folder', ''), 'usr/bin/hello')),
            'Linux: a .deb is unpacked by elf2mac and its program picked (kind linux)', f"rc {rc}, {j} {err[-160:]}")
        ldeb = putb('pkgs/libfoo1_1.0_amd64.deb', X._ar_pack([('debian-binary', b'2.0\n'), ('control.tar.gz', ctrl),
                    ('data.tar.xz', X._tar_pack([('./usr/lib/x86_64-linux-gnu/libfoo.so.1', lib, 0o644)], 'xz'))]))
        rc, j, err = run([ldeb, os.path.join(T, 'out-ldeb')])
        say(rc != 0 and 'no Linux program found' in err, 'Linux: a .deb of libraries only is refused by name', f'rc {rc}: {err[-120:]}')
        tg = tgz('pkgs/hello-2.10-linux-x86_64.tar.gz', [('hello-2.10/bin/hello', static), ('hello-2.10/share/hello.txt', b'hi')])
        rc, j, err = run([tg, os.path.join(T, 'out-tgz')])
        say(rc == 0 and j.get('kind') == 'linux' and j.get('package') == 'tar' and j.get('exe') == 'hello-2.10/bin/hello',
            'Linux: a tarball with an ELF program and no Windows one goes the Linux route', f"rc {rc}, {j} {err[-160:]}")
        _fake_pe(os.path.join(T, 'pe/wgame.exe'), size=MB)
        tw = tgz('pkgs/wgame.tar.gz', [('WGame/wgame.exe', open(os.path.join(T, 'pe/wgame.exe'), 'rb').read()), ('WGame/tools/helper', static)])
        rc, j, err = run([tw, os.path.join(T, 'out-tw')])
        say(rc == 0 and j.get('kind') is None and j.get('exe') == 'wgame.exe', 'Linux: a tarball holding a Windows program stays Windows (an ELF beside it changes nothing)',
            f"rc {rc}, kind {j.get('kind')}, exe {j.get('exe')} {err[-160:]}")
        putb('LinuxTool/bin/lxtool', static); putb('LinuxTool/bin/lxtool-helper', static); putb('LinuxTool/lib/libfoo.so.1', lib)
        lxf = os.path.join(T, 'LinuxTool')
        rc, j, err = run([lxf, lxf]); c = j.get('candidates') or [{}]
        say(rc == 0 and j.get('kind') == 'linux' and j.get('package') == 'folder' and j.get('exe') == 'bin/lxtool' and os.path.realpath(j.get('folder', '')) == os.path.realpath(lxf)
            and 'libfoo' not in ' '.join(x.get('exe', '') for x in c), 'Linux: a dropped folder of ELF programs is ranked in place (libraries are not candidates)',
            f"rc {rc}, {j} {err[-160:]}")
        rc, j, err = run([lxf, lxf], exe='bin/lxtool-helper'); c = j.get('candidates') or [{}]
        say(rc == 0 and j.get('exe') == 'bin/lxtool-helper' and c[0].get('why', '').startswith('chosen by you'), 'Linux: DAISY_EXE picks another program in the package',
            f"rc {rc}, exe {j.get('exe')}, first {c[0]} {err[-120:]}")
        rc, j, err = run([lxf, lxf], exe='../Hexen/hexen.exe')
        say(rc != 0 and 'not inside' in err, 'Linux: DAISY_EXE outside the package is refused', f'rc {rc}: {err[-120:]}')
        p = subprocess.run([sys.executable, '-I', '-B', me, '--check-exe', lxf, 'bin/lxtool'], capture_output=True, text=True, timeout=60)
        say(p.returncode == 0 and p.stdout.strip() == os.path.join(lxf, 'bin/lxtool'), '--check-exe accepts a Linux program in a dropped folder', f'rc {p.returncode}: {p.stdout.strip()[-80:]}')
        rc, j, err = run(['--list', lxf]); c = j.get('candidates') or [{}]
        say(rc == 0 and j.get('kind') == 'linux' and c[0].get('exe') == 'bin/lxtool', '--list of a Linux folder lists its ELF programs', f"rc {rc}, {j}")
        putb('Mixed/mixed.exe', open(os.path.join(T, 'pe/wgame.exe'), 'rb').read()); putb('Mixed/mixed', static)
        rc, j, err = run([os.path.join(T, 'Mixed'), os.path.join(T, 'Mixed')])
        say(rc == 0 and j.get('kind') is None and j.get('exe') == 'mixed.exe', 'Linux: a folder with a Windows and a Linux build stays Windows', f"rc {rc}, kind {j.get('kind')}, exe {j.get('exe')}")
        os.makedirs(os.path.join(T, 'JarDrop'), exist_ok=True)
        with zipfile.ZipFile(os.path.join(T, 'JarDrop/Game.jar'), 'w') as z: z.writestr('META-INF/MANIFEST.MF', 'Manifest-Version: 1.0\nMain-Class: a.B\n')
        rc, j, err = run([os.path.join(T, 'JarDrop/Game.jar'), os.path.join(T, 'JarDrop/out')])
        say(rc == 0 and j.get('kind') == 'java' and j.get('jar') == 'Game.jar', 'a dropped jar with a Main-Class takes the Java route', f"rc {rc}, {j}")
        mk('Wrapped/Wrapped.exe', size=MB // 4); _wz = io.BytesIO()
        with zipfile.ZipFile(_wz, 'w') as z: z.writestr('META-INF/MANIFEST.MF', 'Manifest-Version: 1.0\nMain-Class: a.B\n')
        with open(os.path.join(T, 'Wrapped/Wrapped.exe'), 'ab') as h: h.write(_wz.getvalue())
        rc, j, err = run([os.path.join(T, 'Wrapped'), os.path.join(T, 'Wrapped')])
        say(rc == 0 and j.get('kind') == 'java' and j.get('jar') == 'Wrapped.exe', 'a Windows exe with a jar appended (launch4j) takes the Java route', f"rc {rc}, {j} {err[-200:]}")
        mk('Drop/GameSetup.exe', bits=32, size=2 * MB)
        rc, j, err = run([os.path.join(T, 'Drop/GameSetup.exe'), os.path.join(T, 'Drop/out')])
        say(rc == 0 and j.get('exe') == 'GameSetup.exe' and 'converting the installer itself' in err, 'an installer no reader unpacks is converted itself, and says so', f"rc {rc}, exe {j.get('exe')}, {err.strip()[-120:]}")
        rc, j, err = run([os.path.join(T, 'Mixed'), os.path.join(T, 'Mixed')], 'mixed')
        say(rc == 0 and j.get('kind') == 'linux' and j.get('exe') == 'mixed', 'Linux: choosing the Linux build of a mixed folder takes the Linux route', f"rc {rc}, kind {j.get('kind')}, exe {j.get('exe')} {err[-160:] if rc else ''}")
        loose = putb('Loose/lprog', X._elf(etype=3, interp='/lib64/ld-linux-x86-64.so.2', needed=['libfoo.so.1'], pie=True)); putb('Loose/libfoo.so.1', lib)
        rc, j, err = run([loose, os.path.join(T, 'out-loose')])
        say(rc == 0 and j.get('kind') == 'linux' and j.get('package') == 'elf' and j.get('exe') == 'lprog' and j.get('needed') == ['libfoo.so.1']
            and os.path.realpath(j.get('folder', '')) == os.path.realpath(os.path.join(T, 'Loose')) and not os.path.exists(os.path.join(T, 'out-loose')),
            "Linux: a loose program's own folder is its package (its libraries sit beside it), nothing is copied", f"rc {rc}, {j} {err[-160:]}")
        say(linux_sniff(os.path.join(T, 'pe/wgame.exe')) == '' and linux_sniff(deb) == 'package' and linux_sniff(tg) == 'tar' and linux_sniff(loose) == 'package',
            'Linux: sniffing reads the kind from the first bytes (a Windows program is not Linux)', 'pe, deb, tar.gz, ELF')
        # the app's name (title): never a folder a build tool made
        mk('Build/JengaGame.exe', size=1 * MB, info={'ProductName': "Kuppi's Jenga Game", 'FileDescription': 'JengaGame'})
        say(title(os.path.join(T, 'Build'), 'JengaGame.exe', os.path.join(T, 'Build')) == "Kuppi's Jenga Game", "title: a Unity build in 'Build' is named by its ProductName", title(os.path.join(T, 'Build'), 'JengaGame.exe', os.path.join(T, 'Build')))
        mk('Build2/Game.exe', size=1 * MB, info={'ProductName': 'Unity Player'})
        os.makedirs(os.path.join(T, 'Build2/Game_Data'), exist_ok=True)
        with open(os.path.join(T, 'Build2/Game_Data/app.info'), 'w') as h: h.write("Kuppi\nKuppi's Jenga Game")
        r = title(os.path.join(T, 'Build2'), 'Game.exe', os.path.join(T, 'Build2'))
        say(r == "Kuppi's Jenga Game", "title: a generic ProductName and exe name fall to Unity's app.info product", r)
        mk('Tools/bin/x64/Release/quill.exe', size=1 * MB)
        r = title(os.path.join(T, 'Tools'), 'bin/x64/Release/quill.exe', os.path.join(T, 'Tools'))
        say(r == 'quill', 'title: no version info: the program name, not bin/x64/Release', r)
        mk('Inno/Compil32.exe', size=1 * MB, info={'ProductName': 'Inno Setup', 'FileDescription': 'Inno Setup Compiler'})
        mk('Inno/ISCC.exe', size=1 * MB, info={'ProductName': 'Inno Setup', 'FileDescription': 'Inno Setup Command-Line Compiler'})
        a = title(os.path.join(T, 'Inno'), 'Compil32.exe', os.path.join(T, 'Inno/Compil32.exe'), bare=True); b = title(os.path.join(T, 'Inno'), 'ISCC.exe', os.path.join(T, 'Inno/ISCC.exe'), bare=True)
        say(a != b and a == 'Inno Setup Compiler', 'title: two programs of one product dropped one by one stay two apps', f'{a} / {b}')
        mk('MyGame/Win64/game.exe', size=1 * MB, info={'ProductName': 'Game', 'FileDescription': 'game.exe'})
        r = title(os.path.join(T, 'MyGame'), 'Win64/game.exe', os.path.join(T, 'MyGame'))
        say(r == 'MyGame', 'title: generic everywhere inside: the folder the user dropped', r)
        mk('Plain/Greenshot.exe', size=1 * MB, info={'ProductName': 'Greenshot®', 'FileDescription': 'Greenshot'})
        r = title(os.path.join(T, 'Plain'), 'Greenshot.exe', os.path.join(T, 'setup.exe'))
        say(r == 'Greenshot', 'title: a trademark sign is dropped from the name', r)
    finally: shutil.rmtree(T, ignore_errors=True)
    print(f"{'FAILED ' + str(len(bad)) if bad else 'all passed'}")
    return 1 if bad else 0
if sys.argv[1:2] == ['--selftest']: sys.exit(selftest())
if sys.argv[1:2] == ['--list']:   # the app's candidate list, before converting: a folder only, nothing is unpacked
    R = rank(sys.argv[2]) if os.path.isdir(sys.argv[2]) else []
    lx = linux(sys.argv[2], None, '', need=False) if not R and os.path.isdir(sys.argv[2]) else None
    if lx: print(json.dumps(dict(kind='linux', candidates=lx['candidates'], plausible=len(lx['candidates'])))); sys.exit(0)
    # the program a conversion with no choice would use leads the list: the app's first row means "DAISY's pick" and
    # sends no choice, and a helper-word program ranked first by score (tier 0) was listed there and never converted
    e0 = exes(sys.argv[2])
    print(json.dumps(dict(candidates=listed(sys.argv[2], R, top=e0[0][1] if e0 else None), plausible=sum(c['tier'] == 2 for c in R)))); sys.exit(0)
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'pe2mac'))
if sys.argv[1:2] == ['--packer-stop']:   # <folder> <exe>: why the program (or a library beside it) cannot be converted
    # packed by a tool DAISY cannot unpack statically, or copy-protected (pe2mac/packers.py); runs after the UPX step,
    # so a UPX file still packed here is one upx -d could not unpack. Prints nothing when nothing blocks it.
    import packers
    ex = sys.argv[3] if os.path.isabs(sys.argv[3]) else os.path.join(sys.argv[2], sys.argv[3])
    if not os.path.isfile(ex): sys.exit(0)   # a name in another case: the rewrite finds it and says so itself
    d = os.path.dirname(ex); fs = [ex] + sorted(os.path.join(d, n) for n in os.listdir(d) if n.lower().endswith('.dll')) if os.path.isdir(d) else [ex]
    for x in fs:
        r = packers.identify(x)
        if any(k == 'unpack' for k, _, _ in r):
            print(f'{os.path.basename(x)} is still packed with UPX: upx -d could not unpack it (see upx.log)'); sys.exit(0)
        m = packers.stop_message(x)
        if m: print(m); sys.exit(0)
    sys.exit(0)
if sys.argv[1:2] == ['--packed']:   # the programs and libraries UPX packed (convert.sh unpacks them in a clone with upx -d)
    import packers
    for t, _, fs in os.walk(sys.argv[2]):
        for n in fs:
            x = os.path.join(t, n)
            if n.lower().endswith(('.exe', '.dll')) and pe(x):
                sec = sections(x)
                try:
                    with open(x, 'rb') as h: hd = h.read(4096)
                except OSError: hd = b''
                if 'upx0' in sec or 'upx1' in sec or b'UPX!' in hd or any(k == 'unpack' for k, _, _ in packers.identify(x)):
                    print(os.path.relpath(x, sys.argv[2]))
    sys.exit(0)
if sys.argv[1:2] == ['--title']:   # <folder> <exe> <what was dropped> <1 if a bare program>: the app's name
    print(title(sys.argv[2], sys.argv[3], sys.argv[4] if len(sys.argv) > 4 else '', sys.argv[5:6] == ['1'])); sys.exit(0)
if sys.argv[1:2] == ['--check-exe']: print(chosen(sys.argv[2], sys.argv[3])); sys.exit(0)
src, out = sys.argv[1], sys.argv[2]
def java_main(j):
    try:
        with zipfile.ZipFile(j) as z: return b'Main-Class:' in z.read('META-INF/MANIFEST.MF')
    except (KeyError, zipfile.BadZipFile, OSError): return False
# a Java program dropped as its jar, or a folder whose only programs are jars: compiled ahead of time (java2mac.py)
_jf = os.path.dirname(os.path.abspath(src)) if src.lower().endswith('.jar') else src if os.path.isdir(src) else None
if _jf and not (os.path.isdir(src) and exes(src)):
    _jars = [os.path.abspath(src)] if src.lower().endswith('.jar') else sorted(
        (os.path.join(src, x) for x in os.listdir(src) if x.lower().endswith('.jar')), key=lambda x: -os.path.getsize(x))
    _jars = [x for x in _jars if java_main(x)]
    if _jars and not any(is_elf(os.path.join(t, f)) for t, _, fs in os.walk(_jf) for f in fs if 'jre' not in t and 'jdk' not in t):
        print(json.dumps(dict(kind='java', package='jar', folder=_jf, jar=os.path.relpath(_jars[0], _jf), top=_jf,
                              title=os.path.basename(_jars[0])[:-4], candidates=[dict(exe=os.path.relpath(x, _jf), score=0, why='a jar with a Main-Class') for x in _jars])))
        sys.exit(0)
lsniff = linux_sniff(src)
if lsniff == 'package': print(json.dumps(linux(src, out, lsniff))); sys.exit(0)
pick = None; lres = None
if os.path.isdir(src): out = src
else:
    if lsniff == 'tar':
        # a tarball, for either route, through Python's reader (elf2mac.unpack): every member, links kept inside the
        # folder. 7-Zip opens only the outer layer of a .tar.gz/.tar.xz (it leaves the .tar), so a tarball of a Windows
        # game found no program; tar(1) is the fallback when Python cannot read it (zstd before Python 3.14).
        X = _elf2mac()
        try: lres = X.unpack(src, out) if X else None
        except (SystemExit, Exception) as x:   # any reader failure: the reason is printed and the general tools get their turn
            print(f'intake: {x}; unpacking with the general tools', file=sys.stderr); shutil.rmtree(out, ignore_errors=True)
    unpack_err = ''
    try:
        if lres is None: unpack(src, out)
    except SystemExit as x: unpack_err = str(x)
    # an installer that could not be unpacked (InstallShield, Wise, an Inno version the reader lacks) is not the game:
    # it was converted as one. Its name, Inno's marker or an installer's own text says what it is.
    def installer(x):
        try:
            with open(x, 'rb') as h: head = h.read(8 << 20)
        except OSError: return False
        return bool(re.search(r'setup|install', os.path.basename(x), re.I)) or inno_head(x) or any(
            m in head for m in (b'Nullsoft', b'NullsoftInst', b'InstallShield', b'Wise Installation', b'WixBundle', b'.wixburn', b'Setup Factory', b'Clickteam'))
    # an installer no reader unpacks (InstallShield, Wise, Setup Factory) is converted like any program: the Mac build
    # of the installer installs the game, and the installed folder is then converted (DAISY-1.3 "installer stage")
    if not exes(out) and pe(src) and installer(src):
        print(f'intake: {os.path.basename(src)} is an installer no reader unpacks' + (f' ({unpack_err})' if unpack_err else '')
              + ': converting the installer itself', file=sys.stderr)
    if not exes(out) and pe(src):   # a game's own program dropped by itself (not an installer or archive): its folder is the game
        f0 = os.path.dirname(os.path.abspath(src)); home = os.path.expanduser('~')
        if f0 in ('/', home) or f0 in [os.path.join(home, x) for x in ('Downloads', 'Desktop', 'Documents')]:
            sys.exit("drop the game's whole folder, not only its program")
        out, pick = f0, os.path.abspath(src)
R = rank(out); e = [(c['score'], c['g'], c['b']) for c in R if c['tier']]
if pick: e = [x for x in e if x[1] == pick] or [(0, pick, pe(pick))]
dx = os.environ.get('DAISY_EXE', '').strip()
# no Windows program: a tarball, archive or folder of Linux programs? (a chosen Windows program keeps the Windows route)
# A Linux program the user chose goes the Linux route even beside Windows builds of the same game (it went down the
# Windows route and stopped on bits=None)
dx_elf = bool(dx) and is_elf(dx if os.path.isabs(dx) else os.path.join(out, dx))
if dx_elf or (not e and not pick and not dx):
    lx = linux(src, out, lsniff, need=False, res=lres)
    if lx: print(json.dumps(lx)); sys.exit(0)
if os.environ.get('DAISY_EXE', '').strip():   # the user chose the program (DAISY.app's list or its Choose button)
    g0 = chosen(out, os.environ['DAISY_EXE'].strip()); e = [(0, g0, pe(g0))]
    print(f'intake: converting the chosen program {os.path.relpath(g0, out)}', file=sys.stderr)
if not e: sys.exit('no Windows program found')
# a Java program in a Windows wrapper (launch4j, JSmooth, exe4j: an .exe stub with the jar appended): the jar is the
# program, compiled ahead of time like any Java program (java2mac.py); the stub only starts a Windows Java runtime
def wrapped_jar(x):
    try:
        if not zipfile.is_zipfile(x): return False
        with zipfile.ZipFile(x) as z: return b'Main-Class:' in z.read('META-INF/MANIFEST.MF')
    except (KeyError, zipfile.BadZipFile, OSError): return False
if e and wrapped_jar(e[0][1]):
    _g = e[0][1]; _f = os.path.dirname(_g)
    print(json.dumps(dict(kind='java', package='exe-wrapper', folder=_f, jar=os.path.basename(_g), top=_f,
                          title=os.path.basename(_g)[:-4], candidates=[dict(exe=os.path.basename(_g), score=0, why='a Java program in a Windows wrapper')])))
    sys.exit(0)
if '.bind' in sections(e[0][1]): sys.exit("the game's program is locked by Steam's DRM (SteamStub), which DAISY cannot rewrite")
_, g, b = e[0]; f = os.path.dirname(g); top = f; eng = ''
def clr(x):   # a .NET assembly: its PE has a CLR runtime header (data directory 14)
    try:
        with open(x, 'rb') as h: d = h.read(4096)
        o = struct.unpack_from('<I', d, 0x3c)[0] + 24; dd = o + (112 if struct.unpack_from('<H', d, o)[0] == 0x20b else 96)
        return struct.unpack_from('<I', d, dd + 14 * 8)[0] != 0
    except Exception: return False
# .NET programs are compiled ahead of time from their IL into a Mac program (daisynet.py: NativeAOT, no JIT at run time).
# Only a program that is IL throughout: a mixed-mode C++/CLI exe (Unreal 3's Moonbase Alpha) is native code with a
# little IL beside it and goes the native route like any program.
def netbundle(x):   # a single-file .NET app: the apphost carries the bundle marker (SHA-256 of ".net core bundle")
    try:
        with open(x, 'rb') as h: return bytes.fromhex('8b1202b96a612038727b930214d7a03213f5b9e6efae3318ee3b2dce24b36aae') in h.read(256 << 20)
    except Exception: return False
def ilonly(x):      # COMIMAGE_FLAGS_ILONLY or IL_LIBRARY (ReadyToRun) in the CLR header
    try:
        with open(x, 'rb') as h: d = h.read()
        o = struct.unpack_from('<I', d, 0x3c)[0] + 24; pe = o - 24
        rva = struct.unpack_from('<I', d, o + (112 if struct.unpack_from('<H', d, o)[0] == 0x20b else 96) + 14 * 8)[0]
        so = o + struct.unpack_from('<H', d, pe + 20)[0]
        for i in range(struct.unpack_from('<H', d, pe + 6)[0]):
            vs, va, rs, ro = struct.unpack_from('<IIII', d, so + 40 * i + 8)
            if rva and va <= rva < va + max(vs, rs): return bool(struct.unpack_from('<I', d, rva - va + ro + 16)[0] & 5)
    except Exception: pass
    return False
managed, asm = '', ''
if clr(g):
    if ilonly(g): managed, asm = 'net', os.path.basename(g)
elif clr(os.path.splitext(g)[0] + '.dll'):   # .NET Core 3-9: a native launcher (apphost) beside the program's IL
    managed, asm = 'net', os.path.basename(os.path.splitext(g)[0] + '.dll')
elif netbundle(g): managed, asm = 'bundle', os.path.basename(g)   # .NET 5-9 single file: daisynet unpacks it
# A Unity Mono game (MonoBleedingEdge) is a native program like any other here: convert.sh compiles its C# ahead of
# time first (tools/unity_aot.sh) and hands the images to daisy64 (--unity-aot)
# A 32-bit program its own launcher script starts from a sub-folder (AssaultCube's assaultcube.bat at the top runs
# "bin_win32\\ac_client.exe"): the game runs from the script's folder and reads its data from there ("could not find
# core textures ... run AssaultCube from the parent of the bin directory"). That folder becomes the game's, so its
# data comes along and is the working folder; build.py finds the program below it by name.
if b == 32:
    for bat in sorted(glob.glob(glob.escape(out) + '/*.bat') + glob.glob(glob.escape(out) + '/*.cmd') + glob.glob(glob.escape(out) + '/*/*.bat') + glob.glob(glob.escape(out) + '/*/*.cmd')):
        r0 = os.path.dirname(bat); rel = os.path.relpath(g, r0)
        if rel.startswith('..') or os.sep not in rel: continue
        try: txt = open(bat, 'rb').read(65536).decode('latin-1').lower().replace('/', '\\')
        except OSError: continue
        if rel.lower().replace(os.sep, '\\') in txt: f = top = r0; break
if f.replace('\\', '/').endswith('Binaries/Win64'): top = os.path.dirname(os.path.dirname(os.path.dirname(f))); eng = 'Unreal'
elif os.path.exists(f + '/UnityPlayer.dll'): eng = 'Unity IL2CPP' if os.path.exists(f + '/GameAssembly.dll') else 'Unity Mono'
# DirectX helper libraries (D3DX, D3DCompiler, XInput, X3DAudio, XAudio2, XACT) are not part of Windows: a game's
# installer carries Microsoft's redistributable cabinets and runs DXSETUP, which DAISY skips. A library the program
# imports that is missing beside it is taken out of the game's own cabinet for its CPU (TrackMania Nations Forever:
# d3dx9_30.dll from Apr2006_d3dx9_30_x86.cab; without it its shaders and textures never loaded), and is then
# rewritten like any library the game ships.
def pe_imports(x):
    try:
        with open(x, 'rb') as h: d = h.read()
        pe = struct.unpack_from('<I', d, 0x3c)[0]; o = pe + 24; is64 = struct.unpack_from('<H', d, o)[0] == 0x20b
        rva = struct.unpack_from('<I', d, o + (112 if is64 else 96) + 8)[0]
        n = struct.unpack_from('<H', d, pe + 6)[0]; so = o + struct.unpack_from('<H', d, pe + 20)[0]
        secs = [struct.unpack_from('<IIII', d, so + 40 * i + 8) for i in range(n)]
        def off(r): return next((r - va + ro for vs, va, rs, ro in secs if va <= r < va + max(vs, rs)), None)
        out, p = [], off(rva)
        while p is not None and p + 20 <= len(d):
            nm = struct.unpack_from('<I', d, p + 12)[0]
            if not nm or off(nm) is None: break
            out.append(d[off(nm):d.index(b'\0', off(nm))].decode('latin-1').lower()); p += 20
        return out
    except Exception: return []
DXRE = re.compile(r'(d3dx9_\d+|d3dx10_\d+|d3dx11_\d+|d3dcompiler_\d+|xinput1_\d|x3daudio1_\d|xaudio2_\d|xactengine\d_\d)\.dll$')
have = {x.lower() for x in os.listdir(f)}
want = {d for x in [g] + glob.glob(glob.escape(f) + '/*.dll') for d in pe_imports(x) if DXRE.match(d) and d not in have}
if want and shutil.which('7zz'):
    cpu = 'x86' if b == 32 else 'x64'
    cabs = [c for c in glob.glob(glob.escape(out) + '/**/*.cab', recursive=True) if c.lower().endswith('_' + cpu + '.cab')]
    for d in sorted(want):
        for c in cabs:
            if d[:-4] in os.path.basename(c).lower() and subprocess.run(['7zz', 'e', '-y', '-ssc-', '-o' + f, c, d], capture_output=True).returncode == 0 \
                    and os.path.exists(os.path.join(f, d)):
                print(f'intake: {d} taken from the game\'s {os.path.basename(c)}', file=sys.stderr); break
print(json.dumps(dict(folder=f, exe=os.path.basename(g), bits=b, top=top, engine=eng or ('.NET' if managed else ''), managed=managed, asm=asm, anticheat=anticheat.found(top), offline=bool(anticheat.found(top)), args=winargs(LAUNCH_ARGS.get(g, '')), candidates=listed(out, R, g))))
