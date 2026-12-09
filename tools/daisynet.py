#!/usr/bin/env python3
"""daisynet: a .NET program (Framework 2-4.8, Core, .NET 5-9) rewritten ahead of time into a native Mac program.

Every IL assembly of the program and of the framework is compiled by NativeAOT's compiler (ilc, MIT, dotnet/runtime)
into machine code for the Mac's chip and linked into one Mach-O. Nothing compiles or interprets IL while it runs: the
image is built with IsDynamicCodeSupported=false, so libraries that can make code (Regex, Linq.Expressions,
serializers) take their non-emitting path, and a program that only works by emitting code fails by name.

  daisynet.py --kit <dir> --exe <program.exe> --out <binary> [--arch x86_64|arm64|universal] [--work <dir>]

--kit holds the NativeAOT packages as NuGet lays them out (packages/<id>/<version>/...): the compiler for this Mac
(runtime.osx-<host>.microsoft.dotnet.ilcompiler) and, per target, the ilcompiler package and the
microsoft.netcore.app.runtime.osx-<target> framework.
"""
import argparse, collections, concurrent.futures as cf, glob, os, platform, re, shlex, struct, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import clrmeta  # noqa: E402

def host_chip():
    """the chip this Mac runs: asked of the CPU, not the machine name. A Mac whose model identity was changed answers
    platform.machine() with a model name (Mac17,15), and the compiler package was picked by that name"""
    try:
        r = subprocess.run(['/usr/sbin/sysctl', '-n', 'hw.optional.arm64'], capture_output=True, text=True)
        return 'arm64' if r.stdout.strip() == '1' else 'x86_64'
    except OSError:
        return platform.machine()
HOST = {'x86_64': 'osx-x64', 'arm64': 'osx-arm64'}[host_chip()]
H = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

VER = '8.0.34'
RID = {'x86_64': 'osx-x64', 'arm64': 'osx-arm64'}
TARCH = {'x86_64': 'x64', 'arm64': 'arm64'}
# what the .NET SDK passes ilc for a NativeAOT publish (read from its ilc.rsp, 8.0.428 SDK); EventSource, startup
# hooks and built-in COM are off as there; globalization stays ON (the Mac's own ICU, libicucore) because a Windows
# program formats numbers and dates for the user's culture
FEATURES = ['System.Diagnostics.Tracing.EventSource.IsSupported=false',
            # WPF starts a pen and touch thread for every window, through penimc (a Windows driver interface)
            'Switch.System.Windows.Input.Stylus.DisableStylusAndTouchSupport=true',
            'System.Reflection.Metadata.MetadataUpdater.IsSupported=false',
            # a Framework program's .resources hold its images and icons as serialized objects (System.Drawing.Bitmap),
            # read back through BinaryFormatter as on Windows; nothing is trimmed, so the reflection it uses is all there
            'System.Resources.ResourceManager.AllowCustomResourceTypes=true',
            'System.Runtime.Serialization.EnableUnsafeBinaryFormatterSerialization=true',
            'System.Runtime.CompilerServices.RuntimeFeature.IsDynamicCodeSupported=false',
            'System.Runtime.InteropServices.BuiltInComInterop.IsSupported=false',
            'System.Runtime.InteropServices.EnableConsumingManagedCodeFromNativeHosting=false',
            'System.Runtime.InteropServices.EnableCppCLIHostActivation=false',
            'System.StartupHookProvider.IsSupported=false',
            'System.Threading.Thread.EnableAutoreleasePool=false',
            'System.Linq.Expressions.CanEmitObjectArrayDelegate=false',
            'System.Diagnostics.Debugger.IsSupported=false']
# C runtime DLLs a program may import: these names are the Mac's own libc functions, so they are never taken over
CRT = re.compile(r'^(msvcr\w*|msvcrt|ucrtbase|vcruntime\w*|api-ms-win-crt-.*|libc)$')
# CRT functions whose Mac libc namesake takes and returns the same thing (no wchar_t, no long, no FILE layout)
CRT_LIBC = {'malloc', 'calloc', 'realloc', 'free', 'memcpy', 'memmove', 'memset', 'memcmp', 'memchr', 'strlen', 'strcmp',
            'strncmp', 'strcpy', 'strncpy', 'strcat', 'strchr', 'strrchr', 'strstr', 'abs', 'qsort', 'bsearch', 'floor',
            'ceil', 'sqrt', 'sin', 'cos', 'tan', 'atan', 'atan2', 'exp', 'log', 'log10', 'pow', 'fabs', 'fmod', 'floorf',
            'ceilf', 'sqrtf', 'sinf', 'cosf', 'atan2f', 'powf', 'fmodf', 'abort'}
# underscore names libc itself defines: never given a forwarder of that name
LIBC_UNDERSCORE = {'_exit', '_Exit', '_setjmp', '_longjmp', '_tolower', '_toupper'}
WINFW = 'microsoft.windowsdesktop.app.runtime.win-x64'   # WinForms, WPF, System.Drawing: IL, built for Windows
# Framework parts whose Mac build is a stand-in and whose Windows build asks Windows, which here is DAISY: system colors
# (the Mac build hard-codes Windows XP's beige for SystemColors.Control; the Windows one calls GetSysColor) and the
# registry (the Mac build throws PlatformNotSupported; the Windows one calls advapi32's Reg functions), access control
# and Windows identities (the Mac builds throw on any ACL object or WindowsIdentity; the Windows ones call advapi32)
WINBUILD = ('System.Drawing.Primitives', 'Microsoft.Win32.Registry', 'System.Security.AccessControl',
            'System.Security.Principal.Windows')


def modkey(m):
    """user32.dll, USER32.dll and user32 are the same import"""
    m = m.lower()
    for e in ('.dll', '.drv', '.ocx'):
        if m.endswith(e): m = m[:-len(e)]; break
    # API sets name a contract, not a DLL: Windows maps them to the DLL that implements it, as DAISY's loader does
    if m.startswith('api-ms-win-shcore-'): return 'shcore'
    if m.startswith('api-ms-win-core-') or m in ('kernelbase', 'ntdll'): return 'kernel32'
    return m


def winlayer(arch, work, exe, imports):
    """DAISY's Windows layer (w64) built for a managed program: the Mac calling convention, one global function per
    Windows function. Returns its objects, the linker aliases that give each imported function its Windows name,
    and the direct P/Invoke list for ilc."""
    od = f'{work}/w64.{arch}'; os.makedirs(od, exist_ok=True)
    srcs = sorted(glob.glob(f'{H}/w64/*.c') + glob.glob(f'{H}/w64/*.m'))
    # the Steam bridge is built only for a Steam game, from tables made on this Mac (tools/steam_sdk.py, daisy64.py)
    srcs = [x for x in srcs if not x.endswith(('a64glue.c', 'steam64.m'))]
    if arch == 'x86_64': srcs += sorted(glob.glob(f'{H}/w64/*.s'))   # SEH entry points and tables; unused by managed code
    sub = (os.environ.get('DAISY_NET_SUB') or '').replace('"', '').replace('\\', '/')   # convert.sh: the exe's folder below the game's
    open(f'{od}/netexe.c', 'w').write('const char *daisy_net_exe = "%s";\nconst char *daisy_net_sub = "%s";\n' % (os.path.basename(exe).replace('"', ''), sub))
    srcs.append(f'{od}/netexe.c')
    # an undeclared function is an error even with every warning off: under -Wno-everything a call to a name with no
    # declaration linked to whatever had that name, and err(122) reached the C library's err(3), which exits
    cc = ['/usr/bin/clang', '-arch', arch, '-O1', '-g', '-DDAISY_MANAGED', '-Wno-everything', '-Werror=implicit-function-declaration', '-fno-strict-aliasing',
          '-I', f'{H}/w64', '-I', H, '-I', f'{H}/runtime/arm64', f'-Wa,-I{H}/w64', '-c']   # runtime/arm64: x86cpu.h, which a64.h includes
    # each object kept by the hash of its source, the layer's headers, the options and the compiler (tools/buildcache.py)
    import buildcache  # noqa: PLC0415
    hk = buildcache.key('w64 1', subprocess.run(['/usr/bin/clang', '--version'], capture_output=True, text=True).stdout,
                        ('dir', f'{H}/w64', ('.h', '.inc', '.def', '.s')), ('dir', f'{H}/runtime', ('.h',)), *[x.replace(H, '<H>') for x in cc])
    class _ok: returncode, stdout, stderr = 0, '', ''
    def one(f):
        o = f'{od}/' + os.path.basename(f).replace('.', '_') + '.o'
        k = buildcache.key(hk, ('file', f))
        if buildcache.get('w64', k, {'o': o}): return o, _ok
        r = subprocess.run(cc + [f, '-o', o], capture_output=True, text=True)
        if r.returncode == 0: buildcache.put('w64', k, {'o': o})
        return o, r
    objs, bad = [], []
    with cf.ThreadPoolExecutor(os.cpu_count() or 4) as ex:
        for o, r in ex.map(one, srcs):
            objs.append(o)
            if r.returncode: bad += [l for l in (r.stdout + r.stderr).splitlines() if 'error' in l][:5]
    if bad: sys.exit('daisynet: the Windows layer did not compile:\n' + '\n'.join(bad[:30]))
    # every Windows function the layer defines: _w_<dll>_<name>, global in this build
    have = {}
    r = subprocess.run(['nm', '-gU', '-arch', arch] + objs, capture_output=True, text=True)
    # and _p_<dll>_<name>: a pointer to one registered by table entry (W64ADDR, W64ALIAS), reached by an indirect jump
    syms = [p[2] for p in (l.split() for l in r.stdout.splitlines()) if len(p) == 3]
    for pre in ('_w_', '_p_'):
        for s in syms:
            if s.startswith(pre): dll, _, nm = s[3:].partition('_'); have.setdefault((dll.lower(), nm), s)
    # a DLL name with an underscore (wpfgfx_cor3, presentationnative_cor3) cannot be split off at the first '_':
    # those are found by the import's own module key instead
    whole = {}
    for s_ in syms:
        if s_.startswith(('_w_', '_p_')): whole.setdefault(s_.lower(), s_)
    def have_get(k, nm):
        return have.get((k, nm)) or whole.get(f'_w_{k}_{nm}'.lower()) or whole.get(f'_p_{k}_{nm}'.lower())
    alias, direct, missing, taken = [], [], {}, set()
    for mod, nm, fl in sorted(set(imports)):
        k = modkey(mod)
        if CRT.match(k):
            # C++/CLI parts (WPF's DirectWriteForwarder, System.Printing) P/Invoke the CRT by its api-ms-win-crt-*
            # names. Functions that mean exactly what libc's do bind to libc's (no forwarder: one named malloc would
            # take over the whole program's allocator); the Microsoft-only ones go to DAISY's msvcrt as a native
            # program's do (loader.c maps api-ms-win-crt-* there), or answer as missing. Wide-character and long-sized
            # ones are not libc's: Windows' wchar_t is 2 bytes and its long 4.
            if k == 'libc': continue
            if nm in CRT_LIBC:
                direct.append(f'{mod}!{nm}')
                if k != mod: direct.append(f'{k}!{nm}')
                continue
            sym = have_get('msvcrt', nm) if nm.startswith('_') and nm not in LIBC_UNDERSCORE else None
            if not sym:
                if nm.startswith('_') and nm not in LIBC_UNDERSCORE: missing.setdefault(k, set()).add((mod, nm))
                continue
            direct.append(f'{mod}!{nm}')
            if k != mod: direct.append(f'{k}!{nm}')
            if nm not in taken: taken.add(nm); alias.append((nm, sym))
            continue
        sym = have_get(k, nm)
        # ExactSpelling off (no NoMangle): Windows takes the A or W function for the P/Invoke's character set.
        # Strings go as UTF-16 for Unicode, as UTF-8 for Ansi and for Auto (Auto is Ansi on a Mac target), and DAISY's
        # A functions read UTF-8
        if not sym and not fl & 1: sym = have_get(k, nm + ('W' if fl & 6 == 4 else 'A'))
        if not sym: missing.setdefault(k, set()).add((mod, nm)); continue
        direct.append(f'{mod}!{nm}')
        if k != mod: direct.append(f'{k}!{nm}')
        if nm not in taken: taken.add(nm); alias.append((nm, sym))
    # each imported function under its Windows name is one jump to DAISY's: a linker alias cannot point at a weak
    # definition two sources share, a jump can
    def jump(sym):
        if not sym.startswith('_p_'): return ('jmp ' if arch == 'x86_64' else 'b ') + sym
        if arch == 'x86_64': return f'jmpq *{sym}(%rip)'
        return f'adrp x16, {sym}@PAGE\n    ldr x16, [x16, {sym}@PAGEOFF]\n    br x16'
    # A function of a Windows DLL DAISY implements part of (or of a system DLL) that DAISY lacks still gets its
    # Windows name: it answers the way a native program's missing call does (w64_missing_named, loader.c: an error
    # code the program can handle, logged once) instead of DllNotFoundException, which took Greenshot's main window
    # down over GetPackageFullName. A program's own native DLLs are not Windows': those keep failing by name
    # (a program probes its optional libraries that way).
    known = {d for d, _ in have} | {'ntdll', 'kernelbase', 'advapi32', 'shell32', 'ole32', 'oleaut32', 'shlwapi',
             'comctl32', 'comdlg32', 'gdi32', 'gdiplus', 'user32', 'kernel32', 'uxtheme', 'dwmapi', 'shcore', 'winmm',
             'version', 'psapi', 'userenv', 'secur32', 'crypt32', 'wtsapi32', 'setupapi', 'iphlpapi', 'ws2_32',
             'winspool', 'imm32', 'oleacc', 'propsys', 'wevtapi', 'msi', 'netapi32', 'powrprof', 'wininet', 'winhttp', 'urlmon', 'mpr', 'credui', 'dbghelp', 'rpcrt4', 'wlanapi', 'rasapi32', 'msimg32', 'hid', 'avrt'}
    stubs = []
    for k in sorted(missing):
        if k not in known and not CRT.match(k): continue
        for mod, nm in sorted(missing[k]):
            if not re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*', nm): continue
            direct.append(f'{mod}!{nm}')
            if k != mod: direct.append(f'{k}!{nm}')
            if nm not in taken: taken.add(nm); stubs.append((nm, f'{k}.dll!{nm}'))
    def miss(i, n, what):
        load = (f'leaq Lmiss{i}(%rip), %rdi\n    jmp _w64_missing_named' if arch == 'x86_64' else
                f'adrp x0, Lmiss{i}@PAGE\n    add x0, x0, Lmiss{i}@PAGEOFF\n    b _w64_missing_named')
        return f'.globl _{n}\n.p2align 2\n_{n}:\n    {load}\n'
    text = ''.join(f'.globl _{n}\n.p2align 2\n_{n}:\n    {jump(sym)}\n' for n, sym in alias)
    text += ''.join(miss(i, n, w) for i, (n, w) in enumerate(stubs))
    text += '.section __TEXT,__cstring,cstring_literals\n' + ''.join(f'Lmiss{i}: .asciz "{w}"\n' for i, (n, w) in enumerate(stubs))
    open(f'{od}/fwd.s', 'w').write('.text\n' + text)
    missing = {k: {nm for _, nm in v} for k, v in missing.items()}
    for n, w in stubs: missing[w.split('.dll!')[0]].discard(n)
    missing = {k: v for k, v in missing.items() if v}
    r = subprocess.run(['/usr/bin/clang', '-arch', arch, '-c', f'{od}/fwd.s', '-o', f'{od}/fwd.o'], capture_output=True, text=True)
    if r.returncode: sys.exit('daisynet: forwarders: ' + r.stderr[-2000:])
    return objs + [f'{od}/fwd.o'], [n for n, _ in alias], direct, missing


