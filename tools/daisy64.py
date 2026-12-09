#!/usr/bin/env python3
"""daisy64.py <program folder> <exe> <app name> [--skip dll,...] [--shaders dir] [--fresh file] [--unity-aot dir]: inspect, rewrite and bundle a 64-bit Windows program.
Modules are prepared here; the Mac code is compiled on this Mac (DAISY_HOST=local, the default) or on the test Mac named in DAISY_HOST.
DAISY_DATA: the folder of the developer's own build data (system DLLs, shader tools); the app passes each path itself."""
import sys; sys.dont_write_bytecode = True   # no .pyc cache: it records the folder the tools ran from
import sys, os, subprocess, shutil
H = os.path.dirname(os.path.dirname(os.path.abspath(__file__))); sys.path.insert(0, H + '/pe2mac'); import pe64
folder, exe, name = sys.argv[1:4]; opt = lambda k, d='': sys.argv[sys.argv.index(k) + 1] if k in sys.argv else d
# --arch x86_64 (the default): the program's code is kept byte for byte and runs in place (Rosetta on Apple silicon).
# --arch arm64: the code is lifted to arm64 (pe2mac/lift_a64.py), the runtime gets arm64 entry points made by
# tools/a64thunks.py, and each image is mapped at its base when the app starts (w64/a64glue.c). See docs/ARM64.md.
ARCH = opt('--arch', os.environ.get('DAISY_ARCH64', 'x86_64'))
if ARCH not in ('x86_64', 'arm64', 'universal'): raise SystemExit(f'daisy64: --arch {ARCH}: x86_64, arm64 or universal')
# --jit (W64_JIT) used to give a program writable, executable memory so its engine (Unity with Mono) could make machine code
# while it runs. That is translation at run time, which DAISY does not do: such a program is refused by name here, and its
# managed code takes the ahead-of-time route (docs/MANAGED.md) instead.
if '--jit' in sys.argv: raise SystemExit('daisy64: refused: this program needs a run-time code generator (its engine writes machine code while it runs), which DAISY does not ship')
if ARCH == 'universal':
    # both builds into the same output folder (the program's files are copied once; the second copy has nothing
    # new), each one's binary kept aside, then one binary with both: Apple silicon runs the arm64 half, Intel the other
    if os.environ.get('DAISY_HOST', 'local') != 'local': raise SystemExit('daisy64: --arch universal builds on this Mac only (DAISY_HOST=local)')
    L = os.path.abspath(os.environ.get('DAISY_OUT') or f'{H}/build/run/app_{name}')
    args = list(sys.argv[1:]); i = args.index('--arch') if '--arch' in args else None
    if i is not None: del args[i:i + 2]
    for a in ('x86_64', 'arm64'):
        r = subprocess.run([sys.executable, '-I', '-B', '-B', os.path.abspath(__file__)] + args + ['--arch', a], env=dict(os.environ, DAISY_OUT=L))
        if r.returncode: sys.exit(f'daisy64: the {a} half failed')
        os.replace(f'{L}/bin', f'{L}/bin.{a}')
    r = subprocess.run(['lipo', '-create', '-output', f'{L}/bin', f'{L}/bin.x86_64', f'{L}/bin.arm64'], capture_output=True, text=True)
    if r.returncode: sys.exit('daisy64: lipo: ' + r.stderr.strip())
    exe_in_app = f'{L}/{name}.app/Contents/MacOS/{name}'
    shutil.copy(f'{L}/bin', exe_in_app)
    subprocess.run(['codesign', '-s', '-', '-f', f'{L}/{name}.app'], capture_output=True)
    for a in ('x86_64', 'arm64'): os.remove(f'{L}/bin.{a}')
    print('universal:', subprocess.run(['lipo', '-archs', exe_in_app], capture_output=True, text=True).stdout.strip())
    sys.exit(0)