def private_copy(lib, names, work, arch):
    """The NativeAOT runtime defines a few functions with Windows names for its own use (CloseHandle, SetEvent): in a
    copy of its library those are renamed, same length so no offset moves ('_CloseHandle' -> '_$loseHandle'), and the
    copy re-indexed, so the program's imports of those names reach DAISY's and the runtime keeps its own."""
    r = subprocess.run(['nm', '-g', '-arch', arch, lib], capture_output=True, text=True)
    mine = {l.split()[-1][1:] for l in r.stdout.splitlines() if l.split() and l.split()[-1].startswith('_')}
    hit = sorted(mine & names)
    if not hit: return lib
    d = open(lib, 'rb').read(); n0 = 0
    for n in hit:
        a, b = b'\0_' + n.encode() + b'\0', b'\0_$' + n[1:].encode() + b'\0'
        n0 += d.count(a); d = d.replace(a, b)
    out = f'{work}/{arch}.' + os.path.basename(lib); open(out, 'wb').write(d)
    if out.endswith('.a'):
        r = subprocess.run(['/usr/bin/ranlib', out], capture_output=True, text=True)
        if r.returncode: sys.exit('daisynet: ranlib: ' + r.stderr[-1000:])
    print(f'daisynet: {os.path.basename(lib)}: runtime names renamed so the program reaches DAISY\'s: ' + ' '.join(hit) + f' ({n0} places)')
    return out
# C library functions .NET calls directly (Math.Acos is the C acos). Every method kept means every one of these is also
# reflection-invokable, and the reflection table holds 32-bit offsets to them; a function in a system library has no
# address in the program, so the arm64 link stops ("target '_acos' does not have address"). Each gets a one-jump entry
# in the program ('_acos' -> '_$cos', same length, in the object's string table only).
LIBC_ENTRIES = set('''acos acosf acosh acoshf asin asinf asinh asinhf atan atan2 atan2f atanf atanh atanhf cbrt cbrtf ceil
    ceilf cos cosf cosh coshf exp expf exp2 exp2f floor floorf fma fmaf fmod fmodf ilogb ilogbf log log10 log10f log2 log2f
    logf modf modff pow powf round roundf scalbn scalbnf sin sinf sinh sinhf sqrt sqrtf tan tanf tanh tanhf trunc truncf
    memcpy memmove memset'''.split())


def local_entries(obj, work, arch):
    r = subprocess.run(['nm', '-u', '-arch', arch, obj], capture_output=True, text=True)
    und = {l.strip()[1:] for l in r.stdout.splitlines() if l.strip().startswith('_')}
    hit = sorted(und & LIBC_ENTRIES)
    if not hit: return obj, []
    ren = {n: '$' + n[1:] for n in hit}
    if len(set(ren.values())) != len(ren): sys.exit('daisynet: entry names collide: ' + ' '.join(hit))
    # the symbol entries are pointed at new names appended to the string table: a name can share its bytes with the
    # tail of a longer one, so the table's existing text is left alone
    d = bytearray(open(obj, 'rb').read())
    ncmds = struct.unpack_from('<I', d, 16)[0]; off = 32; sym = None
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<II', d, off)
        if cmd == 2: sym = off
        off += sz
    if sym is None: sys.exit('daisynet: no symbol table in ' + obj)
    symoff, nsyms, stroff, strsize = struct.unpack_from('<IIII', d, sym + 8)
    if stroff + strsize != len(d): sys.exit('daisynet: the string table is not at the end of ' + obj)
    def name(x): e = d.index(b'\0', stroff + x); return bytes(d[stroff + x:e]).decode('latin-1')
    want = {'_' + n: '_' + ren[n] for n in hit}; added = {}; tail = bytearray(); n0 = 0
    for k in range(nsyms):
        e = symoff + 16 * k; strx = struct.unpack_from('<I', d, e)[0]; nm = name(strx)
        if nm not in want: continue
        if nm not in added: added[nm] = strsize + len(tail); tail += want[nm].encode() + b'\0'
        struct.pack_into('<I', d, e, added[nm]); n0 += 1
    d += tail; struct.pack_into('<I', d, sym + 20, strsize + len(tail))
    out = f'{work}/{os.path.basename(obj)[:-2]}.entries.o'; open(out, 'wb').write(d)
    jump = 'b' if arch == 'arm64' else 'jmp'
    asm = '.text\n' + ''.join(f'.globl _{ren[n]}\n.p2align 2\n_{ren[n]}:\n  {jump} _{n}\n' for n in hit)
    src = f'{work}/libc_entries.{arch}.s'; open(src, 'w').write(asm)
    r = subprocess.run(['/usr/bin/clang', '-c', '-arch', arch, src, '-o', src[:-2] + '.o'], capture_output=True, text=True)
    if r.returncode: sys.exit('daisynet: entries: ' + r.stderr[-1000:])
    print(f'daisynet: {len(hit)} C library functions get an entry in the program ({n0} names)')
    return out, [src[:-2] + '.o']


NATIVE = ['libSystem.Native', 'libSystem.Globalization.Native', 'libSystem.IO.Compression.Native', 'libSystem.Net.Security.Native',
          'libSystem.Security.Cryptography.Native.Apple', 'libSystem.Security.Cryptography.Native.OpenSsl']


def clr(x):
    """True for a PE whose CLR runtime header (data directory 14) is present: an IL assembly."""
    try:
        with open(x, 'rb') as h: d = h.read(4096)
        if d[:2] != b'MZ': return False
        o = struct.unpack_from('<I', d, 0x3c)[0] + 24
        dd = o + (112 if struct.unpack_from('<H', d, o)[0] == 0x20b else 96)
        return struct.unpack_from('<I', d, dd + 14 * 8)[0] != 0
    except (OSError, struct.error):
        return False


def ilonly(x):
    """A mixed-mode (C++/CLI) assembly carries native code beside its IL and cannot be compiled from IL alone."""
    with open(x, 'rb') as h: d = h.read(1 << 20); h.seek(0); f = h.read()   # the CLR header can lie past 1 MB
    o = struct.unpack_from('<I', d, 0x3c)[0] + 24
    dd = o + (112 if struct.unpack_from('<H', d, o)[0] == 0x20b else 96)
    rva = struct.unpack_from('<I', d, dd + 14 * 8)[0]
    pe = o - 24; n = struct.unpack_from('<H', d, pe + 6)[0]; so = o + struct.unpack_from('<H', d, pe + 20)[0]
    for i in range(n):
        vs, va, rs, ro = struct.unpack_from('<IIII', d, so + 40 * i + 8)
        if va <= rva < va + max(vs, rs):
            # COMIMAGE_FLAGS_ILONLY, or IL_LIBRARY: a ReadyToRun image (Microsoft's own framework parts) clears ILONLY,
            # yet its IL is whole and its precompiled code is only a cache that ilc does not use
            return bool(struct.unpack_from('<I', f, rva - va + ro + 16)[0] & 5)
    return False


def cppcli(x):
    """C++/CLI: its module initializer starts Microsoft's C runtime (WPF's DirectWriteForwarder). Its header flags look
    like a ReadyToRun image's, so it is told by what it imports."""
    if ilonly(x): return False   # a C++/CLI image is never IL-only (log4net P/Invokes libc for Mono and is plain IL)
    try: return any(CRT.match(modkey(m)) for m, _ in clrmeta.Meta(x).imports())
    except (ValueError, struct.error, IndexError, KeyError): return False


def gap(mine, refs):
    """Types and members the program uses that the framework it is compiled with does not have: what .NET Framework
    had and .NET 8 dropped (WinForms' MainMenu/ContextMenu, Remoting, System.Web...). Followed through .NET 8's type
    forwarders, and through base types for members. Returns {'Assembly': {'Ns.Type' or 'Ns.Type::member': [users]}}."""
    metas = {}
    def meta(asm):
        k = asm.lower()
        if k not in metas:
            x = refs.get(k + '.dll') or next((m for m in mine if os.path.splitext(os.path.basename(m))[0].lower() == k), None)
            try: metas[k] = clrmeta.Meta(x) if x else None
            except (ValueError, struct.error, IndexError, KeyError): metas[k] = None
        return metas[k]
    def find(asm, t, depth=0):   # (Meta, TypeDef row) defining t, through forwarders; None if nowhere
        m = meta(asm)
        if m is None or depth > 8: return None
        try: types, fw = m.types(), m.forwards()
        except (ValueError, struct.error, IndexError, KeyError) as e:   # an assembly this reader cannot read: named, then left out of the gap
            print(f'daisynet: gap: cannot read {asm}: {e}'); metas[asm.lower()] = None; return None
        if t in types: return m, types[t]
        outer = t.split('/')[0]
        return find(fw.get(t) or fw.get(outer), t, depth + 1) if (fw.get(t) or fw.get(outer)) else None
    def has(asm, t, member):
        for _ in range(16):
            r = find(asm, t)
            if not r: return False
            m, ti = r
            if member in m.members(ti): return True
            b = m.base(ti)
            if not b: return False
            asm, t = (b[0] or m.name()), b[1]
        return False
    out = {}
    for x in mine:
        try: m = clrmeta.Meta(x)
        except (ValueError, struct.error, IndexError, KeyError): continue
        me = os.path.basename(x)
        for asm, t in set(m.typerefs()):
            if meta(asm) is None: out.setdefault(asm, {}).setdefault('(whole assembly)', set()).add(me)
            elif not find(asm, t): out.setdefault(asm, {}).setdefault(t, set()).add(me)
        for asm, t, mb in set(m.memberrefs()):
            if meta(asm) is not None and find(asm, t) and not has(asm, t, mb):
                out.setdefault(asm, {}).setdefault(f'{t}::{mb}', set()).add(me)
    return out

def com_stubs(asms, work):
    """Windows framework calls this compiler cannot make: a P/Invoke that passes or returns a COM interface or an
    object needs the built-in COM marshalling Windows' .NET has and NativeAOT does not, and its call throws
    MarshalDirectiveException. WinForms makes one on every window it destroys (UiaReturnRawElementProvider, to let UI
    Automation go), so the exception ended WM_DESTROY before HandleDestroyed and Application.Run never returned. Each
    such method's body becomes 'return 0' (null, false, S_OK) through an ILLink substitution file. Only the
    framework's own: a program's own COM call still fails by name."""
    ms, iface = [], set()
    for x in asms:
        try: m = clrmeta.Meta(x); ms.append((x, m)); iface |= m.interfaces()
        except (ValueError, struct.error, IndexError, KeyError): pass
    out, n, big = ['<linker>'], 0, []
    badrows = {x: [(t, nm, mi) for t, nm, cl, mi in m.pinvoke_types() if any(c == 'object' or c in iface for c in cl)] for x, m in ms}
    names = {(t, nm) for v in badrows.values() for t, nm, _ in v}
    for x, m in ms:
        rows = [mi for _, _, mi in badrows[x]]
        if not rows and not names: continue
        # an extern method has no body to replace: its callers are stubbed, when small (a helper such as
        # Control.ReleaseUiaProvider); a large caller (a WndProc) is left alone and named
        bad = {}
        for t, nm, size, sig in m.callers(rows, names):
            # ilc stubs a body only when 0 is a value of its return type: void, a number, a bool, a pointer
            # a signature naming a nested type ("MS.Win32.UnsafeNativeMethods/IOleDropTarget") is looked up by ilc across
            # assemblies and fails (WPF keeps a copy of that class in several): left to the COM pass instead
            if size <= 160 and sig and sig.split(' ', 1)[0] in STUBBABLE and '/' not in sig: bad.setdefault(t, set()).add(sig)
            else: big.append(f'{t}.{nm} ({size} bytes{"" if sig else ", signature not written"})')
        if not bad: continue
        out.append(f'  <assembly fullname="{os.path.splitext(os.path.basename(x))[0]}">')
        for t in sorted(bad):
            out.append(f'    <type fullname="{xmlq(t)}">' + ''.join(f'<method signature="{xmlq(sg)}" body="stub" />' for sg in sorted(bad[t])) + '</type>'); n += len(bad[t])
        out.append('  </assembly>')
    if not n: return None
    f = f'{work}/comstubs.xml'; open(f, 'w').write('\n'.join(out + ['</linker>']) + '\n')
    print(f'daisynet: {n} framework methods that call through built-in COM answer 0 ({f})')
    if big: print('daisynet: large methods that call through built-in COM, left as they are: ' + ', '.join(big[:20]))
    return f


STUBBABLE = {'System.Void', 'System.Boolean', 'System.Char', 'System.SByte', 'System.Byte', 'System.Int16', 'System.UInt16',
             'System.Int32', 'System.UInt32', 'System.Int64', 'System.UInt64', 'System.Single', 'System.Double', 'System.IntPtr', 'System.UIntPtr'}


def xmlq(v): return v.replace('&', '&amp;').replace('<', '&lt;').replace('>', '&gt;').replace('"', '&quot;')


# XNA 4.0, MonoGame and FNA games. XNA's assemblies are Windows-only (Direct3D 9, XACT, mixed-mode C++/CLI) and are never
# compiled: FNA (MS-PL) is the same API in one assembly, so every XNA type reference moves onto FNA.dll by name through
# netfix's ordinary rule (a reference that does not resolve where it says is pointed at the assembly in the build that
# defines the type). What FNA leaves out is Xbox Live: FNA.NetStub (MS-PL) is XNA's GamerServices and Net namespaces as
# stubs, so a game that creates a GamerServicesComponent starts instead of failing in its constructor; anything in
# neither (Avatar) becomes a DAISY.Missing placeholder and fails by name if used. Content (.xnb) is read unchanged by
# FNA; XACT banks play through FAudio. MonoGame's WindowsDX build is Direct3D 11 through SharpDX: it is swapped for the
# DesktopGL build of the same version, which has the same API. The native libraries (SDL2, FNA3D, FAudio, Theorafile for
# FNA; SDL2 and OpenAL for MonoGame) are built from source by tools/fnalibs.sh into the kit and placed beside the Mac
# program, where the .NET runtime's own library search finds them.
XNA_PREFIX = 'microsoft.xna.framework'
# FNA's DllImport names -> the file each is built as. The file names are the ones FNA.dll.config maps to on macOS
# (FNA's own resolver reads it when a game ships one); the plain lib<name>.dylib alias is what the runtime's default
# search tries for an unmapped DllImport("SDL2").
FNA_NATIVES = {'SDL2': 'libSDL2-2.0.0.dylib', 'FNA3D': 'libFNA3D.0.dylib', 'FAudio': 'libFAudio.0.dylib',
               'libtheorafile': 'libtheorafile.dylib'}
# value types an XNA game's content holds in generic containers (List<Vector3>, int[], Nullable<Color>); FNA makes
# the reader for each with MakeGenericType, which a compiled program can only do for instantiations compiled in
XNB_VALUES = ['System.Boolean', 'System.Byte', 'System.SByte', 'System.Int16', 'System.UInt16', 'System.Int32',
              'System.UInt32', 'System.Int64', 'System.UInt64', 'System.Single', 'System.Double', 'System.Char',
              'System.Decimal', 'System.DateTime', 'System.TimeSpan',
              'Microsoft.Xna.Framework.Vector2', 'Microsoft.Xna.Framework.Vector3', 'Microsoft.Xna.Framework.Vector4',
              'Microsoft.Xna.Framework.Color', 'Microsoft.Xna.Framework.Matrix', 'Microsoft.Xna.Framework.Quaternion',
              'Microsoft.Xna.Framework.Rectangle', 'Microsoft.Xna.Framework.Point', 'Microsoft.Xna.Framework.Plane',
              'Microsoft.Xna.Framework.Ray', 'Microsoft.Xna.Framework.BoundingBox', 'Microsoft.Xna.Framework.BoundingSphere']
XNB_READERS = ['Microsoft.Xna.Framework.Content.ArrayReader`1', 'Microsoft.Xna.Framework.Content.ListReader`1',
               'Microsoft.Xna.Framework.Content.NullableReader`1']


def aname(x):
    """The assembly's own name, which ILC's --root and the other per-assembly options match exactly: a file can be
    named differently (Greenshot.Plugin.DropBox.dll holds Greenshot.Plugin.Dropbox, so --root by file name kept
    nothing of it and its plug-in failed to load). The file name serves when the metadata cannot be read."""
    i = asm_info(x)
    return i[0] if i and i[0] else os.path.splitext(os.path.basename(x))[0]


def asm_info(x):
    """(name, 'a.b.c.d', [(ref name, 'a.b.c.d')]) of an assembly, or None if it cannot be read."""
    try:
        m = clrmeta.Meta(x); r = m.row(0x20, 1) if m.rows.get(0x20) else None
        return m.name(), ('.'.join(str(v) for v in r[1:5]) if r else ''), m.refs()
    except (ValueError, struct.error, IndexError, KeyError, OSError):
        return None


def vtuple(v):
    try: return tuple(int(p) for p in v.split('.'))
    except ValueError: return ()