if ARCH == 'arm64' and os.environ.get('DAISY_HOST', 'local') != 'local': raise SystemExit('daisy64: --arch arm64 builds on this Mac only (DAISY_HOST=local)')
skip = set(filter(None, opt('--skip').lower().split(','))); B = f'{H}/build/app_{name}'; shutil.rmtree(B, ignore_errors=True); os.makedirs(B + '/src')
# --unity-aot <dir>: a Unity Mono game on the ahead-of-time route (docs/UNITY.md); <dir> is tools/unity_aot.sh's
# output (runtime/ = the Mac build of Unity's Mono fork, JIT compiled out; managed/ = an image per assembly). The
# engine's Windows Mono runtime is not rewritten: w64/loader.c answers its LoadLibrary with the bridge
# (tools/unity_gen.py), and the IL assemblies are not native code at all.
UNITY = opt('--unity-aot')
if UNITY:
    sys.path.insert(0, H + '/tools'); import unity as _unity
    _u = _unity.detect(folder)
    if _u.get('route') != 'aot': raise SystemExit(f'daisy64: --unity-aot: {_u.get("why")}')
    if os.environ.get('DAISY_HOST', 'local') != 'local': raise SystemExit('daisy64: --unity-aot builds on this Mac only (DAISY_HOST=local)')
    if not (os.path.isdir(UNITY + '/runtime') and os.path.isdir(UNITY + '/managed')): raise SystemExit(f'daisy64: --unity-aot {UNITY}: no runtime/ and managed/ (run tools/unity_aot.sh first)')
    # libmono*-2.0.dylib, or libmono.0.dylib for the legacy runtime (Mono 2.6, Unity 5 to 2018 with .NET 3.5)
    _rtlib = [f for f in os.listdir(UNITY + '/runtime') if f.startswith('libmono') and f.endswith(('-2.0.dylib', '.0.dylib'))]
    if not _rtlib: raise SystemExit(f'daisy64: --unity-aot: no libmono*-2.0.dylib or libmono.0.dylib in {UNITY}/runtime')
    _ar = subprocess.run(['lipo', '-archs', f'{UNITY}/runtime/{_rtlib[0]}'], capture_output=True, text=True).stdout.split()
    if ARCH not in _ar: raise SystemExit(f'daisy64: --unity-aot: the runtime has {_ar or "no readable"} code, not {ARCH}')
    skip |= {'mono-2.0-bdwgc.dll', 'mono-2.0-sgen.dll', 'mono.dll', 'monoposixhelper.dll'} | {f.lower() for f in os.listdir(os.path.join(folder, _u['managed']))}
    if '--plugins' not in sys.argv: sys.argv.append('--plugins')   # the game's native plug-ins live in X_Data/Plugins/<cpu>/
DATA = os.environ.get('DAISY_DATA') or os.path.join(os.path.dirname(H), 'pe2mac-data')
SYS = os.environ.get('DAISY_SYS') or os.path.join(DATA, 'z64/sys'); NATIVE = ('api-ms-', 'ext-ms-', 'ucrtbase', 'msvcrt.', 'dbghelp', 'd3dcompiler', 'xinput', 'libgcc_s_seh-1.dll_')
files = {f.lower(): os.path.join(SYS, f) for f in os.listdir(SYS)}; files.update({f.lower(): os.path.join(folder, f) for f in os.listdir(folder)}); order, seen = [], set()
# run-time code generators (tools/codegen.py, docs/CODEGEN.md): LuaJIT 2.1 swapped for the Mac build with its JIT compiled
# out (its DLL is not built; tools/luajit_bridge.c answers it), CEF named with its version, any other generator named
# here and stopped by name if it asks for executable memory while running (w64/codegen.c)
sys.path.insert(0, H + '/tools'); import codegen as _codegen
_cg = _codegen.decide(folder) if os.environ.get('DAISY_LUAJIT', 'swap') != 'off' else dict(luajit=None, cef=None, generic=[])
_lj = _cg.get('luajit') if (_cg.get('luajit') or {}).get('route') == 'swap' and os.environ.get('DAISY_LUAJIT', 'swap') == 'swap' else None
if _cg.get('luajit'): print(f'LuaJIT {_cg["luajit"].get("version") or "?"} ({_cg["luajit"]["dll"]}): {_cg["luajit"]["route"]} - {_cg["luajit"]["why"]}', flush=True)
for _g in _cg.get('generic', []): print(f'run-time code: {_g["module"]}: {_g["generator"]} - {_g["why"]}', flush=True)
if _cg.get('cef'): print(f'Chromium: {_cg["cef"]["module"]}: {_cg["cef"]["why"]}', flush=True)
if _lj: skip.add(_lj['dll'].lower())
# CEF: the Mac's Chromium Embedded Framework of the same major version when one is pinned (tools/cefgen.py, tools/cef.pin):
# libcef.dll and chrome_elf.dll are answered by the generated bridge and every library that links them is built as
# usual; otherwise (no pin for the major, a universal build, DAISY_CEF=off, the download refused) the name-and-leave-out
# route below, with its reason
_cefb = None
if _cg.get('cef') and os.environ.get('DAISY_CEF', 'bridge') == 'bridge':
    import cefgen as _cefgen
    _cv = (_cg['cef'].get('version') or {})
    try:
        if not _cv.get('major'): raise SystemExit('its version was not read from libcef.dll')
        if ARCH not in ('arm64', 'x86_64'): raise SystemExit(f'--arch {ARCH}: the CEF framework is one architecture per build')
        _cefgen.pinned(_cv['major'])
        _cefb = dict(major=_cv['major'], dist=_cefgen.fetch(_cv['major'], ARCH))
        print(f'Chromium: bridged to the Mac CEF {_cefgen.pinned(_cv["major"])[ARCH]["version"]} (the program\'s: {_cv.get("cef")})', flush=True)
    except SystemExit as _e: print(f'Chromium: not bridged ({_e}); left out by name', flush=True)
# Chromium (CEF: libcef.dll with its chrome_elf.dll) makes its JavaScript code while it runs, which DAISY cannot do, and
# chrome_elf's DllMain reads Windows internals (the registry through ntdll) as soon as it is loaded: OBS stopped there,
# before its own window. It is left out together with every library that links to it (OBS's browser source plug-in);
# OBS loads its plug-ins by name and starts without one that is absent, so it runs with no browser source.
CEF = ('libcef.dll', 'chrome_elf.dll')
# Chromium itself is not copied into the app (over 200 MB that cannot run); a library that links it keeps its file and
# opens as an empty stand-in (w64/loader.c standin): OBS 32 requires its browser plug-in to open, and starts without it
# when its start function answers 0
cef_out = []
def _uses_cef(f):
    try: return any(d in CEF for d, _ in pe64.PE64(files[f]).imports())
    except Exception: return False