def game_route(infos):
    """Which game framework a program is built on, from its assemblies' names and references: infos is
    {path: (name, version, [(ref, version)])}. Returns {'kind': None | 'xna' | 'fna' | 'monogame-dx' | 'monogame-gl',
    'version', 'drop': paths that leave the build, 'why', 'refuse': a reason the program cannot take this route}."""
    out = {'kind': None, 'version': '', 'drop': [], 'why': '', 'refuse': ''}
    byname = {}
    for p, (n, v, _) in infos.items(): byname.setdefault(n.lower(), []).append((p, v))
    xna_own = {p for p, (n, _, _) in infos.items() if n.lower().startswith(XNA_PREFIX)}   # XNA's own files, if shipped
    users = {}   # XNA assembly versions the program's assemblies were built against -> who
    for p, (n, _, rs) in infos.items():
        if p in xna_own: continue
        for rn, rv in rs:
            if rn.lower().startswith(XNA_PREFIX): users.setdefault(rv, set()).add(n)
    mg = byname.get('monogame.framework')
    if mg:
        p, v = mg[0]; rs = [rn.lower() for rn, _ in infos[p][2]]
        out.update(version=v)
        if vtuple(v)[:2] < (3, 7):
            # before 3.7 DesktopGL found SDL through a Mono dllmap: the kit's nearest DesktopGL build (3.7 or later, the
            # same API) takes its place, and netfix resolves what moved
            out.update(kind='monogame-dx', why=f'MonoGame {v}: the nearest DesktopGL build of the kit takes its place')
            out['drop'] = [p] + [q for n, lst in byname.items() if n.startswith(('sharpdx', 'opentk')) for q, _ in lst]
            return out
        if any(r.startswith('sharpdx') for r in rs):
            # the game's own code calling Direct3D through SharpDX cannot move to OpenGL by swapping MonoGame
            direct = sorted({n for q, (n, _, r2) in infos.items() if q != p and not n.lower().startswith('sharpdx')
                             and any(rn.lower().startswith('sharpdx') for rn, _ in r2)})
            if direct:
                # the game's own code draws through SharpDX: MonoGame WindowsDX and SharpDX stay, and their Direct3D 11,
                # DXGI and shader compiler calls reach DAISY's Direct3D 11 on Metal (w64/d3d11.m), as a native game's do
                out.update(kind=None, why=f'MonoGame {v} WindowsDX with SharpDX used directly by ' + ', '.join(direct)
                           + ": kept, its Direct3D calls go to DAISY's Direct3D 11 on Metal")
                return out
            out.update(kind='monogame-dx', why=f'MonoGame {v} WindowsDX (Direct3D 11): the DesktopGL build of {v} takes its place')
            out['drop'] = [p] + [q for n, lst in byname.items() if n.startswith('sharpdx') for q, _ in lst]
        elif any(r.startswith('opentk') for r in rs):
            # WindowsGL is the same OpenGL API over OpenTK: the kit's nearest DesktopGL build takes its place
            out.update(kind='monogame-dx', why=f'MonoGame {v} WindowsGL (OpenTK): the nearest DesktopGL build of the kit takes its place')
            out['drop'] = [p] + [q for n, lst in byname.items() if n.startswith('opentk') for q, _ in lst]
        else:
            out.update(kind='monogame-gl', why=f'MonoGame {v} DesktopGL: kept, with its SDL2 and OpenAL built for the Mac')
        return out
    if 'fna' in byname:
        out.update(kind='fna', version=byname['fna'][0][1], drop=sorted(xna_own),
                   why='FNA game: its FNA.dll is kept, with FNA\'s native libraries built for the Mac')
        return out
    if users:
        bad = sorted(v for v in users if vtuple(v)[:1] != (4,))
        # XNA 3.x is mapped onto FNA (XNA 4.0) too: netfix moves each type to FNA and gives a member 4.0 removed a
        # placeholder that names it (the work list for the XNA 3 shims), so the game builds and runs what 4.0 has
        out.update(kind='xna', version='4.0', drop=sorted(xna_own),
                   why='XNA ' + ('/'.join(sorted(set(users))) if bad else '4.0') + ' game: Microsoft.Xna.Framework.* are mapped onto FNA'
                   + (' (XNA 3 members 4.0 removed are listed by netfix)' if bad else ''))
    return out


def pick_monogame(kitdir, version):
    """The kit's DesktopGL MonoGame for a game's version: the same build, else the newest of the same x.y.z, else the
    newest of the same x.y (MonoGame keeps its API within a minor line). None if the kit has none of the line."""
    have = sorted((vtuple(os.path.basename(d)), d) for d in glob.glob(f'{kitdir}/monogame/*')
                  if os.path.exists(f'{d}/MonoGame.Framework.dll'))
    want = vtuple(version)
    for n in (4, 3, 2):
        hit = [d for v, d in have if v[:n] == want[:n]]
        if hit: return hit[-1]
    return None


def xna_gap(mine, fna_paths):
    """XNA types the program uses that FNA (and FNA.NetStub) do not define: each becomes a DAISY.Missing placeholder.
    Returns {'Ns.Type': {users}}."""
    have = set()
    for x in fna_paths:
        try: have |= set(clrmeta.Meta(x).types())
        except (ValueError, struct.error, IndexError, KeyError, OSError): pass
    out = {}
    for x in mine:
        try: m = clrmeta.Meta(x)
        except (ValueError, struct.error, IndexError, KeyError, OSError): continue
        for asm, t in set(m.typerefs()):
            if asm.lower().startswith(XNA_PREFIX) and t.split('/')[0] not in have:
                out.setdefault(t, set()).add(os.path.basename(x))
    return out


def xnb_rdxml(fna_types, enums, path):
    """Runtime directives for FNA's generic content readers: each reader over each common value type, over object (the
    shared code every reference type uses), and EnumReader over each of the program's enums. Only names FNA defines are
    written: the compiler stops on a directive it cannot resolve. fna_types: the type names FNA.dll defines; enums:
    [(assembly, 'Ns.Type')]. Returns the number of directives, 0 if nothing was written."""
    vals = [v for v in XNB_VALUES if v.startswith('System.') or v in fna_types]
    def q(t): return f'[{t},{"System.Private.CoreLib" if t.startswith("System.") else "FNA"}]'
    lines = []
    for r in XNB_READERS:
        if r not in fna_types: continue
        lines += [f'{r}[{q(v)}]' for v in vals if not (r.endswith('NullableReader`1') and v == 'System.Object')]
        if not r.endswith('NullableReader`1'): lines.append(f'{r}[{q("System.Object")}]')
    for r, args in (('Microsoft.Xna.Framework.Content.DictionaryReader`2', ('System.Object', 'System.Object')),
                    ('Microsoft.Xna.Framework.Content.DictionaryReader`2', ('System.Int32', 'System.Object')),
                    ('Microsoft.Xna.Framework.Content.ReflectiveReader`1', ('System.Object',))):
        if r in fna_types: lines.append(f'{r}[{",".join(q(a) for a in args)}]')
    if 'Microsoft.Xna.Framework.Content.EnumReader`1' in fna_types:
        lines += [f'Microsoft.Xna.Framework.Content.EnumReader`1[[{t.replace("/", "+")},{a}]]' for a, t in enums]
    if not lines: return 0
    with open(path, 'w') as f:
        f.write('<Directives xmlns="http://schemas.microsoft.com/netfx/2013/01/metadata"><Application>\n<Assembly Name="FNA">\n')
        f.write(''.join(f'<Type Name="{xmlq(l)}" Dynamic="Required All" />\n' for l in lines))
        f.write('</Assembly>\n</Application></Directives>\n')
    return len(lines)


def program_enums(paths, limit=400):
    """[(assembly, 'Ns.Type')] for the non-generic enums the program's own assemblies define, at most limit (one
    directive per kind for 316 enums once ran the compiler out of memory; one per enum is the bound here)."""
    out = []
    for x in paths:
        try:
            m = clrmeta.Meta(x); an = m.name()
            for t, ti in m.types().items():
                b = m.base(ti)
                if b and b[1] == 'System.Enum' and '`' not in t and '<' not in t: out.append((an, t))
        except (ValueError, struct.error, IndexError, KeyError, OSError): continue
    return sorted(out)[:limit]


def native_plan(route, kitdir):
    """([(source file, [names it is placed under])], {module keys of the DllImports they serve}) for a game route.
    MonoGame reaches its libraries through its own loader (FuncLoader, dlopen + dlsym), not DllImport: no keys."""
    if route['kind'] in ('xna', 'fna'):
        plan = []
        for imp, f in FNA_NATIVES.items():
            alias = [f] + ([f'lib{imp}.dylib'] if not imp.startswith('lib') and f != f'lib{imp}.dylib' else [])
            plan.append((f'{kitdir}/osx/{f}', alias))
        return plan, {modkey(i) for i in FNA_NATIVES}
    if route['kind'] in ('monogame-dx', 'monogame-gl'):
        d = pick_monogame(kitdir, route['version'])
        return ([(x, [os.path.basename(x)]) for x in sorted(glob.glob(f'{d}/osx/*.dylib'))] if d else []), set()
    return [], set()


def place_natives(plan, dest, arch):
    """Copies each library beside the Mac program under its first name, the rest as links to it; refuses one that has
    no code for arch."""
    import shutil   # noqa: PLC0415
    for src, names in plan:
        if not os.path.exists(src): sys.exit(f'daisynet: the game kit has no {src} (tools/fnalibs.sh builds it)')
        r = subprocess.run(['lipo', '-archs', src], capture_output=True, text=True)
        if arch not in r.stdout.split(): sys.exit(f'daisynet: {src} has no {arch} code ({r.stdout.strip() or r.stderr.strip()})')
        dst = f'{dest}/{names[0]}'
        if not (os.path.exists(dst) and os.path.getsize(dst) == os.path.getsize(src) and open(dst, 'rb').read() == open(src, 'rb').read()):
            shutil.copy2(src, dst + '.tmp'); os.replace(dst + '.tmp', dst)
        for n in names[1:]:
            if os.path.lexists(f'{dest}/{n}'): os.remove(f'{dest}/{n}')
            os.symlink(names[0], f'{dest}/{n}')
    print(f'daisynet: {len(plan)} native libraries beside the program: ' + ', '.join(n[0] for _, n in plan))


def apply_route(route, mine, mixed, kitdir):
    """The program's assembly list for its game route: XNA's own files and a WindowsDX MonoGame leave, FNA or the DesktopGL
    MonoGame join. Returns (mine, mixed, assemblies netfix must also see as homes for moved types)."""
    drop = set(route['drop'])
    mine = [m for m in mine if m not in drop]; mixed = [m for m in mixed if m not in drop]
    homes = []
    if route['kind'] == 'xna':
        fna, stub = f'{kitdir}/fna/FNA.dll', f'{kitdir}/fna/FNA.NetStub.dll'
        for x in (fna, stub):
            if not os.path.exists(x): sys.exit(f'daisynet: the game kit has no {x} (tools/fnalibs.sh builds it)')
        mine += [fna, stub]; homes = [fna, stub]
    elif route['kind'] == 'fna':
        # the game's own FNA.dll stays (its version is the one the game was tested with); it is also the home for any
        # XNA reference a plug-in of the game still makes
        homes = [m for m in mine if os.path.basename(m).lower() in ('fna.dll', 'fna.netstub.dll')]
    elif route['kind'] == 'monogame-dx':
        d = pick_monogame(kitdir, route['version'])
        if not d: sys.exit(f'daisynet: the game kit has no DesktopGL MonoGame {route["version"]} (tools/fnalibs.sh, MONOGAME_VERSIONS)')
        if os.path.basename(d) != route['version']: print(f'daisynet: MonoGame {route["version"]}: the kit\'s nearest DesktopGL build is {os.path.basename(d)}')
        mine.append(f'{d}/MonoGame.Framework.dll')
    return mine, mixed, homes


# The compiler kit: Microsoft's NuGet packages (MIT), fetched the first time a .NET program is converted instead of
# riding inside DAISY.app (~800 MB unpacked for both chips). Each is checked against the SHA-512 NuGet itself recorded
# for it (the .nupkg.sha512 beside a restored package), so a changed download is refused.
PINS = {
    ('runtime.osx-arm64.microsoft.dotnet.ilcompiler', VER): 'R7Ns0+QMm2Q2dH+R05Y5RpV4LPtHApmX9FKLJNX7UiP49Tlu0LI75BQ7R0oN5hFE16Ntxg3+33CChLE1qDdVew==',
    ('runtime.osx-x64.microsoft.dotnet.ilcompiler', VER): 'aPlKnVitchQ2q0v4S8Euj/8kMjXgNlWxAMhWlsOkYu5uQNDW6DYdXPmeZpryCEfOMwXXltoruxpEXgLyASU4sw==',
    ('microsoft.netcore.app.runtime.osx-arm64', VER): 'sIkwzozTM7sgX0uiDAubEOV2uKhe6Svf37krfofbzOvmcuMmWWO/Sc5exX6oBNV+mmtrQ3N+E08stqPRKLPd6w==',
    ('microsoft.netcore.app.runtime.osx-x64', VER): 'Ix0hP3yVFnNmnKrJ/HvSlQs5bR4QDK79NFrjylSmknXCbKoe39xUJ78Hdg7ya7koJqeRbiBgz5brc+IowQpCAg==',
    ('microsoft.netcore.app.runtime.win-x64', VER): '2D7qUIN9TJng4jYaOuHj0WersRfDHCH4/iQuzingKe92cCaNRkXorMG6tMWQ0J5LE1EAdYbwJAnclaQ8pZWMbA==',
    (WINFW, '8.0.22'): 'rZlxI5FLK0PBLPIkHsoYKK1YoOpV2kYwnTcrZKyy73bDio+WWuc8fFPEBss9yDjr/Hwpkfg7qB9Og/M5yev+4A==',
}


def fetch(kit, arches):
    import base64, hashlib, shutil, tempfile, urllib.request, zipfile   # noqa: PLC0415
    host = HOST
    want = {f'runtime.{host}.microsoft.dotnet.ilcompiler', WINFW, 'microsoft.netcore.app.runtime.win-x64'}
    for x in arches: want |= {f'runtime.{RID[x]}.microsoft.dotnet.ilcompiler', f'microsoft.netcore.app.runtime.{RID[x]}'}
    for (name, ver), sha in sorted(PINS.items()):
        if name not in want or os.path.isdir(f'{kit}/{name}/{ver}'): continue
        url = f'https://api.nuget.org/v3-flatcontainer/{name}/{ver}/{name}.{ver}.nupkg'
        print(f'daisynet: fetching {name} {ver}', flush=True)
        os.makedirs(f'{kit}/{name}', exist_ok=True)
        with tempfile.TemporaryDirectory(dir=f'{kit}/{name}') as t:
            z = f'{t}/p.nupkg'
            try:
                with urllib.request.urlopen(url, timeout=60) as r, open(z, 'wb') as o: shutil.copyfileobj(r, o, 1 << 20)
            except OSError as e: sys.exit(f'daisynet: could not download {name} {ver}: {e}')
            h = hashlib.sha512()
            with open(z, 'rb') as f:
                for b in iter(lambda: f.read(1 << 20), b''): h.update(b)
            if base64.b64encode(h.digest()).decode() != sha: sys.exit(f'daisynet: {name} {ver} does not match its pinned SHA-512')
            with zipfile.ZipFile(z) as zf:
                zf.extractall(f'{t}/x')
                for i in zf.infolist():   # zipfile drops the execute bit: the compiler and its tools need it
                    if i.external_attr >> 16 & 0o111 or '/tools/' in '/' + i.filename: os.chmod(f'{t}/x/{i.filename}', 0o755)
            os.replace(f'{t}/x', f'{kit}/{name}/{ver}')


def pkg(kit, name):
    p = f'{kit}/{name}/{VER}'
    if not os.path.isdir(p): sys.exit(f'daisynet: the kit has no {name} {VER} ({p})')
    return p