def visit(f):
    if f in seen: return
    seen.add(f)
    if _cefb and f in CEF:   # answered by the CEF bridge: not built, not copied; its users are built
        skip.add(f); cef_out.append(os.path.basename(files[f])); return
    if not _cefb and (f in CEF or (f != exe.lower() and _uses_cef(f))):
        skip.add(f); cef_out.append(os.path.basename(files[f])); print('not built (Chromium, whose code is made while it runs): ' + f + ' - the program runs without it', flush=True); return
    for d in sorted({d for d, _ in pe64.PE64(files[f]).imports()}):
        if d in files and d not in skip and not d.startswith(NATIVE): visit(d)
    if any('__CxxFrameHandler' in (n if isinstance(n, (list, tuple)) else [n]) for d, n in pe64.PE64(files[f]).imports()) and 'vcruntime140.dll' in files: visit('vcruntime140.dll')
    order.append(f)
    b = open(files[f], 'rb').read().lower()   # libraries loaded by name while running are built in too
    for x in sorted(os.listdir(folder)):
        x = x.lower()
        if x.endswith('.dll') and x not in skip and not x.startswith(NATIVE) and (x.encode() in b or x.encode('utf-16le') in b):
            try:
                # a 32-bit library named by a 64-bit program is one it hands to something else (WinMerge's and 7-Zip's
                # 32-bit Explorer extensions); a 64-bit process cannot load it
                if pe64.PE64(files[x]).is64: visit(x)
                else: print('not built (32-bit, a 64-bit program cannot load it):', x)
            except Exception as e: print('not built', x, e)
import re as _re
sys.path.insert(0, H + '/tools'); from anticheat import AC, found as _found   # left out, and the app gets no network (single player only)
_atop = opt('--top') or folder; _atop = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(_atop)))) if os.path.abspath(_atop).endswith('Binaries/Win64') else _atop
_ac = _found(_atop); skip |= {f for f in files if AC.search(f)}; offline = '--offline' in sys.argv or bool(_ac)
if _ac: print('anti-cheat left out:', ', '.join(_ac[:6]), '- built for single player, network off')
plug = []   # add-in libraries below the program's folder are built in too
for d, _, fs in os.walk((opt('--top') or folder) if '--plugins' in sys.argv else folder):
    for f in fs:
        if not _re.match(r'^[A-Za-z0-9._+ -]+$', f) or AC.search(f) or AC.search(d): continue
        if f.lower().endswith('.pyd') or (d.rstrip('/') != folder.rstrip('/') and f.lower().endswith('.dll') and '--plugins' in sys.argv): files.setdefault(f.lower(), os.path.join(d, f)); plug.append(f.lower())
for f in sorted(plug):
    try:
        if pe64.PE64(files[f]).is64 and f not in skip: visit(f)
    except Exception as e: print('not built', f, e)
if _lj:   # the game's Lua C modules (DLLs that link its LuaJIT): built too, require() loads them through the bridge
    for f in sorted(files):
        if f.endswith('.dll') and f not in skip and f not in seen and os.path.dirname(files[f]) != SYS.rstrip('/'):
            try:
                if pe64.PE64(files[f]).is64 and any(d == _lj['dll'].lower() for d, _ in pe64.PE64(files[f]).imports()): visit(f)
            except Exception as e: print('not built', f, e)