def build(a, arch, out):
    kit = os.path.abspath(a.kit)
    host = HOST
    ilc = pkg(kit, f'runtime.{host}.microsoft.dotnet.ilcompiler') + '/tools/ilc'
    tgt = pkg(kit, f'runtime.{RID[arch]}.microsoft.dotnet.ilcompiler')
    fw = pkg(kit, f'microsoft.netcore.app.runtime.{RID[arch]}') + f'/runtimes/{RID[arch]}/lib/net8.0'
    # framework assemblies: the compiler's own copies (System.Private.*) win over the runtime pack's
    refs = {}
    winfw = glob.glob(f'{kit}/{WINFW}/*/runtimes/win-x64/lib/net8.0')
    winfw_files = set(glob.glob(winfw[0] + '/*.dll')) if winfw else set()
    def ntypes(x):
        try: return clrmeta.Meta(x).rows.get(0x02, 0)
        except (ValueError, struct.error, IndexError, KeyError): return 0
    for d in winfw[:1] + [fw, tgt + '/framework', tgt + '/sdk']:
        for x in glob.glob(d + '/*.dll'):
            if d in winfw and clr(x) and (not ilonly(x) or cppcli(x)): continue   # C++/CLI: see cppcli
            k = os.path.basename(x).lower()
            # the same name in two packs: the copy that defines the types wins (the compiler's WindowsBase.dll is a
            # shell of forwarders; WPF's is WindowsBase itself)
            if k in refs and refs[k] in winfw_files and ntypes(x) < ntypes(refs[k]): continue
            refs[k] = x
    wb = f'{kit}/microsoft.netcore.app.runtime.win-x64/{VER}/runtimes/win-x64/lib/net8.0'
    for x in WINBUILD:
        if os.path.exists(f'{wb}/{x}.dll'): refs[x.lower() + '.dll'] = f'{wb}/{x}.dll'
        else: print(f'daisynet: no Windows build of {x} in the kit; the Mac one stays')
    # the program's assemblies: every IL file beside the exe and below it; one the framework also has (an old
    # System.ValueTuple.dll a Framework app carries) is the framework's, so there is one definition of each type
    exe = os.path.abspath(a.exe); top = os.path.dirname(exe); mine, mixed = [], []
    for r, _, fs in os.walk(top):
        for f in fs:
            x = os.path.join(r, f)
            if not f.lower().endswith(('.dll', '.exe')) or not clr(x): continue
            if f.lower() in refs: continue
            (mine if ilonly(x) and not cppcli(x) else mixed).append(x)
    # one assembly name, several copies (a plug-in folder carrying its own copy of a library): the compiled program can
    # hold one, and the copies overwrote each other in the work folder by file name. The newest version wins, the
    # program's own folder first on a tie, and the choice is printed.
    def _dedupe(lst):
        best = {}
        for x in lst:
            i = asm_info(x); k = (i[0] if i else os.path.basename(x)[:-4]).lower()
            rank_ = (vtuple(i[1]) if i and i[1] else (0,), os.path.dirname(x) == top, -len(x))
            if k not in best or rank_ > best[k][0]: best[k] = (rank_, x)
        keep = {v[1] for v in best.values()}
        for x in lst:
            if x not in keep:
                k = (asm_info(x) or (os.path.basename(x)[:-4],))[0].lower()
                print(f'daisynet: {os.path.relpath(x, top)}: a second copy of {k}; {os.path.relpath(best[k][1], top)} is the one built')
        return [x for x in lst if x in keep]
    mine = _dedupe(mine); mixed = _dedupe(mixed)
    # XNA, MonoGame and FNA games: the framework the game was built on is swapped for its Mac-capable twin (game_route)
    fk = os.path.abspath(getattr(a, 'fnalibs', None) or os.environ.get('DAISY_FNALIBS') or f'{kit}/fnalibs')
    route = game_route({x: i for x in mine + mixed for i in [asm_info(x)] if i}); homes = []
    if route['refuse']: sys.exit('daisynet: ' + route['refuse'])
    if route['kind']:
        print('daisynet: ' + route['why'])
        mine, mixed, homes = apply_route(route, mine, mixed, fk)
    # Windows framework parts (WinForms, WPF, System.Drawing): only the ones the program reaches through its references.
    # A part the program never names must not come along: WPF's module initializer starts its C++ half on load.
    wnames = {os.path.splitext(os.path.basename(x))[0].lower(): x for d in winfw[:1] for x in glob.glob(d + '/*.dll')}
    seen, todo = set(), list(mine)
    while todo:
        x = todo.pop()
        try: rs = clrmeta.Meta(x).refs()
        except (ValueError, struct.error, IndexError, KeyError): continue
        for n, _ in rs:
            n = n.lower()
            if n in wnames and n not in seen: seen.add(n); todo.append(wnames[n])
    for n, x in wnames.items():
        if n not in seen and refs.get(n + '.dll') == x: del refs[n + '.dll']
    g = gap(mine, refs)
    if route['kind'] in ('xna', 'fna'):
        # XNA's assemblies are not in the build by design: what matters is what FNA lacks, each a placeholder
        for k in [k for k in g if k.lower().startswith(XNA_PREFIX)]: del g[k]
        xg = xna_gap([m for m in mine if m not in homes], homes)
        print(f'daisynet: XNA types FNA does not have ({len(xg)}; each becomes a placeholder that fails by name if used)' +
              ''.join(f'\n  {t}  <- ' + ', '.join(sorted(u)) for t, u in sorted(xg.items())))
    if g:
        print('daisynet: Framework parts .NET 8 does not have (%d):' % sum(len(v) for v in g.values()))
        for asm in sorted(g):
            for t in sorted(g[asm]): print(f'  {asm}: {t}  <- ' + ', '.join(sorted(g[asm][t])))
    if a.gap: return
    # Framework parts .NET 8 moved or dropped, and members a compiled program gets wrong: netfix points them at their
    # home now or at DAISY.Compat (net/compat), whose own assembly is compiled in with the program
    nb = f'{H}/net/bin'; fwfixed = set(); cominit = []
    if os.path.exists(f'{nb}/netfix') and os.path.exists(f'{nb}/DAISY.Compat.dll'):
        fwork = os.path.abspath(a.work or out + '.work') + '/fixed'
        # emptied each run: what netfix writes there is what it changed THIS run, and a file it leaves out is taken from
        # the program; an earlier run's rewrite of an assembly netfix now leaves alone was built in its place
        import shutil  # noqa: PLC0415
        shutil.rmtree(fwork, ignore_errors=True); os.makedirs(fwork)
        # FNA (and FNA.NetStub) are listed as homes too: an XNA type reference resolves nowhere, and netfix moves it to
        # the listed assembly that defines a type of that full name, before DAISY.Compat
        open(f'{fwork}.refs', 'w').write('\n'.join(list(refs.values()) + [x for n, x in wnames.items() if n + '.dll' not in refs] + homes + [f'{nb}/DAISY.Compat.dll']) + '\n')
        # the Windows framework parts the program reaches go through netfix too: WinForms itself passes "Auto" strings
        fwparts = [x for x in refs.values() if x.startswith(tuple(winfw[:1]) + (wb,))]
        # runtime directives for the program's enums (E[], List<E>, ...) its settings code makes by reflection
        nenv = dict(os.environ, NETFIX_RDXML=f'{fwork}.rd.xml', NETFIX_PROGRAM=';'.join(aname(m) for m in mine))
        r = subprocess.run([f'{nb}/netfix', f'{fwork}.refs', fwork] + mine + fwparts, capture_output=True, text=True, env=nenv)
        print(r.stdout.rstrip())
        if r.returncode: sys.exit('daisynet: netfix failed: ' + r.stderr.strip()[-2000:])
        # DAISY_CHECK_ONLY: stop after the rewrite and its link check (about a minute), before the compiler (several):
        # the whole list of references that will not resolve, to fix in one batch
        if os.environ.get('DAISY_CHECK_ONLY'): sys.exit(0)
        # assemblies whose module initializer registers COM wrappers (netfix Com.cs): run at start
        cominit = [l.split()[-1] for l in r.stdout.splitlines() if l.startswith('netfix: init ')]
        fixed = {os.path.basename(m): f'{fwork}/{os.path.basename(m)}' for m in mine if os.path.exists(f'{fwork}/{os.path.basename(m)}')}
        if os.path.basename(exe) in fixed: exe = fixed[os.path.basename(exe)]
        mine = [fixed.get(os.path.basename(m), m) for m in mine] + [f'{nb}/DAISY.Compat.dll']
        if os.path.exists(f'{fwork}/DAISY.Missing.dll'): mine.append(f'{fwork}/DAISY.Missing.dll')   # netfix's placeholders
        for x in fwparts:
            fx = f'{fwork}/{os.path.basename(x)}'
            if os.path.exists(fx): refs[os.path.basename(x).lower()] = fx; fwfixed.add(fx)
        # a moved type can live in a Windows framework part the program never named (MutexSecurity: 
        # System.Threading.AccessControl): the closure is taken again from the rewritten assemblies
        # (and through the facades' type forwarders: mscorlib forwards MutexSecurity there)
        todo, done = list(mine), set()
        while todo:
            x = todo.pop()
            if x in done: continue
            done.add(x)
            try: mm = clrmeta.Meta(x); rs = [n for n, _ in mm.refs()] + list(set(mm.forwards().values()))
            except (ValueError, struct.error, IndexError, KeyError): continue
            for n in rs:
                n = n.lower()
                if n + '.dll' in refs and refs[n + '.dll'] not in done: todo.append(refs[n + '.dll'])
                if n in wnames and n not in seen and n + '.dll' not in refs: seen.add(n); refs[n + '.dll'] = wnames[n]; todo.append(wnames[n])
    else:
        if route['kind'] == 'xna': sys.exit('daisynet: an XNA game needs netfix (net/build.sh) to move its references onto FNA')
        print('daisynet: no netfix/DAISY.Compat in the kit: Framework parts .NET 8 dropped stay missing')
    if mixed:
        print('daisynet: mixed-mode (C++/CLI) assemblies, left out: ' + ', '.join(os.path.basename(x) for x in mixed))
    work = os.path.abspath(a.work or out + '.work'); os.makedirs(work, exist_ok=True)
    name = os.path.splitext(os.path.basename(exe))[0]
    subs = com_stubs([wnames[n] for n in sorted(seen)], work)
    # the native functions the program and the Windows framework parts it uses import, read from their metadata
    used = set(mine) | fwfixed | {x for x in refs.values() if x.startswith(tuple(winfw[:1]) + (wb,))}
    imports = []
    for x in used:
        try: imports += clrmeta.Meta(x).imports_full()
        except (ValueError, struct.error, IndexError, KeyError) as e: print(f'daisynet: {os.path.basename(x)}: metadata not read ({e})')
    wobjs, alias, direct, missing = winlayer(arch, work, exe, imports)
    natives, carried = native_plan(route, fk)
    for k in carried & set(missing): missing.pop(k)   # SDL2, FNA3D, FAudio: libraries the app carries, not Windows'
    open(f'{work}/direct.{arch}.txt', 'w').write('\n'.join(direct) + '\n')
    if missing:
        open(f'{work}/missing.{arch}.txt', 'w').write(''.join(f'{k}!{n}\n' for k in sorted(missing) for n in sorted(missing[k])))
        print('daisynet: imports DAISY has no function for (they fail by name if called): ' +
              ', '.join(f'{k} {len(v)}' for k, v in sorted(missing.items(), key=lambda kv: -len(kv[1]))))
    rsp = [exe, f'-o:{work}/{name}.{arch}.o', '--targetos:osx', f'--targetarch:{TARCH[arch]}', '--dehydrate', '-O',
           f'--exportsfile:{work}/{name}.exports', '--export-dynamic-symbol:DotNetRuntimeDebugHeader']
    rsp += [f'--initassembly:{x}' for x in ('System.Private.CoreLib', 'System.Private.StackTraceMetadata',
                                             'System.Private.TypeLoader', 'System.Private.Reflection.Execution')]
    rsp += [f'--directpinvoke:{x}' for x in NATIVE] + [f'--directpinvokelist:{work}/direct.{arch}.txt', '--splitinit']
    if subs: rsp.append(f'--substitution:{subs}')
    if os.path.exists(f'{work}/fixed.rd.xml'): rsp.append(f'--rdxml:{work}/fixed.rd.xml')
    if route['kind'] in ('xna', 'fna'):
        fna = next((m for m in mine if os.path.basename(m).lower() == 'fna.dll'), None)
        try: ft = set(clrmeta.Meta(fna).types()) if fna else set()
        except (ValueError, struct.error, IndexError, KeyError, OSError): ft = set()
        own = [m for m in mine if os.path.basename(m).lower() not in ('fna.dll', 'fna.netstub.dll', 'daisy.compat.dll', 'daisy.missing.dll')]
        n = xnb_rdxml(ft, program_enums(own), f'{work}/xnb.rd.xml')
        if n: rsp.append(f'--rdxml:{work}/xnb.rd.xml'); print(f'daisynet: {n} content reader instantiations compiled in ({work}/xnb.rd.xml)')
    # every reflection site in the program's own code the compiler cannot prove (IL2xxx trimming, IL3xxx AOT), one line
    # each instead of one per assembly: the whole list of what may fail at run time, read before running anything
    rsp += [f'--nosinglewarnassembly:{aname(m)}' for m in mine if not m.endswith(('DAISY.Compat.dll', 'DAISY.Missing.dll'))]
    rsp += [f'--feature:{x}' for x in FEATURES] + [f'--runtimeknob:{x}' for x in FEATURES]
    rsp += [f'--runtimeknob:RUNTIME_IDENTIFIER={RID[arch]}', '--stacktracedata', '--scanreflection', '--resilient',
            '--singlewarn', '--generateunmanagedentrypoints:System.Private.CoreLib']
    # every assembly of the program is kept whole: a Windows program finds its types by reflection (settings,
    # plug-ins, designers), and nothing of it may be trimmed away as unused
    rsp += [f'-r:{x}' for x in list(refs.values()) + [m for m in mine if m != exe]]
    rsp += [f'--root:{aname(m)}' for m in mine]
    rsp += [f'--initassembly:{x}' for x in cominit]
    if any(os.path.basename(m) == 'DAISY.Compat.dll' for m in mine): rsp.append('--initassembly:DAISY.Compat')   # its module initializer (exception trace) runs at start
    # created only by reflection, so compiled only if rooted: the formatter a .resources file is read with, and the
    # types it holds (Bitmap, Icon, ImageListStreamer)
    rsp += [f'--root:{x}' for x in ('System.Runtime.Serialization.Formatters', 'System.Drawing.Common', 'System.Windows.Forms',
                                     'System.Configuration.ConfigurationManager')   # its config host is made by reflection
            if x.lower() + '.dll' in refs]
    # a serialized object names its type's Framework assembly (mscorlib 4.0, System.Drawing 4.0): every framework
    # assembly the program names, facades included, is kept so Assembly.Load finds it and follows its forwarders
    named = set()
    for m in mine:
        try: named |= {n.lower() for n, _ in clrmeta.Meta(m).refs()}
        except (ValueError, struct.error, IndexError, KeyError): pass
    rsp += [f'--root:{aname(refs[n + ".dll"])}' for n in sorted(named) if n + '.dll' in refs]
    # WPF loads its theme by name when the first window is made (PresentationFramework.<theme>: classic when the
    # system has no visual styles, Aero2 and the rest otherwise); a compiled program has only what was compiled in
    if 'presentationframework' in named or any('presentationframework.dll' == os.path.basename(m).lower() for m in mine):
        # nothing references a theme assembly, so the closure never brings one in: they come from the Windows pack
        themes = sorted(x for n, x in wnames.items() if n.startswith('presentationframework.'))
        rsp += [f'-r:{x}' for x in themes if x not in refs.values()]
        rsp += [f'--root:{aname(x)}' for x in themes]
        if themes: print('daisynet: WPF themes compiled in: ' + ', '.join(os.path.basename(x)[22:-4] for x in themes))
    open(f'{work}/{name}.{arch}.rsp', 'w').write('\n'.join(rsp) + '\n')
    # the compile is the slow step (25 minutes for Greenshot): its output is kept by the hash of everything it reads
    # (every assembly's bytes, the directives files, the options, the compiler) and reused when a conversion is made
    # again with none of that changed: a fix to DAISY's Windows layer then costs a link (tools/buildcache.py)
    import buildcache  # noqa: PLC0415
    parts = ['ilc 1', ('file', ilc), arch]
    for x in rsp:
        m = re.match(r'(-r:|--rdxml:|--substitution:|--directpinvokelist:|--exportsfile:|-o:)?(.*)$', x)
        pre, v = m.group(1) or '', m.group(2)
        if pre in ('-o:', '--exportsfile:'): parts.append(pre)          # where it writes, not what it reads
        elif os.path.isfile(v): parts += [pre, ('file', v)]
        else: parts.append(x.replace(work, '<work>'))
    ck = buildcache.key(*parts)
    kept = {'program.o': f'{work}/{name}.{arch}.o', 'exports': f'{work}/{name}.exports', 'aotwarn.txt': f'{work}/aotwarn.{arch}.txt'}
    if buildcache.get('ilc', ck, kept):
        print(f'daisynet: {arch}: the compiled program reused (no assembly, directive or option changed since it was compiled; cache key {ck[:12]})')
    else:
        r = subprocess.run([ilc, f'@{work}/{name}.{arch}.rsp'], capture_output=True, text=True)
        if r.returncode and 'IL1013' in r.stdout + r.stderr and any('comstubs.xml' in x for x in rsp):
            print('daisynet: ilc could not read the COM stub list; building without it')
            rsp = [x for x in rsp if 'comstubs.xml' not in x]; open(f'{work}/{name}.{arch}.rsp', 'w').write('\n'.join(rsp) + '\n')
            r = subprocess.run([ilc, f'@{work}/{name}.{arch}.rsp'], capture_output=True, text=True)
        warns = [l for l in (r.stdout + r.stderr).splitlines() if re.search(r'warning IL[23]\d{3}', l)]
        open(f'{work}/aotwarn.{arch}.txt', 'w').write('\n'.join(warns) + '\n')
        if warns:
            codes = collections.Counter(re.search(r'warning (IL\d+)', l).group(1) for l in warns)
            print(f'daisynet: {len(warns)} reflection sites the compiler could not prove ({", ".join(f"{c} {k}" for k, c in codes.most_common(6))}) -> {work}/aotwarn.{arch}.txt')
        errs = [l for l in (r.stdout + r.stderr).splitlines() if ' error ' in l or l.startswith('Error')]
        if r.returncode: sys.exit(f'daisynet: ilc failed ({r.returncode}) for {arch}:\n' + '\n'.join(errs[:20] or (r.stdout + r.stderr).splitlines()[-20:]))
        buildcache.put('ilc', ck, kept)
    sdk, fwn = tgt + '/sdk', tgt + '/framework'
    rt = [f'{sdk}/libbootstrapperdll.o', f'{sdk}/libRuntime.WorkstationGC.a', f'{sdk}/libeventpipe-disabled.a',
          f'{sdk}/libstdc++compat.a'] + [f'{fwn}/{x}.a' for x in NATIVE]
    # DAISY's Windows-path translation (w64/netpath.c) defines the System.Native path functions; .NET's own are renamed
    r = subprocess.run(['nm', '-gU', '-arch', arch] + wobjs, capture_output=True, text=True)
    wrapped = {l.split()[-1][1:] for l in r.stdout.splitlines() if l.split() and l.split()[-1].startswith('_SystemNative_')}
    rt = [private_copy(x, set(alias) | wrapped, work, arch) for x in rt]
    # -no_deduplicate: identical functions keep their own names, so a crash report or a sample names the method
    # Apple's current linker: the classic one stops on the fixups table a program with COM wrappers has
    # ("unexpected bindingNone in ___external_CommonFixupsTable_references")
    mobj, entries = local_entries(f'{work}/{name}.{arch}.o', work, arch)
    link = ['/usr/bin/clang', '-arch', arch, '-Wl,-no_deduplicate', mobj, '-o', out,
            '-exported_symbols_list', f'{work}/{name}.exports'] + rt + wobjs + entries
    for f in ('GSS', 'Cocoa', 'Metal', 'QuartzCore', 'IOSurface', 'OpenGL', 'AudioToolbox', 'CoreAudio', 'GameController'): link += ['-framework', f]
    link += ["-Wl,-rpath,@executable_path", '-ldl', '-lobjc', '-lswiftCore', '-lswiftFoundation', '-lz', '-licucore',
             '-lm', '-L/usr/lib/swift', '-framework', 'CoreFoundation', '-framework', 'CryptoKit',
             '-framework', 'Foundation', '-framework', 'Security']
    open(f'{work}/link.{arch}.sh', 'w').write(' '.join(shlex.quote(x) for x in link) + '\n')   # to re-link by hand
    r = subprocess.run(link, capture_output=True, text=True)
    if r.returncode:
        msg = r.stdout + r.stderr; lines = [l for l in msg.splitlines() if not l.startswith('    __')]   # ld's segment map is noise
        sys.exit(f'daisynet: link failed for {arch}:\n' + '\n'.join(lines)[-4000:])
    if natives: place_natives(natives, os.path.dirname(os.path.abspath(out)), arch)
    print(f'daisynet: {arch}: {len(mine)} program assemblies, {len(refs)} framework assemblies -> {out}')