order = [f for f in order if f != exe.lower()]; seen.discard(exe.lower()); visit(exe.lower()); order.remove(exe.lower()); order.append(exe.lower()); regs = []
# where the libraries go, one after another. On Apple silicon the system's shared library cache sits around
# 0x180000000-0xac0000000 and the range 64 GB-448 GB is reserved by the system (an mmap hint there is moved), so an
# arm64 build puts them at 1 TB, which is free; x86-64 keeps 8 GB.
base = 0x200000000 if ARCH == 'x86_64' else 0x10000000000
# compiles at once: one per core, but no more than one per 2 GB of memory - a big lifted file takes about 1 GB to
# compile, and one per core on a 16 GB Mac with 10 cores would swap
JOBS = int(os.environ.get('DAISY_JOBS') or 0) or max(1, min(os.cpu_count() or 4, os.sysconf('SC_PHYS_PAGES') * os.sysconf('SC_PAGE_SIZE') // (2 << 30)))
def progress(stage, done, total): print('@P %s %.4f' % (stage, min(1.0, done / total) if total else 1.0), flush=True)   # read by app/convert.sh for the progress bar
_tot = sum(os.path.getsize(files[f]) for f in order); _done = 0
def a64_module(path, pfx, b):
    """lift one module to C for arm64, and write its relocated image and its w64_mod (the runtime maps the image at
    its base at start-up; the x86-64 build links it there instead)"""
    sys.path.insert(0, H); from pe2mac import lift_a64
    pe, rw, lf, _ = lift_a64.lift(path, pfx + 'a', f'{B}/src/{pfx}_a64', b)
    bad = sum(len(v) for v in lf.unimpl.values())
    print(f'{os.path.basename(path)}: base {pe.base:#x}, lifted {lf.stats["instructions"]} instructions in {lf.stats["blocks"]} blocks' + (f', {bad} not lifted: ' + ', '.join(f'{k} x{len(v)}' for k, v in sorted(lf.unimpl.items(), key=lambda kv: -len(kv[1]))[:8]) if bad else ''))
    open(f'{B}/src/{pfx}.img', 'wb').write(bytes(pe.img[:pe.size]))
    nm = os.path.basename(path).lower().encode('utf-8', 'surrogateescape') + b'\0'
    with open(f'{B}/src/{pfx}.s', 'w') as f:
        f.write(f'.section __DATA,__a64img\n.p2align 14\n.globl _{pfx}_img\n_{pfx}_img:\n.incbin "{pfx}.img"\n'
                f'.section __DATA,__data\n.p2align 3\n_{pfx}_slot:\n.quad 0\n'
                f'.section __DATA,__const\n.p2align 3\n.globl _{pfx}_mod\n_{pfx}_mod:\n.quad {pe.base:#x}, {pe.size:#x}, {pe.entry:#x}\n.quad _{pfx}_slot\n')
        f.write('.byte %s\n' % ', '.join(str(c) for c in nm))
    open(f'{B}/src/{pfx}.flags', 'w').write('\n')
# what the program cannot start without: its own imports, followed through. A library outside that (a plug-in, or one
# loaded by name) that cannot be rewritten is left out with its reason, and the program runs without it (OBS ships
# Chromium, whose code is made while it runs)
_req = set()
def _need(f):
    if f in _req: return
    _req.add(f)
    for d, _ in pe64.PE64(files[f]).imports():
        if d in files and d not in skip and not d.startswith(NATIVE): _need(d)
_need(exe.lower())
late = []
for i, f in enumerate(order):
  try:
    pfx = 'm%d' % i; b = None; pe64.inspect(files[f]); p = pe64.PE64(files[f])
    # on arm64 the program itself moves up like a library when its addresses fall in a range Apple silicon reserves
    # in every process: below 4 GB, the shared library cache (0x180000000-0xac0000000: 0x180000000 is the default
    # base of every 64-bit Windows DLL, so a plug-in DLL as the program could not be mapped) and 64 GB-448 GB
    def _reserved(b0, sz): return b0 < 0x100000000 or (b0 + sz > 0x180000000 and b0 < 0xac0000000) or (b0 + sz > 0x1000000000 and b0 < 0x7000000000)
    if f != exe.lower() or (ARCH == 'arm64' and _reserved(p.base, p.size)): b = base; base += (p.size + 0x2ffffff) & ~0xffffff
    if ARCH == 'arm64': a64_module(files[f], pfx, b); regs.append(pfx); _done += os.path.getsize(files[f]); progress('rewrite', _done, _tot); continue
    lt = len(order) > 200 and f not in _req   # 255 sections at most: past 200 libraries the optional ones become data
    pe64.build(files[f], pfx, f'{B}/src/{pfx}', b, tables_ok=True, one_segment=len(order) > 48, late=lt); regs.append(pfx)
    if lt: late.append(pfx)
    s = open(f'{B}/src/{pfx}.s').read().replace(f'{B}/src/', ''); open(f'{B}/src/{pfx}.s', 'w').write(s)
    _done += os.path.getsize(files[f]); progress('rewrite', _done, _tot)
  except (SystemExit, Exception) as e:
    if f in _req: raise
    if pfx in regs: regs.remove(pfx)
    if pfx in late: late.remove(pfx)
    print(f'not built ({e}): {f} - the program runs without it', flush=True)
open(B + '/src/mods.c', 'w').write('#include "w64/w64.h"\n' + 'const char *const app_standins[] = {' + ''.join('"%s", ' % x for x in cef_out if x.lower() not in CEF) + '0};\n' + ''.join(f'extern const w64_mod {r}_mod;\n' for r in regs) + 'const w64_mod *const app_mods[] = {' + ','.join(f'&{r}_mod' for r in regs) + ',0};\n'
    + ''.join(f'extern const char {r}_lt[];\n' for r in late) + 'const void *const app_late[] = {' + ''.join(f'{r}_lt, ' for r in late) + '0};\n'
    + ('' if ARCH != 'arm64' else 'typedef struct { const w64_mod *m; const void *code; const uint8_t *img; } a64_reg;\n'
       + ''.join(f'extern const char {r}a_mod[]; extern const uint8_t {r}_img[];\n' for r in regs)
       + 'const a64_reg app_a64[] = {' + ''.join(f'{{&{r}_mod, {r}a_mod, {r}_img}}, ' for r in regs) + '{0}};\n'))
_t = opt('--top') or folder; _s = os.path.relpath(folder, _t); _s = '' if _s == '.' else _s
if '--plugin' in sys.argv:   # a VST 2 plug-in DLL: the helper its shim starts (tests/w64/plug_main.c)
    open(B + '/src/exe_main.c', 'w').write(open(H + '/tests/w64/plug_main.c').read())
    os.makedirs(B + '/src/tests/w64', exist_ok=True)   # the VST 3 host the helper uses for a VST 3 plug-in
    shutil.copy(H + '/tests/w64/vst3host.h', B + '/src/tests/w64/vst3host.h')
else:
    # C string literals: a store's launch arguments carry quotes and backslashes (-conf "..\\game.conf")
    _c = lambda v: (v or '').replace('\\', '\\\\').replace('"', '\\"').replace('\n', '\\n')
    open(B + '/src/exe_main.c', 'w').write(('#define EXE_FRESH "%s"\n#define EXE_SUB "%s"\n#define EXE_ARGS "%s"\nint w64_offline = %d;\n' % (_c(opt('--fresh')), _c(_s), _c(opt('--args')), offline)) + open(H + '/tests/w64/exe_main.c').read().replace('../../w64/w64.h', 'w64/w64.h'))
flags = ' '.join(open(f'{B}/src/{r}.flags').read().replace('\n', ' ') for r in regs); open(B + '/src/flags', 'w').write(flags)
shutil.copytree(H + '/w64', B + '/src/w64')
if _cefb:   # the bridge from the pinned CEF's own headers, with the program's imports and its Windows API hash
    shutil.copytree(os.path.join(_cefb['dist'], 'include'), B + '/src/include', dirs_exist_ok=True)
    _imp, _elf, _users = set(), set(), []
    for _f, _p in files.items():
        if not _f.endswith(('.dll', '.exe')) or os.path.dirname(_p) == SYS.rstrip('/'): continue
        try: _ii = pe64.PE64(_p).imports()
        except Exception: continue
        for _d, _n in _ii:
            if _d == 'libcef.dll': _imp.add(_n); _users.append(_p)
            if _d == 'chrome_elf.dll': _elf.add(_n)
    _uh = None
    _hh = os.path.join(_cefb['dist'], 'include', 'cef_api_hash.h')
    if os.path.isfile(_hh):
        import re as _re2
        _m = _re2.search(r'CEF_API_HASH_UNIVERSAL\s+"([0-9a-f]{40})"', open(_hh).read()); _uh = _m.group(1) if _m else None
    _wh = _cefgen.win_hash_from(sorted(set(_users)), _uh)
    _M = _cefgen.model(_cefb['dist']); _od = os.getcwd(); os.chdir(_cefb['dist'])
    try: _csrc, _cstops = _cefgen.gen(_M, sorted(n for n in _imp if isinstance(n, str)), _wh, sorted(n for n in _elf if isinstance(n, str)))
    finally: os.chdir(_od)
    open(B + '/src/w64/cef_bridge_gen.c', 'w').write(_csrc)
    print(f'Chromium bridge: {len(_M["objects"])} types, {len(_M["exports"])} exports; the program\'s API hash {"read" if _wh else "not found (the Mac one is answered)"}'
          + (f'; stop by name if called: {", ".join(_cstops[:8])}' if _cstops else ''), flush=True)
if _lj:   # the LuaJIT bridge, made from this DLL's own exports
    _src, _unk = _codegen.bridge_c(_lj['dll'], _codegen.pe_exports_imports(os.path.join(folder, _lj['module']))[1])
    open(B + '/src/w64/luajit_bridge.c', 'w').write(_src)
    print(f'LuaJIT bridge: {_lj["exports"]} exports' + (f', {len(_unk)} not carried (stop by name if called): ' + ', '.join(_unk[:8]) if _unk else ''), flush=True)
if UNITY:   # the bridge to the Mac runtime and the scripts' thunks, made from this game's own engine and assemblies
    _r = subprocess.run([sys.executable, '-I', '-B', H + '/tools/unity_gen.py', 'all', folder, B + '/src/w64', UNITY + '/managed'], capture_output=True, text=True)
    if _r.returncode: sys.exit('daisy64: unity_gen: ' + (_r.stderr or _r.stdout).strip()[-800:])
    print('unity:', (_r.stdout.strip().splitlines() or ['?'])[-1], flush=True)
if ARCH == 'arm64':
    shutil.copy(H + '/runtime/arm64/x86cpu.h', B + '/src/w64/x86cpu.h')
    for _x in ('seh.s',): os.remove(B + '/src/w64/' + _x)   # x86-64 assembly; w64/a64glue.c does its work
else:
    os.remove(B + '/src/w64/a64glue.c')
skip |= {'steamclient64.dll', 'steamclient.dll'}   # Steam's client is the bridge (w64/steam64.m), never the game's copy
_steam = 'steam_api64.dll' in {f.lower() for f in os.listdir(folder)}
if _steam:   # the bridge's tables are made on this Mac from Valve's own download (tools/steam_sdk.py), never shipped
    _r = subprocess.run([sys.executable, '-I', '-B', '-B', H + '/tools/steam_sdk.py', H], capture_output=True, text=True)
    print('steam bridge:', (_r.stdout.strip() or _r.stderr.strip() or 'FAILED: no answer').splitlines()[-1]); _steam = _r.returncode == 0
    if _steam:
        for _o in ('steam_gen.h', 'steam_structs.h'): shutil.copy(H + '/w64/' + _o, B + '/src/w64/' + _o)
if not _steam: os.remove(B + '/src/w64/steam64.m')   # the bridge only for a Steam game whose tables could be made
shutil.copytree(H + '/m32/shim', B + '/src/m32/shim')   # the plug-in protocol the window layer's plug-in editor uses (w64/plugwin.h)
if opt('--post'): shutil.copy(H + '/tests/d3d11/post.m', B + '/src/post.m')
sh = opt('--shaders'); res = B + '/Resources'; os.makedirs(res)
if sh and any(f.endswith('.dxbc') for f in os.listdir(sh)): subprocess.run([sys.executable, '-I', '-B', H + '/tools/build_dx11lib.py', sh, res], check=True)
d9 = sh and os.path.join(sh, 'd3d9')   # Direct3D 9 shaders the program asked for (recipes) -> their own library
if d9 and os.path.isdir(d9) and any(f.endswith('.recipe') for f in os.listdir(d9)): subprocess.run([sys.executable, '-I', '-B', H + '/tools/build_shaderlib.py', d9, res + '/shaders9.metallib'], check=True)
sc = opt('--sc')   # Direct3D 12: requests saved by a learning run -> converted shaders
if sc and os.path.isdir(sc):
    # a shader that cannot be built is reported and left out; the program still builds and draws everything else
    g = subprocess.run([sys.executable, '-I', '-B', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'gsmerge.py'), sc])
    c = subprocess.run([os.environ.get('DAISY_CONV12', os.path.join(DATA, 'dxilconv/conv12')), sc, sc + '/out'])
    if g.returncode or c.returncode: print(f'shaders: merge rc={g.returncode}, convert rc={c.returncode}; some recorded shaders were not built')
    if os.path.isdir(sc + '/out'): shutil.copytree(sc + '/out', res + '/sc', dirs_exist_ok=True); print('shaders: %d converted' % len([f for f in os.listdir(sc + '/out') if f.endswith('.metallib')]))
host = os.environ.get('DAISY_HOST', 'local'); R = f'pe2mac-run/app_{name}'
script = f'''cd {R} && rm -f bin && clang -arch x86_64 -O1 -g -fdebug-prefix-map=$PWD=. -ffile-prefix-map=$PWD=. -Wl,-oso_prefix,$PWD/ -Wno-everything -Wl,-no_pie -Wl,-no_fixup_chains -Wl,-w -Wl,-no_compact_unwind -Wl,-pagezero_size,0x10000 -Wl,-image_base,0x100000000 -framework Cocoa -framework Metal -framework QuartzCore -framework IOSurface -framework OpenGL -framework AudioToolbox -framework CoreAudio -framework GameController -framework Security -I src -o bin src/*.c $(ls src/*.m 2>/dev/null) $(ls src/m*.s) src/w64/*.c src/w64/*.s src/w64/*.m -Wa,-Isrc $(cat src/flags) 2>&1 | grep -E 'error|Undefined|"_' | head -20
A={name}.app; rm -rf $A; mkdir -p $A/Contents/MacOS $A/Contents/Resources; cp bin $A/Contents/MacOS/{name}; cp -R Resources/* $A/Contents/Resources/ 2>/dev/null
printf '<?xml version="1.0"?><plist version="1.0"><dict><key>CFBundleExecutable</key><string>{name}</string><key>CFBundleIdentifier</key><string>daisy.{name}</string><key>CFBundleName</key><string>{name}</string><key>CFBundlePackageType</key><string>APPL</string><key>NSHighResolutionCapable</key><false/></dict></plist>' > $A/Contents/Info.plist; codesign -s - -f $A 2>/dev/null; ls -la $A/Contents/MacOS | tail -1'''
top = opt('--top') or folder; sub = os.path.relpath(folder, top); sub = '' if sub == '.' else sub
if host == 'local':   # build on this Mac: the app and the program's files go to DAISY_OUT (default build/run/app_<name>)
    L = os.path.abspath(os.environ.get('DAISY_OUT') or f'{H}/build/run/app_{name}'); os.makedirs(L + '/data', exist_ok=True)
    for d in ('src', 'Resources'): shutil.rmtree(f'{L}/{d}', ignore_errors=True)
    subprocess.run(['rsync', '-a', B + '/src', B + '/Resources', L + '/'], check=True)
    import time, concurrent.futures as cf
    def tree_bytes(d):
        n = 0
        for r, _, fs in os.walk(d):
            for f in fs:
                if not f.lower().endswith('.exe'):
                    try: n += os.lstat(os.path.join(r, f)).st_size
                    except OSError: pass
        return n
    tot = tree_bytes(top); cp = subprocess.Popen(['rsync', '-a', '--exclude', '*.exe', *[a for x in cef_out if x.lower() in CEF for a in ('--exclude', x)], top.rstrip('/') + '/', L + '/data/'])
    while cp.poll() is None: progress('data', tree_bytes(L + '/data'), tot); time.sleep(0.5)
    if cp.returncode: sys.exit('could not copy the program files')
    progress('data', 1, 1)
    # compile each source on its own, in parallel, so the progress bar can count them; then link
    os.chdir(L); shutil.rmtree('obj', ignore_errors=True); os.makedirs('obj')
    srcs = sorted([f'src/{f}' for f in os.listdir('src') if f.endswith(('.c', '.m')) or (f.startswith('m') and f.endswith('.s'))] + [f'src/w64/{f}' for f in os.listdir('src/w64') if f.endswith(('.c', '.s', '.m'))])
    # an undeclared function stays an error (-Wno-everything let err(122) link to the C library's err(3), which exits)
    cc = ['clang', '-arch', ARCH, '-O1', '-g', f'-fdebug-prefix-map={L}=.', f'-ffile-prefix-map={L}=.', '-Wno-everything', '-Werror=implicit-function-declaration', '-I', 'src', '-Wa,-Isrc', '-c']
    if ARCH == 'arm64':
        # each runtime source becomes its arm64 entry points plus itself (tools/a64thunks.py); lifted code is compiled too
        def thunks(f):
            o = f.rsplit('.', 1); o = o[0] + '.a64.' + o[1]
            r = subprocess.run([sys.executable, '-I', '-B', H + '/tools/a64thunks.py', f, o, '-I', 'src', '-I', 'src/w64'], capture_output=True, text=True)
            return f, o, r
        with cf.ThreadPoolExecutor(JOBS) as ex:
            gen = list(ex.map(thunks, [f for f in srcs if f.endswith(('.c', '.m')) and not f.endswith('a64glue.c')]))
        if any(r.returncode for _, _, r in gen): print('\n'.join((r.stdout + r.stderr).strip() for _, _, r in gen if r.returncode)); sys.exit('arm64 entry points could not all be made')
        print('arm64 entry points:', sum(int(r.stdout.split()[1]) for _, _, r in gen if r.stdout.split()[1:2] and r.stdout.split()[1].isdigit()))
        srcs = [o for _, o, _ in gen] + [f for f in srcs if f.endswith(('.s', 'a64glue.c'))]
        # lifted code is linked as one run between two markers (w64/a64glue.c in_lifted reads them)
        os.makedirs('src/mark', exist_ok=True)
        open('src/mark/a.c', 'w').write('__attribute__((used, aligned(16))) void a64lift_begin(void) { __asm__ volatile("nop"); }\n')
        open('src/mark/z.c', 'w').write('__attribute__((used, aligned(16))) void a64lift_end(void) { __asm__ volatile("nop"); }\n')
        srcs += ['src/mark/a.c'] + sorted(f'src/{d}/{x}' for d in os.listdir('src') if d.endswith('_a64') for x in os.listdir(f'src/{d}') if x.endswith('.c')) + ['src/mark/z.c']
    def one(f):
        x = ['-O2', '-fno-strict-aliasing', '-I', 'src/w64'] if '_a64/' in f else []
        return subprocess.run(cc + x + [f, '-o', 'obj/' + f.replace('/', '_') + '.o'], capture_output=True, text=True)
    stot = sum(os.path.getsize(f) for f in srcs); sdone = 0; bad = []
    with cf.ThreadPoolExecutor(JOBS) as ex:
        for f, r in zip(srcs, ex.map(one, srcs)):
            sdone += os.path.getsize(f); progress('compile', sdone, stot)
            if r.returncode: bad += [l for l in (r.stdout + r.stderr).splitlines() if 'error' in l][:5] or [f'{f}: compile failed']
    if bad: print('\n'.join(bad[:20])); sys.exit('compile failed')
    objs = ['obj/' + f.replace('/', '_') + '.o' for f in srcs]
    lk = ['-Wl,-no_pie', '-Wl,-no_fixup_chains', '-Wl,-w', '-Wl,-no_compact_unwind', '-Wl,-pagezero_size,0x10000', '-Wl,-image_base,0x100000000'] if ARCH == 'x86_64' else ['-Wl,-w']
    r = subprocess.run(['clang', '-arch', ARCH, '-g', f'-Wl,-oso_prefix,{L}/'] + lk + [
                        '-framework', 'Cocoa', '-framework', 'Metal', '-framework', 'QuartzCore', '-framework', 'IOSurface', '-framework', 'OpenGL', '-framework', 'AudioToolbox', '-framework', 'CoreAudio', '-framework', 'GameController', '-framework', 'Security', '-o', 'bin'] + objs + open('src/flags').read().split(), capture_output=True, text=True)
    if r.returncode: print('\n'.join([l for l in (r.stdout + r.stderr).splitlines() if 'error' in l or 'Undefined' in l or '"_' in l or 'referenced from' in l][:20])); sys.exit('link failed')
    progress('compile', 1, 1); shutil.rmtree('obj', ignore_errors=True)
    subprocess.run(['bash', '-s'], input=f'cd "{L}" && ' + script.split('\n', 1)[1], text=True, check=True)
    if _cefb:   # the CEF framework and the helper bundles its subprocesses start from
        _cefgen.helpers(f'{L}/{name}.app', name, ARCH, _cefb['dist'])
        _c = subprocess.run(['codesign', '-s', '-', '-f', f'{L}/{name}.app'], capture_output=True, text=True)
        if _c.returncode: sys.exit(f'daisy64: codesign the app: {_c.stderr.strip()}')
        print('Chromium: the Mac CEF framework and its helpers in the app', flush=True)
    if _lj:   # the Mac LuaJIT (JIT compiled out) into the app's Frameworks, where the bridge opens it
        _fw = f'{L}/{name}.app/Contents/Frameworks'; os.makedirs(_fw, exist_ok=True)
        _d = _codegen.build_luajit(ARCH, _fw)
        for _f in (_d, f'{L}/{name}.app'):
            _c = subprocess.run(['codesign', '-s', '-', '-f', _f], capture_output=True, text=True)
            if _c.returncode: sys.exit(f'daisy64: codesign {_f}: {_c.stderr.strip()}')
        print('LuaJIT: the Mac build (JIT compiled out) in the app', flush=True)
    if UNITY:
        # the runtime into the app's Frameworks (the bridge opens it there), each image beside its assembly in the
        # game's copy (the runtime opens <assembly>.dylib). An assembly with no image would stop the game at load,
        # so the build stops here instead, naming them.
        _fw = f'{L}/{name}.app/Contents/Frameworks'; os.makedirs(_fw, exist_ok=True)
        _md = os.path.join(L, 'data', sub, _u['managed'])
        if _u.get('runtime') == 'mbe' and _u.get('flavour') == 'legacy':
            # a legacy game on the MBE runtime: the 4.x class library unity_aot.sh chose goes in over the game's 2.0
            # framework copies (its own assemblies come back unchanged), and the 4.x runtime's machine.config beside
            # the 2.0 one it ships
            for f in os.listdir(UNITY + '/managed'):
                if f.lower().endswith('.dll'): shutil.copy2(f'{UNITY}/managed/{f}', f'{_md}/{f}')
            if os.path.isfile(f'{UNITY}/etc/mono/4.5/machine.config') and _u.get('data'):
                _e = os.path.join(L, 'data', sub, _u['data'], 'Mono', 'etc', 'mono', '4.5'); os.makedirs(_e, exist_ok=True)
                shutil.copy2(f'{UNITY}/etc/mono/4.5/machine.config', f'{_e}/machine.config')
        _need = sorted(f for f in os.listdir(_md) if f.lower().endswith('.dll'))
        _imgs = {f for f in os.listdir(UNITY + '/managed') if f.endswith('.dll.dylib')}
        _miss = [f for f in _need if f + '.dylib' not in _imgs]
        if _miss: sys.exit(f'daisy64: --unity-aot: no ahead-of-time image for {len(_miss)} assemblies: ' + ', '.join(_miss[:8]))
        _out = [shutil.copy2(f'{UNITY}/runtime/{f}', f'{_fw}/{f}') for f in os.listdir(UNITY + '/runtime') if f.endswith('.dylib')]
        _out += [shutil.copy2(f'{UNITY}/managed/{f}', f'{_md}/{f}') for f in sorted(_imgs) if f[:-6] in _need]
        # the runtime's config is the Windows player's: its kernel32 map sends four memory functions to "__Internal"
        # (every module on Windows, only this binary here) and the runtime then looked every kernel32 function up
        # there (SetThreadErrorMode not found, System.Console dead); its os="!windows" maps send gdi32 and gdiplus to
        # Linux and Mac libraries the app does not have. Every Windows P/Invoke reaches DAISY's own functions through
        # the bridge's dl fallback, as on Windows, so the app's config maps nothing
        for _cf in (os.path.join(L, 'data', sub, 'MonoBleedingEdge', 'etc', 'mono', 'config'),   # a legacy player keeps it under X_Data/Mono
                    os.path.join(L, 'data', sub, _u.get('data') or '-', 'Mono', 'etc', 'mono', 'config')):
            if os.path.isfile(_cf):
                with open(_cf + '.tmp', 'w') as _h: _h.write('<configuration>\n</configuration>\n')
                os.replace(_cf + '.tmp', _cf)
        for _f in _out + [f'{L}/{name}.app']:
            _c = subprocess.run(['codesign', '-s', '-', '-f', _f], capture_output=True, text=True)
            if _c.returncode: sys.exit(f'daisy64: codesign {_f}: {_c.stderr.strip()}')
        print(f'unity: runtime in the app, {len(_out) - len([f for f in os.listdir(UNITY + "/runtime") if f.endswith(".dylib")])} ahead-of-time images beside their assemblies', flush=True)
else:
    subprocess.run(['ssh', host, f'rm -rf {R}/src {R}/Resources; mkdir -p {R}/data'], check=True); subprocess.run(['rsync', '-a', B + '/src', B + '/Resources', f'{host}:{R}/'], check=True)
    subprocess.run(['rsync', '-a', '--exclude', '*.exe', *[a for x in cef_out if x.lower() in CEF for a in ('--exclude', x)], top.rstrip('/') + '/', f'{host}:{R}/data/'], check=True)
    subprocess.run(['ssh', host, 'bash -s'], input=script, text=True)