# A single-file .NET program: the apphost carries a bundle (the program's assemblies, the runtime's, its other files)
# after its own code. The apphost marks it with a 32-byte signature; the 8 bytes before it hold the bundle header's
# offset (0 in a plain apphost). Header: major, minor, file count, bundle id, then (2.0+) deps.json and
# runtimeconfig.json offsets and sizes and flags; each entry: offset, size, (6.0+) compressed size, type, path.
BUNDLE_SIG = bytes.fromhex('8b1202b96a612038727b930214d7a03213f5b9e6efae3318ee3b2dce24b36aae')


def unbundle(exe, outdir):
    d = open(exe, 'rb').read(); i = d.find(BUNDLE_SIG)
    if i < 8: return None
    hdr = struct.unpack_from('<q', d, i - 8)[0]
    if hdr <= 0 or hdr >= len(d): return None
    def s7(o):   # a 7-bit length-prefixed UTF-8 string
        n = sh = 0
        while True:
            b = d[o]; o += 1; n |= (b & 0x7f) << sh; sh += 7
            if b < 0x80: break
        return d[o:o + n].decode('utf-8'), o + n
    major, minor, count = struct.unpack_from('<IIi', d, hdr); o = hdr + 12
    _, o = s7(o)
    if major >= 2: o += 8 * 5
    import zlib
    os.makedirs(outdir, exist_ok=True); names = []
    for _ in range(count):
        off, size = struct.unpack_from('<qq', d, o); o += 16
        csize = 0
        if major >= 6: csize = struct.unpack_from('<q', d, o)[0]; o += 8
        o += 1   # type: 1 assembly, 2 native library, 3 deps.json, 4 runtimeconfig.json, 5 symbols
        path, o = s7(o)
        raw = d[off:off + (csize or size)]
        if csize: raw = zlib.decompress(raw, -15)   # DeflateStream: raw deflate
        dst = os.path.normpath(os.path.join(outdir, path.replace('\\', '/')))
        if not dst.startswith(os.path.abspath(outdir)): continue   # a path that climbs out of the folder is not written
        os.makedirs(os.path.dirname(dst), exist_ok=True); open(dst, 'wb').write(raw); names.append(path)
    print(f'daisynet: single-file bundle {major}.{minor}: {len(names)} files unpacked')
    return names


def selftest():
    """The game-route decisions on synthetic assembly metadata, one named arm each; everything written goes to a
    temporary folder. Real assemblies (an XNA game, MonoGame WindowsDX) are the main build's test, not this one's."""
    import shutil, tempfile, xml.etree.ElementTree as ET   # noqa: PLC0415
    fails = []
    def arm(name, ok, got=''):
        print(('ok    ' if ok else 'FAIL  ') + name + (f'   [{got}]' if got else '')); ok or fails.append(name)
    X4 = '4.0.0.0'
    def xna_refs(v=X4): return [('mscorlib', X4), ('Microsoft.Xna.Framework', v), ('Microsoft.Xna.Framework.Game', v), ('Microsoft.Xna.Framework.Graphics', v)]
    r = game_route({'/g/Game.exe': ('Game', '1.0.0.0', xna_refs()), '/g/Microsoft.Xna.Framework.dll': ('Microsoft.Xna.Framework', X4, [('mscorlib', X4)])})
    arm('an XNA 4.0 game takes the FNA route and its shipped XNA file leaves the build', r['kind'] == 'xna' and r['drop'] == ['/g/Microsoft.Xna.Framework.dll'] and not r['refuse'], f"{r['kind']} {r['drop']}")
    r = game_route({'/g/Game.exe': ('Game', '1.0.0.0', xna_refs('3.1.0.0'))})
    arm('an XNA 3.1 game takes the FNA route (no refusal), saying netfix lists what 4.0 removed', r['kind'] == 'xna' and not r['refuse'] and '3.1.0.0' in r['why'], r['why'])
    mgdx = ('MonoGame.Framework', '3.8.1.303', [('System.Runtime', '6.0.0.0'), ('SharpDX', '4.0.1.0'), ('SharpDX.Direct3D11', '4.0.1.0')])
    sdx = ('SharpDX', '4.0.1.0', [('System.Runtime', '6.0.0.0')]); sd11 = ('SharpDX.Direct3D11', '4.0.1.0', [('SharpDX', '4.0.1.0')])
    game = ('Game', '1.0.0.0', [('System.Runtime', '6.0.0.0'), ('MonoGame.Framework', '3.8.1.303')])
    r = game_route({'/g/Game.dll': game, '/g/MonoGame.Framework.dll': mgdx, '/g/SharpDX.dll': sdx, '/g/SharpDX.Direct3D11.dll': sd11})
    arm('MonoGame WindowsDX 3.8.1 swaps to DesktopGL; MonoGame and SharpDX leave the build', r['kind'] == 'monogame-dx' and r['version'] == '3.8.1.303'
        and sorted(r['drop']) == ['/g/MonoGame.Framework.dll', '/g/SharpDX.Direct3D11.dll', '/g/SharpDX.dll'], f"{r['kind']} {sorted(r['drop'])}")
    r = game_route({'/g/Game.dll': (game[0], game[1], game[2] + [('SharpDX.Direct3D11', '4.0.1.0')]), '/g/MonoGame.Framework.dll': mgdx, '/g/SharpDX.dll': sdx, '/g/SharpDX.Direct3D11.dll': sd11})
    arm("a WindowsDX game whose own code calls SharpDX keeps it, onto DAISY's Direct3D 11", r['kind'] is None and not r['refuse'] and 'Game' in r['why'] and 'Direct3D 11' in r['why'], r['why'])
    r = game_route({'/g/Game.dll': game, '/g/MonoGame.Framework.dll': ('MonoGame.Framework', '3.8.1.303', [('System.Runtime', '6.0.0.0'), ('System.Memory', '6.0.0.0')])})
    arm('MonoGame DesktopGL keeps its own MonoGame.Framework.dll', r['kind'] == 'monogame-gl' and r['drop'] == [], f"{r['kind']} {r['drop']}")
    r = game_route({'/g/Game.exe': game, '/g/MonoGame.Framework.dll': ('MonoGame.Framework', '3.6.0.1625', [('mscorlib', X4), ('SharpDX', '4.0.1.0')])})
    arm("MonoGame before 3.7 is swapped for the kit's nearest DesktopGL build", r['kind'] == 'monogame-dx' and not r['refuse'] and r['why'].startswith('MonoGame 3.6.0.1625'), r['why'])
    r = game_route({'/g/Game.exe': game, '/g/MonoGame.Framework.dll': ('MonoGame.Framework', '3.7.1.189', [('mscorlib', X4), ('OpenTK', '1.1.0.0')])})
    arm("MonoGame WindowsGL (OpenTK) is swapped for the kit's DesktopGL build, OpenTK dropped", r['kind'] == 'monogame-dx' and not r['refuse'] and any('opentk' in x.lower() for x in r['drop']) or (r['kind'] == 'monogame-dx' and 'OpenTK' in r['why']), r)
    r = game_route({'/g/Game.exe': ('Game', '1.0.0.0', [('mscorlib', X4), ('FNA', '24.12.0.0')]), '/g/FNA.dll': ('FNA', '24.12.0.0', [('mscorlib', X4)])})
    arm('a game that ships FNA.dll keeps it and takes the FNA natives', r['kind'] == 'fna' and r['version'] == '24.12.0.0' and r['drop'] == [], f"{r['kind']} {r['version']}")
    r = game_route({'/g/KeePass.exe': ('KeePass', '2.57.0.0', [('mscorlib', X4), ('System.Windows.Forms', X4), ('System.Drawing', X4)])})
    arm('a WinForms program takes no game route (negative control)', r == {'kind': None, 'version': '', 'drop': [], 'why': '', 'refuse': ''}, str(r))
    r = game_route({'/g/Microsoft.Xna.Framework.Game.dll': ('Microsoft.Xna.Framework.Game', X4, [('Microsoft.Xna.Framework', X4)])})
    arm('XNA\'s own files referencing each other do not make a program an XNA game', r['kind'] is None, str(r['kind']))

    t = tempfile.mkdtemp(prefix='daisynet-selftest-')
    try:
        for v in ('3.8.0.1641', '3.8.1.1', '3.8.1.303', '3.8.2.9999'):
            os.makedirs(f'{t}/monogame/{v}/osx')
            if v != '3.8.2.9999': open(f'{t}/monogame/{v}/MonoGame.Framework.dll', 'w').close()   # a folder without the assembly
        def pm(v): return os.path.basename(pick_monogame(t, v) or '-')
        arm('pick_monogame: the same build when the kit has it', pm('3.8.1.303') == '3.8.1.303', pm('3.8.1.303'))
        arm('pick_monogame: else the newest of the same x.y.z', pm('3.8.1.400') == '3.8.1.303', pm('3.8.1.400'))
        arm('pick_monogame: else the newest of the same x.y, never a folder without the assembly', pm('3.8.2.1105') == '3.8.1.303', pm('3.8.2.1105'))
        arm('pick_monogame: none of the line -> None', pick_monogame(t, '3.7.1.189') is None, pm('3.7.1.189'))

        ft = {'Microsoft.Xna.Framework.Content.ListReader`1', 'Microsoft.Xna.Framework.Content.ArrayReader`1',
              'Microsoft.Xna.Framework.Content.EnumReader`1', 'Microsoft.Xna.Framework.Vector3'}
        n = xnb_rdxml(ft, [('Game', 'Game.Kind'), ('Game', 'Game.Map/Tile')], f'{t}/x.rd.xml')
        body = open(f'{t}/x.rd.xml').read() if n else ''
        names = [e.get('Name') for e in ET.fromstring(body).iter('{http://schemas.microsoft.com/netfx/2013/01/metadata}Type')] if body else []
        arm('xnb_rdxml: valid XML, every directive a Type with a name', n > 0 and len(names) == n, f'{n} directives, {len(names)} parsed')
        arm('xnb_rdxml: ListReader over FNA\'s Vector3 and over object (shared code) are asked for',
            'Microsoft.Xna.Framework.Content.ListReader`1[[Microsoft.Xna.Framework.Vector3,FNA]]' in names
            and 'Microsoft.Xna.Framework.Content.ListReader`1[[System.Object,System.Private.CoreLib]]' in names)
        arm('xnb_rdxml: a reader or a value type FNA does not define is never written (ilc stops on one)',
            not any('NullableReader' in x or 'Vector4' in x or 'DictionaryReader' in x for x in names))
        arm('xnb_rdxml: EnumReader per program enum, nested names with +', 'Microsoft.Xna.Framework.Content.EnumReader`1[[Game.Map+Tile,Game]]' in names)
        arm('xnb_rdxml: nothing written when FNA defines no reader', xnb_rdxml(set(), [], f'{t}/y.rd.xml') == 0 and not os.path.exists(f'{t}/y.rd.xml'))

        plan, keys = native_plan({'kind': 'xna', 'version': '4.0'}, t)
        got = {os.path.basename(s): n for s, n in plan}
        arm('native_plan: FNA\'s four libraries under FNA.dll.config\'s macOS names, plus lib<Import>.dylib',
            got == {'libSDL2-2.0.0.dylib': ['libSDL2-2.0.0.dylib', 'libSDL2.dylib'], 'libFNA3D.0.dylib': ['libFNA3D.0.dylib', 'libFNA3D.dylib'],
                    'libFAudio.0.dylib': ['libFAudio.0.dylib', 'libFAudio.dylib'], 'libtheorafile.dylib': ['libtheorafile.dylib']}, str(got))
        arm('native_plan: the DllImport names they serve leave the "DAISY has no function" report',
            keys == {modkey('SDL2'), modkey('FNA3D'), modkey('FAudio'), modkey('libtheorafile')} == {'sdl2', 'fna3d', 'faudio', 'libtheorafile'}, str(sorted(keys)))
        arm('native_plan: a plain .NET program carries none', native_plan({'kind': None}, t) == ([], set()))

        # place_natives refuses a file with no code for the chip; a real universal library is placed with its alias
        os.makedirs(f'{t}/k/osx'); os.makedirs(f'{t}/out')
        open(f'{t}/k/osx/libFake.dylib', 'w').write('not a library')
        try: place_natives([(f'{t}/k/osx/libFake.dylib', ['libFake.dylib'])], f'{t}/out', 'arm64'); refused = ''
        except SystemExit as e: refused = str(e)
        arm('place_natives: a library without arm64 code is refused by name', 'has no arm64 code' in refused and not os.path.exists(f'{t}/out/libFake.dylib'), refused[-80:])
        real = sorted(glob.glob('/Applications/Xcode*.app/Contents/Developer/usr/lib/libxcrun.dylib'))
        if real:
            shutil.copy2(real[0], f'{t}/k/osx/libSDL2-2.0.0.dylib')
            for ar in ('x86_64', 'arm64'): place_natives([(f'{t}/k/osx/libSDL2-2.0.0.dylib', ['libSDL2-2.0.0.dylib', 'libSDL2.dylib'])], f'{t}/out', ar)
            arm('place_natives: copied once for both chips, the alias a link to it',
                os.path.isfile(f'{t}/out/libSDL2-2.0.0.dylib') and os.readlink(f'{t}/out/libSDL2.dylib') == 'libSDL2-2.0.0.dylib')
        else: print('UNKNOWN place_natives positive arm: no universal library on this Mac to place')

        # apply_route on files: XNA's own file leaves, the kit's FNA and FNA.NetStub join and are the homes
        os.makedirs(f'{t}/k/fna')
        for x in ('FNA.dll', 'FNA.NetStub.dll'): open(f'{t}/k/fna/{x}', 'w').close()
        m2, x2, h2 = apply_route({'kind': 'xna', 'drop': ['/g/Microsoft.Xna.Framework.dll']}, ['/g/Game.exe'], ['/g/Microsoft.Xna.Framework.dll'], f'{t}/k')
        arm('apply_route xna: FNA + FNA.NetStub compiled and listed as homes, XNA gone',
            m2 == ['/g/Game.exe', f'{t}/k/fna/FNA.dll', f'{t}/k/fna/FNA.NetStub.dll'] and x2 == [] and h2 == m2[1:], f'{m2} {x2}')
        try: apply_route({'kind': 'xna', 'drop': []}, ['/g/Game.exe'], [], f'{t}/none'); stopped = ''
        except SystemExit as e: stopped = str(e)
        arm('apply_route xna: a kit without FNA stops and names fnalibs.sh', 'fnalibs.sh' in stopped, stopped[-70:])
        m3, _, _ = apply_route({'kind': 'monogame-dx', 'version': '3.8.1.303', 'drop': ['/g/MonoGame.Framework.dll', '/g/SharpDX.dll']},
                               ['/g/Game.dll', '/g/MonoGame.Framework.dll', '/g/SharpDX.dll'], [], t)
        arm('apply_route monogame-dx: the kit\'s DesktopGL MonoGame of that version replaces the game\'s', m3 == ['/g/Game.dll', f'{t}/monogame/3.8.1.303/MonoGame.Framework.dll'], str(m3))
    finally:
        shutil.rmtree(t, ignore_errors=True)
    print(f'daisynet selftest: {len(fails)} failed' + (': ' + '; '.join(fails) if fails else ''))
    return 1 if fails else 0


def main():
    if sys.argv[1:2] == ['--selftest']: sys.exit(selftest())
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--kit', required=True); ap.add_argument('--exe', required=True); ap.add_argument('--out', required=True)
    ap.add_argument('--arch', default='universal', choices=['x86_64', 'arm64', 'universal']); ap.add_argument('--work'); ap.add_argument('--fetch', action='store_true', help='download the compiler kit into --kit if it is missing'); ap.add_argument('--gap', action='store_true', help='only report what the program uses that .NET 8 lacks'); ap.add_argument('--fnalibs', help='the game kit tools/fnalibs.sh made (default <kit>/fnalibs, or DAISY_FNALIBS)')
    a = ap.parse_args()
    if not clr(a.exe):
        # a single-file program: its assemblies come out of the bundle, the program's own one is named after the exe
        ub = os.path.abspath(a.work or a.out + '.work') + '/bundle'
        names = unbundle(a.exe, ub)
        if names:
            main_dll = os.path.splitext(os.path.basename(a.exe))[0] + '.dll'
            hit = [n for n in names if os.path.basename(n).lower() == main_dll.lower()]
            if not hit: sys.exit(f'daisynet: the bundle in {a.exe} has no {main_dll}')
            a.exe = os.path.join(ub, hit[0])
    if not clr(a.exe): sys.exit(f'daisynet: {a.exe} is not a .NET program')
    if not ilonly(a.exe): sys.exit(f'daisynet: {a.exe} is mixed-mode C++/CLI: its native half goes through the native route')
    arches = ['x86_64', 'arm64'] if a.arch == 'universal' else [a.arch]
    if a.fetch: fetch(os.path.abspath(a.kit), arches)
    if len(arches) == 1: return build(a, arches[0], a.out)
    for x in arches: build(a, x, f'{a.out}.{x}')
    r = subprocess.run(['lipo', '-create', '-output', a.out] + [f'{a.out}.{x}' for x in arches], capture_output=True, text=True)
    if r.returncode: sys.exit('daisynet: lipo: ' + r.stderr.strip())
    for x in arches: os.remove(f'{a.out}.{x}')
    print('daisynet: universal ->', a.out)


if __name__ == '__main__':
    main()
