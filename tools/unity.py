#!/usr/bin/env python3
"""unity.py: what a Windows Unity game is made of, read from its files, for the ahead-of-time route (docs/UNITY.md).

  unity.py detect <game folder or exe> [--json]   Unity version, scripting backend, Mono flavour, bits, the route
  unity.py mono-names <UnityPlayer.dll or exe>    every mono_* function the engine takes from its Mono runtime
  unity.py boundary <X_Data/Managed> [--engine UnityPlayer.dll] [--json]
                                                  the managed code's native edges: internal calls, P/Invokes, their
                                                  argument shapes, and the assemblies that make code while running
  unity.py --selftest

Nothing here downloads, builds or runs anything; it reads files. tools/unity_aot.sh calls `detect --json` first.
"""
import sys; sys.dont_write_bytecode = True   # no .pyc cache: it records the folder the tools ran from
import glob, json, os, re, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import clrmeta   # ECMA-335 metadata reader shared with daisynet/intake (stdlib only)

# ---------------------------------------------------------------------------------------------------------------
# PE files: machine, version strings, imports. A reader of its own (pe2mac's needs capstone, which a detection pass
# must not depend on).

def pe_head(d):
    """(machine, is64, sections, data directory offset) of a PE image, or None when it is not one"""
    if len(d) < 0x40 or d[:2] != b'MZ': return None
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    if pe + 24 > len(d) or d[pe:pe + 4] != b'PE\0\0': return None
    mach = struct.unpack_from('<H', d, pe + 4)[0]; o = pe + 24; is64 = struct.unpack_from('<H', d, o)[0] == 0x20b
    n = struct.unpack_from('<H', d, pe + 6)[0]; so = o + struct.unpack_from('<H', d, pe + 20)[0]
    secs = [struct.unpack_from('<IIII', d, so + 40 * i + 8) for i in range(n)]
    return mach, is64, secs, o + (112 if is64 else 96)

def _off(secs, rva):
    return next((rva - va + ro for vs, va, rs, ro in secs if va <= rva < va + max(vs, rs)), None)

def bits_of(path):
    """32 or 64 from the PE machine field (0x14c i386, 0x8664 x86-64, 0xaa64 arm64); None when unreadable"""
    try:
        with open(path, 'rb') as f: h = pe_head(f.read(4096))
    except OSError: return None
    return None if not h else {0x14c: 32, 0x8664: 64, 0xaa64: 64}.get(h[0])

def version_strings(d):
    """StringFileInfo values a Unity binary carries ('Unity Version' = '2021.3.9f1_ad3870b89536'). Read by key from
    the UTF-16 resource text: the value follows its key, padded to 4 bytes, and ends at a UTF-16 NUL."""
    out = {}
    for k in ('Unity Version', 'ProductVersion', 'FileVersion', 'ProductName', 'CompanyName'):
        kb = k.encode('utf-16le') + b'\0\0'; j = d.find(kb)
        if j < 0: continue
        p = (j + len(kb) + 3) & ~3   # the value starts on the next 4-byte boundary (resources are 4-aligned in the file)
        while p + 1 < len(d) and d[p:p + 2] == b'\0\0': p += 2
        e = p
        while e + 1 < len(d) and d[e:e + 2] != b'\0\0' and e - p < 256: e += 2
        v = d[p:e].decode('utf-16le', 'replace').strip()
        if v: out[k] = v
    return out

def pe_imports(d):
    """[(dll, name)] from the import directory; ordinals come back as '#n'"""
    h = pe_head(d)
    if not h: return []
    mach, is64, secs, dd = h; rva = struct.unpack_from('<I', d, dd + 8)[0]; p = _off(secs, rva) if rva else None; out = []
    while p is not None and p + 20 <= len(d):
        oft, _, _, nm, ft = struct.unpack_from('<IIIII', d, p); p += 20
        if not nm or _off(secs, nm) is None: break
        o = _off(secs, nm); dll = d[o:d.index(b'\0', o)].decode('latin-1'); t = _off(secs, oft or ft)
        w = 8 if is64 else 4
        while t is not None and t + w <= len(d):
            e = struct.unpack_from('<Q' if is64 else '<I', d, t)[0]; t += w
            if not e: break
            if e >> (63 if is64 else 31): out.append((dll, '#%d' % (e & 0xffff)))
            else:
                q = _off(secs, e & 0x7fffffff)
                if q is not None: out.append((dll, d[q + 2:d.index(b'\0', q + 2)].decode('latin-1')))
    return out

# mono_* and the fork's own unity_mono_* (UnityPlayer asks for both; a unity_mono_ name it cannot find stops the engine
# with "Failed to load mono")
MONO_NAME = re.compile(rb'(?<![A-Za-z0-9_])((?:unity_)?mono_[a-z0-9_]{2,80})\0')

def mono_names(path):
    """the Mono embedding functions an engine binary uses. UnityPlayer.dll (2017.2 and later) loads its runtime with
    LoadLibrary and asks GetProcAddress for each name, so the names are plain strings, not imports; an older player
    exe may import some directly from mono.dll. Both are collected."""
    d = open(path, 'rb').read()
    names = {m.group(1).decode() for m in MONO_NAME.finditer(d)}
    names |= {n for dll, n in pe_imports(d) if dll.lower().startswith('mono') and not n.startswith('#')}
    return sorted(names)

# the embedding functions whose arguments carry code addresses of the engine (Windows convention) into the runtime,
# or which call back into the engine: each needs a written adapter in the bridge, not a generated pass-through
CALLBACK_FNS = {
    'mono_add_internal_call': 'icall pointer: bound to its generated thunk by name (boundary census)',
    'mono_dl_fallback_register': 'load/symbol/close callbacks: the bridge registers its own, which resolve through w64',
    'mono_dl_fallback_unregister': 'pairs with the above',
    'mono_set_find_plugin_callback': 'plug-in path callback (engine code)',
    'mono_trace_set_log_handler': 'log callback (engine code)',
    'mono_unity_set_vprintf_func': 'vprintf callback; va_list differs between the Windows and Mac conventions',
    'mono_install_unhandled_exception_hook': 'exception callback (engine code)',
    'mono_profiler_install': 'profiler shutdown callback', 'mono_profiler_install_gc': 'gc event callbacks',
    'mono_profiler_create': 'profiler handle', 'mono_profiler_set_events': 'event mask for the callbacks above',
    'mono_profiler_set_coverage_filter_callback': 'coverage filter callback',
    'mono_profiler_get_coverage_data': 'per-entry callback', 'mono_profiler_get_all_coverage_data': 'per-entry callback',
    'mono_stack_walk': 'per-frame callback', 'mono_stack_walk_no_il': 'per-frame callback',
    'mono_assembly_foreach': 'per-assembly callback', 'mono_unity_class_for_each': 'per-class callback',
    'mono_unity_gc_heap_foreach': 'per-heap-section callback', 'mono_unity_gc_handles_foreach_get_target': 'per-handle callback',
    'mono_unity_domain_mempool_chunk_foreach': 'per-chunk callback', 'mono_unity_root_domain_mempool_chunk_foreach': 'per-chunk callback',
    'mono_unity_assembly_mempool_chunk_foreach': 'per-chunk callback', 'mono_unity_image_set_mempool_chunk_foreach': 'per-chunk callback',
    'mono_unity_liveness_allocate_struct': 'liveness register/filter callbacks',
    'mono_unity_liveness_calculation_from_root': 'uses the callbacks above', 'mono_unity_liveness_calculation_from_statics': 'uses the callbacks above',
    'mono_unity_install_unitytls_interface': 'a table of the engine\'s TLS functions the runtime calls (unitytls.h in the fork)',
    'mono_unity_capture_memory_snapshot': 'snapshot walks engine-owned memory',
    'mono_install_assembly_preload_hook': 'assembly preload callback', 'mono_install_assembly_search_hook': 'assembly search callback',
    'mono_install_assembly_refonly_preload_hook': 'refonly preload callback', 'mono_runtime_set_pending_exception': '',
}

# ---------------------------------------------------------------------------------------------------------------
# Detection

VER = re.compile(rb'(20[1-3]\d\.\d{1,2}\.\d{1,3}[abfpx]\d{1,3}|[345]\.\d\.\d{1,2}[abfp]\d{1,3})')

def parse_version(s):
    """'2021.3.9f1' -> (2021, 3, 9); None when it does not read as a Unity version"""
    m = re.match(r'(\d+)\.(\d+)\.(\d+)', s or '')
    return tuple(int(x) for x in m.groups()) if m else None

def find_game(p):
    """(folder, exe, data folder) for a game folder or one of its programs: X.exe beside X_Data (intake.py's rule)"""
    p = os.path.abspath(p)
    if os.path.isfile(p):
        d = os.path.dirname(p); dat = os.path.splitext(p)[0] + '_Data'
        return d, p, dat if os.path.isdir(dat) else None
    for dat in sorted(glob.glob(os.path.join(glob.escape(p), '*_Data'))):
        exe = dat[:-5] + '.exe'
        if os.path.isfile(exe): return p, exe, dat
    return p, None, None

def unity_version(folder, exe, data):
    """(version, changeset, where it was read). The engine binary's own version resource names the exact build;
    the data files' serialized header carries the version string the editor wrote; the player exe of Unity 5 and
    earlier (no UnityPlayer.dll) has it in its resource."""
    for b in (os.path.join(folder, 'UnityPlayer.dll'), exe):
        if b and os.path.isfile(b):
            vs = version_strings(open(b, 'rb').read())
            v = vs.get('Unity Version')
            if v:
                ver, _, cs = v.partition('_'); return ver, cs or None, os.path.basename(b) + ' (Unity Version)'
    if data:
        for n in ('globalgamemanagers', 'mainData', 'data.unity3d', 'level0', 'sharedassets0.assets'):
            q = os.path.join(data, n)
            if os.path.isfile(q):
                with open(q, 'rb') as f: m = VER.search(f.read(1 << 16))
                if m: return m.group(1).decode(), None, n
    for b in (os.path.join(folder, 'UnityPlayer.dll'), exe):
        if b and os.path.isfile(b):
            fv = version_strings(open(b, 'rb').read()).get('FileVersion') or ''
            m = re.match(r'(\d{4}\.\d+\.\d+)', fv)
            if m: return m.group(1), None, os.path.basename(b) + ' (FileVersion, no build letter)'
    return None, None, None

def corlib_profile(managed):
    """the class library profile from mscorlib's own version: 4.0.0.0 = .NET 4.x (MonoBleedingEdge), 2.0.0.0 = the
    old 3.5 profile of the legacy runtime"""
    p = os.path.join(managed, 'mscorlib.dll')
    try: r = clrmeta.Meta(p).row(0x20, 1); return '%d.%d.%d.%d' % tuple(r[1:5])
    except Exception: return None

# a legacy-runtime game (Unity 5 to 2018) runs on this MBE fork branch: its configure output is shipped
# (tools/unity_autogen) and its class library is built with it (unity_aot.sh classlibs)
LEGACY_MBE_BRANCH = 'unity-2021.3-mbe'
LEGACY_BCL = 'unityjit-win32'
# what a 2.0/3.5-profile game ships that the 4.x library replaces: the framework's own assemblies, known by their
# public key tokens (ECMA, Microsoft, Mono's own). A game's other assemblies (UnityEngine, its scripts and plug-ins) stay.
FRAMEWORK_KEYS = {'b77a5c561934e089', 'b03f5f7f11d50a3a', '31bf3856ad364e35', '0738eb9f132ed756', 'cc7b13ffcd2ddd51'}

def legacy_bcl(managed, profile, out=None):
    """the 4.x class library under a legacy game's scripts: every assembly of the profile that the game's own
    assemblies reach (by reference, transitively from mscorlib and each non-framework assembly), the game's 2.0
    copies of those replaced. Returns (replace, add, keep): names replaced, names added from the profile, game names
    kept. With out, the result is written there (the game's own assemblies copied beside the profile's)."""
    game = {os.path.basename(f)[:-4].lower(): f for f in glob.glob(os.path.join(glob.escape(managed), '*.dll'))}
    prof = {os.path.basename(f)[:-4].lower(): f for f in glob.glob(os.path.join(glob.escape(profile), '*.dll'))}
    def refs(f):
        try: return [n.lower() for n, _ in clrmeta.Meta(f).refs()]
        except Exception: return []
    def framework(f):
        try:
            m = clrmeta.Meta(f); r = m.row(0x20, 1); key = m.blob(r[6]) if len(r) > 6 else b''
            import hashlib
            tok = hashlib.sha1(key).digest()[-8:][::-1].hex() if key else ''
            return tok in FRAMEWORK_KEYS or m.name().lower() == 'mscorlib'
        except Exception: return False
    own = {n for n, f in game.items() if not (n in prof and framework(f))}
    need, todo = set(), ['mscorlib'] + [r for n in sorted(own) for r in refs(game[n])]
    while todo:
        n = todo.pop()
        if n in need or n in own or n not in prof: continue
        need.add(n); todo += refs(prof[n])
    replace = sorted(n for n in need if n in game); add = sorted(n for n in need if n not in game)
    if out:
        os.makedirs(out, exist_ok=True)
        import shutil
        for n in own: shutil.copy2(game[n], os.path.join(out, os.path.basename(game[n])))
        for n in need: shutil.copy2(prof[n], os.path.join(out, os.path.basename(prof[n])))
    return replace, add, sorted(own)

def fork_branches(ver, legacy=False):
    """branches of Unity-Technologies/mono to try, best first. The runtime must be the one the game's own class
    libraries (Managed/mscorlib.dll) were built against: corlib's internal calls are matched by name and signature
    at startup, so a neighbouring branch can refuse to load it. unity_aot.sh checks each against `git ls-remote`.
    legacy: the old runtime (Mono 2.6 era, .NET 3.5 profile), one branch per Unity minor version (unity-5.6,
    unity-2017.4, ...); the -mbe branches of those years are the other runtime."""
    v = parse_version(ver)
    if legacy:
        if not v: return ['unity-2017.4', 'unity-5.6']
        a, b, _ = v
        out = [f'unity-{a}.{b}', f'unity-{a}.{b}-staging'] + (['unity-2017.4'] if a in (2017, 2018) else ['unity-5.6'] if a == 5 else [])
        return list(dict.fromkeys(out))
    if not v: return ['unity-master']
    a, b, _ = v
    return [f'unity-{a}.{b}-mbe', f'unity-{a}.{b}', f'unity-{a}-mbe', 'unity-master']

def detect(path):
    folder, exe, data = find_game(path)
    r = {'folder': folder, 'exe': exe and os.path.basename(exe), 'data': data and os.path.basename(data), 'unity': False}
    player = os.path.join(folder, 'UnityPlayer.dll')
    if not data and not os.path.isfile(player):
        r['route'] = 'none'; r['why'] = 'not a Unity game (no X_Data beside X.exe, no UnityPlayer.dll)'; return r
    r['unity'] = True
    ver, cs, src = unity_version(folder, exe, data)
    r.update(version=ver, changeset=cs, version_from=src)
    r['bits'] = bits_of(player) or (exe and bits_of(exe))
    managed = data and os.path.join(data, 'Managed')
    # the scripting backend: IL2CPP ships the game's code already compiled (GameAssembly.dll beside the exe, the
    # metadata in X_Data/il2cpp_data); Mono ships IL in X_Data/Managed and a runtime that JIT-compiles it
    il2cpp = os.path.isfile(os.path.join(folder, 'GameAssembly.dll')) or bool(data and os.path.isdir(os.path.join(data, 'il2cpp_data')))
    mbe = [q for q in ('MonoBleedingEdge/EmbedRuntime/mono-2.0-bdwgc.dll', 'MonoBleedingEdge/EmbedRuntime/mono-2.0-sgen.dll') if os.path.isfile(os.path.join(folder, q))]
    legacy = [q for q in ((data and os.path.join(os.path.basename(data), 'Mono/mono.dll')), (data and os.path.join(os.path.basename(data), 'Mono/EmbedRuntime/mono.dll')), 'Mono/EmbedRuntime/mono.dll') if q and os.path.isfile(os.path.join(folder, q))]
    if il2cpp:
        r.update(backend='il2cpp', route='native', why='IL2CPP: the game code is already machine code in GameAssembly.dll, rewritten like any DLL (daisy64.py); nothing runs as IL and nothing is compiled while running')
        return r
    if not (mbe or legacy):
        r.update(backend='unknown', route='refuse', why='a Unity game with neither GameAssembly.dll nor a Mono runtime beside it')
        return r
    r['backend'] = 'mono'; r['runtime_dll'] = (mbe or legacy)[0]
    r['flavour'] = 'bleedingedge' if mbe else 'legacy'
    r['managed'] = managed and os.path.relpath(managed, folder)
    asm = sorted(glob.glob(os.path.join(glob.escape(managed), '*.dll'))) if managed and os.path.isdir(managed) else []
    r['assemblies'] = len(asm); r['corlib'] = corlib_profile(managed) if asm else None
    if os.path.isfile(player): r['engine'] = 'UnityPlayer.dll'
    elif exe: r['engine'] = os.path.basename(exe)   # before 2017.2 the engine is the player exe itself
    r['branches'] = fork_branches(ver, legacy=r['flavour'] == 'legacy')
    v = parse_version(ver)
    if not asm:
        r.update(route='refuse', why=f'no IL assemblies in {r["managed"]}'); return r
    if r['bits'] == 32 and r['flavour'] == 'legacy':
        # a 32-bit legacy engine: the MBE fork as a 32-bit Windows runtime (below), with the 4.x class library, and in
        # X_Data/Mono/mono.dll (the name the legacy engine loads) DAISY's legacy shim (tools/unity_legacy32.py): it
        # passes every function straight on to mono-2.0-bdwgc.dll and answers the legacy ones MBE lacks or changed
        r.update(route='aot', target='win32', arches=['x86_64', 'arm64'], runtime='mbe', branches=[LEGACY_MBE_BRANCH], bcl=LEGACY_BCL,
                 why=f'Unity Mono, legacy runtime, 32-bit: the {LEGACY_MBE_BRANCH} fork built as a 32-bit Windows runtime with its 4.x class library, every image a 32-bit Windows DLL, the legacy engine joined to it by a shim mono.dll, all rewritten with the engine by the 32-bit route')
        return r
    if r['bits'] == 32:
        # a 32-bit engine keeps runtime pointers in 32-bit fields and reads managed objects with the 32-bit layout
        # (an 8-byte object header, array data at 16): no 64-bit runtime can sit under it. The runtime is the same
        # fork built as a 32-bit Windows DLL (mingw, its JIT and interpreter compiled out) with every image a 32-bit
        # Windows DLL, all rewritten ahead of time with the engine by DAISY's 32-bit route (tools/build.py): one
        # pointer width and one calling convention throughout, no bridge. The 32-bit layer stops threads for the
        # collector and reads their registers on both arches (runtime/k32_core.c, runtime/arm64/glue.c pe2_guest_regs).
        r.update(route='aot', target='win32', arches=['x86_64', 'arm64'],
                 why='Unity Mono, 32-bit: the fork is built as a 32-bit Windows runtime and its images as 32-bit Windows DLLs (full ahead-of-time, no JIT, no interpreter), rewritten with the engine by the 32-bit route')
        return r
    r['target'] = 'mac'
    if r['flavour'] == 'legacy':
        # The legacy engine (Unity 5 to 2018 on Mono 2.6) is given the MonoBleedingEdge runtime instead: Mono 2.6 has
        # no arm64 code generator and cannot cross-compile, while the MBE fork runs natively on both Mac arches and
        # already carries the game's engine API (the engine resolves 215 runtime functions; 206 are MBE's under the
        # same name, the other 9 and the few whose arguments changed are answered by the bridge, unity_gen.py LEGACY).
        # The game's 2.0-profile class library is replaced by the fork's own 4.x (unityjit, Windows flavour, as the
        # Windows players of Unity 2018+ ship it): the scripts' references to mscorlib 2.0, System 2.0 and System.Core
        # 3.5 are remapped by the runtime to 4.0, as Unity's own upgrade of the scripting runtime did.
        r.update(route='aot', arches=['x86_64', 'arm64'], runtime='mbe', branches=[LEGACY_MBE_BRANCH], bcl=LEGACY_BCL,
                 why=f'Unity Mono, legacy runtime (Unity 5 to 2018): the scripts run on the MonoBleedingEdge runtime ({LEGACY_MBE_BRANCH}) with its 4.x class library, every assembly compiled ahead of time, both Mac arches')
        return r
    arches = ['x86_64']
    # the fork gained an arm64 macOS port with Unity's Apple silicon editor (2020.2); before that it has none
    if v and v >= (2020, 2, 0): arches.append('arm64')
    r['arches'] = arches
    r.update(route='aot', why='Unity Mono (MonoBleedingEdge): every assembly in Managed is compiled ahead of time with the matching Unity Mono fork; the runtime is that fork built for the Mac with its JIT compiled out' +
             ('' if 'arm64' in arches else '; arm64 needs the fork\'s Apple silicon port, which arrived in 2020.2 (Intel only until it is back-ported)'))
    return r

# ---------------------------------------------------------------------------------------------------------------
# The managed code's native edges. Every call between the AOT-compiled managed code (Mac convention) and the engine
# or a plug-in DLL (Windows convention: rewritten code on x86-64, lifted code on arm64) crosses a thunk made at build
# time from the method's signature. The census says how many there are, their argument shapes, and which ones a
# thunk cannot be made for from the metadata alone.
#
# A shape is the return then the arguments: i integer or pointer, f float, d double, v void, sN:cc a value type of N
# bytes passed by value (one letter per 8 bytes: f when that 8 bytes holds only floating point, else i; this is what
# the System V classification needs, the Windows convention needs only N), then ~fK or ~dK when the value type is
# K (at most 4) floats or K doubles and nothing else (arm64 passes such a homogeneous aggregate in s/d registers, any
# other one of 16 bytes or less in x registers), mN a value type over 16 bytes, @[shape] a delegate with its Invoke
# shape (a P/Invoke argument the native side calls back; @[?] when its signature is not decidable), ? not decidable.

PRIM = {0x02: (1, 'i'), 0x03: (2, 'i'), 0x04: (1, 'i'), 0x05: (1, 'i'), 0x06: (2, 'i'), 0x07: (2, 'i'), 0x08: (4, 'i'),
        0x09: (4, 'i'), 0x0a: (8, 'i'), 0x0b: (8, 'i'), 0x0c: (4, 'f'), 0x0d: (8, 'd'), 0x18: (8, 'i'), 0x19: (8, 'i')}

class Unknown(Exception): pass

class Census:
    def __init__(self, managed):
        self.metas = {}
        for p in sorted(glob.glob(os.path.join(glob.escape(managed), '*.dll'))):
            try: m = clrmeta.Meta(p)
            except Exception: continue
            self.metas[m.name() or os.path.splitext(os.path.basename(p))[0]] = m
        self._lay = {}

    def resolve(self, m, tag, i, depth=0):
        """(meta, TypeDef row) for a TypeDefOrRef coded index, following TypeRefs and type forwarders across the
        folder's assemblies"""
        if depth > 8: raise Unknown('type forward loop')
        if tag == 0: return m, i
        if tag != 1: raise Unknown('type spec')
        nm = m.typename(1, i); asm = m._scope(i)
        if asm is None: raise Unknown('type ref without an assembly: ' + nm)
        o = self.metas.get(asm)
        if o is None: raise Unknown(f'{nm} lives in {asm}, which is not in the folder')
        t = o.types().get(nm)
        if t: return o, t
        fw = o.forwards().get(nm.split('/')[0])
        if fw and fw in self.metas:
            o2 = self.metas[fw]; t = o2.types().get(nm)
            if t: return o2, t
        raise Unknown(f'{nm} not found in {asm}')

    def basename(self, m, ti):
        r = m.row(0x02, ti); ext = r[3]; tag, i = ext & 3, ext >> 2
        if not i: return None
        if tag == 0: return m.typename(0, i)
        if tag == 1: return m.typename(1, i)
        return None

    def is_delegate(self, m, ti, depth=0):
        b = self.basename(m, ti)
        if b in ('System.MulticastDelegate', 'System.Delegate'): return True
        if not b or depth > 6 or b == 'System.Object': return False
        r = m.row(0x02, ti); ext = r[3]
        try: m2, t2 = self.resolve(m, ext & 3, ext >> 2)
        except Unknown: return False
        return self.is_delegate(m2, t2, depth + 1)

    def fields(self, m, ti):
        """the instance fields of TypeDef ti: (field row, signature blob)"""
        n2 = m.rows[0x02]; s = m.row(0x02, ti)[4]; e = m.row(0x02, ti + 1)[4] if ti < n2 else m.rows.get(0x04, 0) + 1
        return [(k, m.blob(m.row(0x04, k)[2])) for k in range(s, e) if not m.row(0x04, k)[0] & 0x10]

    def layout(self, m, ti, depth=0):
        """(size, alignment, [(offset, size, kind)]) of a value type, leaves flattened; enums are their underlying type"""
        key = (id(m), ti)
        if key in self._lay: return self._lay[key]
        if depth > 12: raise Unknown('value type nesting too deep')
        if self.basename(m, ti) == 'System.Enum':
            for k, sig in self.fields(m, ti):
                sz, _, lv = self.member(m, sig, depth); kind = lv[0][2]
                self._lay[key] = (sz, sz, [(0, sz, kind)]); return self._lay[key]
            raise Unknown('enum without value__')
        flags = m.row(0x02, ti)[0]; explicit = (flags & 0x18) == 0x10
        # auto layout (0) is treated as sequential: Mono lays out value types in declaration order either way
        pack, csize = 0, 0
        for k in range(1, m.rows.get(0x0f, 0) + 1):
            pk, cs, par = m.row(0x0f, k)
            if par == ti: pack, csize = pk, cs
        offs = {}
        if explicit:
            for k in range(1, m.rows.get(0x10, 0) + 1):
                o, fld = m.row(0x10, k); offs[fld] = o
        leaves, off, align = [], 0, 1
        for k, sig in self.fields(m, ti):
            fs, fa, fl = self.member(m, sig, depth)
            a = min(fa, pack) if pack else fa; align = max(align, a)
            if explicit:
                if k not in offs: raise Unknown('explicit layout without an offset')
                off_k = offs[k]
            else:
                off = (off + a - 1) // a * a; off_k = off; off += fs
            leaves += [(off_k + lo, ls, lk) for lo, ls, lk in fl]
        end = max([o + s for o, s, _ in leaves] + [off, 0])
        size = max((end + align - 1) // align * align, csize, 1)
        self._lay[key] = (size, align, leaves); return self._lay[key]

    def member(self, m, sig, depth):
        """(size, alignment, leaves) of one field from its signature blob"""
        b = sig; p = 1
        while b[p] in (0x1f, 0x20): p += 1; p = self._skip_tok(b, p)   # custom modifiers
        e = b[p]
        if e in PRIM: s, k = PRIM[e]; return s, s, [(0, s, k)]
        if e in (0x0e, 0x0f, 0x12, 0x14, 0x1c, 0x1d, 0x1b): return 8, 8, [(0, 8, 'i')]
        if e == 0x11:
            tag, i = self._tok(b, p + 1); m2, t2 = self.resolve(m, tag, i)
            s, a, lv = self.layout(m2, t2, depth + 1); return s, a, lv
        if e == 0x15:
            if b[p + 1] == 0x12: return 8, 8, [(0, 8, 'i')]
            raise Unknown('generic value type field')
        raise Unknown('field type %#x' % e)

    @staticmethod
    def _tok(b, p):
        x = b[p]
        if x & 0x80 == 0: v = x
        elif x & 0xc0 == 0x80: v = (x & 0x3f) << 8 | b[p + 1]
        else: v = (x & 0x1f) << 24 | b[p + 1] << 16 | b[p + 2] << 8 | b[p + 3]
        return v & 3, v >> 2

    @staticmethod
    def _skip_tok(b, p):
        x = b[p]; return p + (1 if x & 0x80 == 0 else 2 if x & 0xc0 == 0x80 else 4)

    def shape(self, m, sigblob, pinvoke=False, drop_this=False):
        """the shape string of a method signature blob (see the comment above the class)"""
        b = sigblob; p = [0]
        def u():
            x = b[p[0]]
            if x & 0x80 == 0: p[0] += 1; return x
            if x & 0xc0 == 0x80: v = (x & 0x3f) << 8 | b[p[0] + 1]; p[0] += 2; return v
            v = (x & 0x1f) << 24 | b[p[0] + 1] << 16 | b[p[0] + 2] << 8 | b[p[0] + 3]; p[0] += 4; return v
        def skip():   # consume one type without classifying it
            e = u()
            if e in (0x0f, 0x10, 0x1d, 0x45): skip()
            elif e in (0x11, 0x12): u()
            elif e in (0x13, 0x1e): u()
            elif e == 0x14: skip(); u(); [u() for _ in range(u())]; [u() for _ in range(u())]
            elif e == 0x15: u(); u(); [skip() for _ in range(u())]
            elif e in (0x1f, 0x20): u(); skip()
            elif e == 0x1b: raise Unknown('function pointer')
        def ty():
            e = u()
            if e == 0x01: return 'v'
            if e in PRIM: return PRIM[e][1]
            if e in (0x0e, 0x1c): return 'i'
            if e in (0x0f, 0x10, 0x1d): skip(); return 'i'
            if e == 0x14: skip(); u(); [u() for _ in range(u())]; [u() for _ in range(u())]; return 'i'
            if e in (0x1f, 0x20): u(); return ty()
            if e == 0x45: return ty()
            if e == 0x12:
                v = u(); tag, i = v & 3, v >> 2
                if pinvoke:
                    try:
                        m2, t2 = self.resolve(m, tag, i)
                        if self.is_delegate(m2, t2): return '@[' + (self.delegate_shape(m2, t2) or '?') + ']'
                    except Unknown: pass
                return 'i'
            if e == 0x11:
                v = u(); tag, i = v & 3, v >> 2
                m2, t2 = self.resolve(m, tag, i); s, a, lv = self.layout(m2, t2)
                if len(lv) == 1 and lv[0][1] == s and self.basename(m2, t2) == 'System.Enum': return lv[0][2]
                if s > 16: return 'm%d' % s
                cls = ''.join('f' if all(k in 'fd' for o, z, k in lv if c * 8 <= o < c * 8 + 8) and any(c * 8 <= o < c * 8 + 8 for o, z, k in lv) else 'i' for c in range((s + 7) // 8))
                hfa = ''
                kinds = {k for o, z, k in lv}
                if len(lv) <= 4 and len(kinds) == 1 and kinds <= {'f', 'd'} and len(lv) * (4 if 'f' in kinds else 8) == s: hfa = '~%s%d' % (kinds.pop(), len(lv))
                return 's%d:%s%s' % (s, cls, hfa)
            if e == 0x15:
                k = u(); u(); [skip() for _ in range(u())]
                if k == 0x12: return 'i'
                raise Unknown('generic value type by value')
            if e == 0x1b: raise Unknown('function pointer')
            raise Unknown('type %#x (generic parameter or typed reference)' % e)
        cc = u()
        if cc & 0x10: u()   # generic method: its arity
        n = u(); ret = ty(); ps = (['i'] if cc & 0x20 and not drop_this else []) + [ty() for _ in range(n)]
        return ret + '(' + ''.join(ps) + ')'

    def delegate_shape(self, m, ti):
        """the shape of a delegate type's Invoke method: what the native side calls"""
        n2 = m.rows[0x02]; s = m.row(0x02, ti)[5]; e = m.row(0x02, ti + 1)[5] if ti < n2 else m.rows.get(0x06, 0) + 1
        for k in range(s, e):
            r = m.row(0x06, k)
            if m.s(r[3]) == 'Invoke':
                try:
                    return self.shape(m, m.blob(r[4]), pinvoke=True, drop_this=True)   # the native side calls it without the delegate object
                except (Unknown, IndexError): return None
        return None

    def method_type(self, m, mi):
        nt = m.rows.get(0x02, 0); lo, hi = 1, nt
        while lo < hi:   # the TypeDef whose method list starts at or before mi (method lists are in order)
            mid = (lo + hi + 1) // 2
            if m.row(0x02, mid)[5] <= mi: lo = mid
            else: hi = mid - 1
        return lo

    def delegates(self, skip):
        """[(assembly, 'Ns.Outer/D', Invoke shape)] for every non-generic delegate type of the assemblies skip() does not
        name, and {assembly: number of references} to Marshal.GetFunctionPointerForDelegate / GetDelegateForFunctionPointer
        (the calls whose pointers the runtime hands to the bridge, docs/UNITY.md 4.5)"""
        out, users = [], {}
        for an, m in self.metas.items():
            if skip(an): continue
            for asm, tn, mem in m.memberrefs():
                if tn == 'System.Runtime.InteropServices.Marshal' and mem in ('GetFunctionPointerForDelegate', 'GetDelegateForFunctionPointer'):
                    users[an] = users.get(an, 0) + 1
            for ti in range(1, m.rows.get(0x02, 0) + 1):
                tn = m.typename(0, ti)
                if '`' in tn: continue   # generic: Mono marshals no generic delegate
                try:
                    if not self.is_delegate(m, ti): continue
                except (Unknown, IndexError): continue
                out.append((an, tn, self.delegate_shape(m, ti) or '?'))
        return out, users

    def run(self):
        icalls, pinv, emit, unknown = [], [], {}, []
        for an, m in self.metas.items():
            for asm, tn in m.typerefs():
                if tn.startswith('System.Reflection.Emit.'): emit.setdefault(an, set()).add(tn)
            imap = {}
            for k in range(1, m.rows.get(0x1c, 0) + 1):
                fl, fwd, nm, sc = m.row(0x1c, k)
                if fwd & 1: imap[fwd >> 1] = (m.s(m.row(0x1a, sc)[0]), m.s(nm))
            for mi in range(1, m.rows.get(0x06, 0) + 1):
                r = m.row(0x06, mi); impl, flags = r[1], r[2]
                internal = impl & 0x1000; pinvoke = flags & 0x2000
                if not (internal or pinvoke): continue
                ti = self.method_type(m, mi); name = m.typename(0, ti) + '::' + m.s(r[3])
                try: sh = self.shape(m, m.blob(r[4]), pinvoke=bool(pinvoke))
                except (Unknown, IndexError) as e: sh = '?'; unknown.append((an, name, str(e)))
                if internal: icalls.append((an, name, sh))
                elif mi in imap: pinv.append((an, name, imap[mi][0], imap[mi][1], sh))
        return icalls, pinv, {k: sorted(v) for k, v in emit.items()}, unknown

# the class libraries Unity ships beside the game (the runtime's own profile): their internal calls are the runtime's
# (Mac code, no thunk) and their P/Invokes pick the platform at run time (libc and CoreFoundation on a Mac)
FRAMEWORK = re.compile(r'^(mscorlib|netstandard|System(\..*)?|Mono\..*|Microsoft\..*|I18N(\..*)?|Novell\..*|Accessibility|SMDiagnostics)$')

def boundary(managed, engine=None):
    cen = Census(managed)
    icalls, pinv, emit, unknown = cen.run()
    dels, ftn_users = cen.delegates(lambda a: bool(FRAMEWORK.match(a)))
    # the internal calls the engine registers (mono_add_internal_call with a name string in UnityPlayer.dll): these
    # are the Windows-convention ones that get a thunk. The rest belong to the runtime itself.
    reg = None
    if engine:
        reg = {m.group(1).decode() for m in re.finditer(rb'([A-Za-z_][A-Za-z0-9_.`/<>]*::[A-Za-z_.][A-Za-z0-9_.`<>]*)\0', open(engine, 'rb').read())}
    shapes = {}
    for x in icalls: shapes[x[2]] = shapes.get(x[2], 0) + 1
    for x in pinv: shapes[x[4]] = shapes.get(x[4], 0) + 1
    mods = {}
    for x in pinv: mods[x[2]] = mods.get(x[2], 0) + 1
    fw = lambda a: bool(FRAMEWORK.match(a))
    r = {}
    if reg is not None:
        eng = [x for x in icalls if x[1] in reg]; eshapes = {}
        for x in eng: eshapes[x[2]] = eshapes.get(x[2], 0) + 1
        r = {'engine_icalls_registered': len(reg), 'engine_icalls_declared_here': len(eng),
             'engine_icall_shapes': len(eshapes), 'engine_icalls_undecided': sum(1 for x in eng if x[2] == '?'),
             'engine_icall_names_without_declaration': len(reg - {x[1] for x in icalls})}
    r.update({'game_pinvokes': [x[:5] for x in pinv if not fw(x[0])],
              'emit_users_outside_framework': {k: v for k, v in emit.items() if not fw(k)}})
    return {**r, 'icalls': len(icalls), 'icalls_outside_framework': sum(1 for x in icalls if not fw(x[0])), 'pinvokes': len(pinv), 'pinvoke_modules': mods,
            'shapes': len(shapes), 'top_shapes': sorted(shapes.items(), key=lambda kv: -kv[1])[:25],
            'undecided': len(unknown), 'undecided_examples': unknown[:20],
            'delegate_pinvokes': sum(1 for x in pinv if '@' in x[4]),
            'delegate_types_outside_framework': len(dels), 'marshal_function_pointer_users': ftn_users, '_delegates': dels,
            'emit_users': emit, '_icalls': icalls, '_pinvokes': pinv}

# ---------------------------------------------------------------------------------------------------------------
# Self-test: synthetic game folders (no real game needed), and a synthetic signature through the shape reader.

def selftest():
    import tempfile, shutil
    ok = [0, 0]
    def arm(name, cond, got):
        ok[0 if cond else 1] += 1; print(('ok    ' if cond else 'FAIL  ') + name + ('' if cond else f'   (got {got!r})'))
    def pe(path, machine=0x8664, strings=b'', ver=None):
        """a minimal PE: MZ, e_lfanew, PE signature, machine, an optional header of the right magic, no sections;
        a version resource's text appended as UTF-16 (version_strings reads it by key, like the real resource)"""
        d = bytearray(0x200); d[:2] = b'MZ'; struct.pack_into('<I', d, 0x3c, 0x80); d[0x80:0x84] = b'PE\0\0'
        struct.pack_into('<HH', d, 0x84, machine, 0); struct.pack_into('<H', d, 0x80 + 20, 0xf0)
        struct.pack_into('<H', d, 0x98, 0x20b if machine != 0x14c else 0x10b)
        if ver:
            k = 'Unity Version'.encode('utf-16le') + b'\0\0'
            while len(d) % 4: d += b'\0'   # String header (6 bytes) at a 4-byte boundary, then the key
            d += b'\0' * 6 + k; d += b'\0' * ((-len(d)) % 4); d += ver.encode('utf-16le') + b'\0\0'
        d += strings; os.makedirs(os.path.dirname(path), exist_ok=True); open(path, 'wb').write(bytes(d))
    def touch(path, data=b''):
        os.makedirs(os.path.dirname(path), exist_ok=True); open(path, 'wb').write(data)
    T = tempfile.mkdtemp(prefix='unity-selftest-')
    try:
        # 1. Unity 2021 Mono, 64-bit, MonoBleedingEdge: the AOT route, both arches
        g = os.path.join(T, 'Roach'); pe(g + '/Roach.exe'); pe(g + '/UnityPlayer.dll', ver='2021.3.9f1_ad3870b89536',
            strings=b'\0mono_jit_init_version\0mono_runtime_invoke\0mono_add_internal_call\0not_mono_x\0')
        pe(g + '/MonoBleedingEdge/EmbedRuntime/mono-2.0-bdwgc.dll'); touch(g + '/Roach_Data/Managed/Assembly-CSharp.dll', b'MZ')
        r = detect(g)
        arm('a MonoBleedingEdge game reads as Unity Mono on the ahead-of-time route', (r['backend'], r['flavour'], r['route']) == ('mono', 'bleedingedge', 'aot'), r)
        arm('the exact build comes from UnityPlayer.dll (2021.3.9f1, changeset ad3870b89536)', (r['version'], r['changeset']) == ('2021.3.9f1', 'ad3870b89536'), (r['version'], r['changeset']))
        arm('2021.3 gets both Mac arches', r.get('arches') == ['x86_64', 'arm64'], r.get('arches'))
        arm('64-bit from the PE machine field', r['bits'] == 64, r['bits'])
        arm('the fork branch tried first is unity-2021.3-mbe', r['branches'][0] == 'unity-2021.3-mbe', r['branches'])
        arm('detect from the exe path finds the same game', detect(g + '/Roach.exe')['version'] == '2021.3.9f1', detect(g + '/Roach.exe'))
        n = mono_names(g + '/UnityPlayer.dll')
        arm('mono_* names are read from the engine\'s strings, and only whole names', n == ['mono_add_internal_call', 'mono_jit_init_version', 'mono_runtime_invoke'], n)
        # 2. IL2CPP: GameAssembly.dll beside the exe; the native route, never refused
        g = os.path.join(T, 'Il'); pe(g + '/Il.exe'); pe(g + '/UnityPlayer.dll', ver='2022.3.10f1_aaa'); pe(g + '/GameAssembly.dll'); touch(g + '/Il_Data/il2cpp_data/Metadata/global-metadata.dat')
        r = detect(g)
        arm('an IL2CPP game takes the native route (GameAssembly.dll rewritten like any DLL)', (r['backend'], r['route']) == ('il2cpp', 'native'), r)
        # 3. a Mono game whose Managed folder also holds an assembly NAMED GameAssembly.dll stays Mono
        g = os.path.join(T, 'Named'); pe(g + '/Named.exe'); pe(g + '/UnityPlayer.dll', ver='2021.3.9f1_x'); pe(g + '/MonoBleedingEdge/EmbedRuntime/mono-2.0-bdwgc.dll')
        touch(g + '/Named_Data/Managed/GameAssembly.dll', b'MZ'); touch(g + '/Named_Data/Managed/Assembly-CSharp.dll', b'MZ')
        arm('an IL assembly called GameAssembly.dll inside Managed does not make the game IL2CPP', detect(g)['backend'] == 'mono', detect(g))
        # 4. 2019.4: Intel only until the fork's arm64 port is back-ported
        g = os.path.join(T, 'Old'); pe(g + '/Old.exe'); pe(g + '/UnityPlayer.dll', ver='2019.4.40f1_ffc62b691db5'); pe(g + '/MonoBleedingEdge/EmbedRuntime/mono-2.0-bdwgc.dll'); touch(g + '/Old_Data/Managed/a.dll', b'MZ')
        r = detect(g); arm('2019.4 Mono: x86_64 only, and the reason is said', r.get('arches') == ['x86_64'] and 'arm64' in r['why'], r)
        # 5. legacy Mono (Unity 5: no UnityPlayer.dll, X_Data/Mono/mono.dll, version from the data files): the legacy fork, Intel
        g = os.path.join(T, 'Five'); pe(g + '/Five.exe'); touch(g + '/Five_Data/Mono/mono.dll', b'MZ'); touch(g + '/Five_Data/Managed/a.dll', b'MZ')
        touch(g + '/Five_Data/mainData', b'\0' * 20 + b'5.6.7f1\0' + b'\0' * 20)
        r = detect(g)
        arm('legacy Mono (Unity 5.6, version read from mainData) runs on the MBE runtime and its 4.x library, both Mac arches',
            (r['route'], r['flavour'], r['version'], r.get('target'), r.get('arches'), r['branches'], r.get('runtime'), r.get('bcl')) == ('aot', 'legacy', '5.6.7f1', 'mac', ['x86_64', 'arm64'], [LEGACY_MBE_BRANCH], 'mbe', LEGACY_BCL), r)
        # 6. 32-bit MonoBleedingEdge: the fork built as a 32-bit Windows runtime, rewritten with the engine
        g = os.path.join(T, 'ThirtyTwo'); pe(g + '/ThirtyTwo.exe', machine=0x14c); pe(g + '/UnityPlayer.dll', machine=0x14c, ver='2019.4.1f1_x'); pe(g + '/MonoBleedingEdge/EmbedRuntime/mono-2.0-bdwgc.dll', machine=0x14c); touch(g + '/ThirtyTwo_Data/Managed/a.dll', b'MZ')
        r = detect(g); arm('32-bit Unity Mono takes the 32-bit Windows runtime route (target win32), both Mac arches', (r['route'], r['bits'], r.get('target'), r.get('arches')) == ('aot', 32, 'win32', ['x86_64', 'arm64']), r)
        g = os.path.join(T, 'OldThirtyTwo'); pe(g + '/Old32.exe', machine=0x14c); touch(g + '/Old32_Data/Mono/mono.dll', b'MZ'); touch(g + '/Old32_Data/Managed/a.dll', b'MZ')
        r = detect(g); arm('a 32-bit game on the legacy runtime takes the 32-bit Windows route on MBE with the 4.x library',
            (r['route'], r['bits'], r.get('target'), r.get('runtime'), r.get('bcl'), r['branches']) == ('aot', 32, 'win32', 'mbe', LEGACY_BCL, [LEGACY_MBE_BRANCH]), r)
        # 7. version from globalgamemanagers when the engine binary carries none
        g = os.path.join(T, 'Ggm'); pe(g + '/Ggm.exe'); pe(g + '/UnityPlayer.dll'); pe(g + '/MonoBleedingEdge/EmbedRuntime/mono-2.0-bdwgc.dll'); touch(g + '/Ggm_Data/Managed/a.dll', b'MZ')
        touch(g + '/Ggm_Data/globalgamemanagers', b'\0' * 48 + b'2020.3.48f1\0' + b'\0' * 16)
        r = detect(g); arm('version from globalgamemanagers when the engine has no version resource', r['version'] == '2020.3.48f1' and r['version_from'] == 'globalgamemanagers', r)
        # 8. not Unity at all
        g = os.path.join(T, 'Plain'); pe(g + '/Plain.exe')
        arm('a plain program is not Unity', detect(g)['route'] == 'none', detect(g))
        # 9. Mono game with an empty Managed folder: refused, not passed on with nothing to compile
        g = os.path.join(T, 'Empty'); pe(g + '/Empty.exe'); pe(g + '/UnityPlayer.dll', ver='2021.3.1f1_x'); pe(g + '/MonoBleedingEdge/EmbedRuntime/mono-2.0-bdwgc.dll'); os.makedirs(g + '/Empty_Data/Managed')
        arm('a Mono game with no assemblies is refused', detect(g)['route'] == 'refuse', detect(g))
        # 10. the shape reader on hand-made signatures, with a stand-in resolver for value types
        c = Census.__new__(Census); c.metas = {}; c._lay = {}
        class FakeMeta: pass
        fm = FakeMeta()
        vec3 = (12, 4, [(0, 4, 'f'), (4, 4, 'f'), (8, 4, 'f')]); quat = (16, 4, [(0, 4, 'f'), (4, 4, 'f'), (8, 4, 'f'), (12, 4, 'f')])
        mixed = (16, 8, [(0, 8, 'i'), (8, 4, 'f')]); big = (64, 4, [(o, 4, 'f') for o in range(0, 64, 4)])
        lay = {1: vec3, 2: quat, 3: mixed, 4: big}
        c.resolve = lambda m, tag, i, depth=0: (m, i)
        c.layout = lambda m, ti, depth=0: lay[ti]
        c.basename = lambda m, ti: 'System.ValueType'
        c.is_delegate = lambda m, ti, depth=0: ti == 9
        c.delegate_shape = lambda m, ti: 'v(if)'
        # default call, 3 params: (float, int32, ref Vector3) -> void
        arm('void(float, int, ref Vector3) reads v(fii)', c.shape(fm, bytes([0x00, 3, 0x01, 0x0c, 0x08, 0x10, 0x11, 1 << 2])) == 'v(fii)', c.shape(fm, bytes([0x00, 3, 0x01, 0x0c, 0x08, 0x10, 0x11, 1 << 2])))
        s = c.shape(fm, bytes([0x20, 1, 0x11, 1 << 2, 0x11, 2 << 2]))
        arm('instance Vector3 F(Quaternion) reads s12:ff~f3(is16:ff~f4): this first; both float-only aggregates carry their arm64 class', s == 's12:ff~f3(is16:ff~f4)', s)
        s = c.shape(fm, bytes([0x00, 2, 0x0d, 0x11, 3 << 2, 0x11, 4 << 2]))
        arm('a pointer+float struct classifies per 8 bytes (if) and a 64-byte struct goes to memory', s == 'd(s16:ifm64)', s)
        s = c.shape(fm, bytes([0x00, 1, 0x08, 0x12, 9 << 2]), pinvoke=True)
        arm('a delegate argument of a P/Invoke carries its Invoke shape: i(@[v(if)])', s == 'i(@[v(if)])', s)
        try: c.shape(fm, bytes([0x00, 1, 0x08, 0x13, 0])); bad = False
        except Unknown: bad = True
        arm('a generic parameter is undecidable from metadata and says so (never guessed)', bad, 'no Unknown raised')
    finally:
        shutil.rmtree(T, ignore_errors=True)
    print(f'unity.py selftest: {ok[0]} ok, {ok[1]} failed')
    return ok[1] == 0

def main(a):
    if not a or a[0] in ('-h', '--help'): print(__doc__); return 0
    if a[0] == '--selftest': return 0 if selftest() else 1
    js = '--json' in a; a = [x for x in a if x != '--json']
    if a[0] == 'detect' and len(a) == 2:
        r = detect(a[1])
        if js: print(json.dumps(r, indent=1))
        else:
            for k, v in r.items(): print(f'{k}: {v}')
        return 0 if r['route'] in ('aot', 'native') else 2
    if a[0] == 'legacy-bcl' and len(a) in (3, 4):   # <game Managed> <profile dir> [<out dir>]
        rp, ad, kp = legacy_bcl(a[1], a[2], a[3] if len(a) == 4 else None)
        print(json.dumps(dict(replace=rp, add=ad, keep=kp))); return 0
    if a[0] == 'mono-names' and len(a) == 2:
        for n in mono_names(a[1]):
            print(n + ('\t' + CALLBACK_FNS[n] if n in CALLBACK_FNS else ''))
        return 0
    if a[0] == 'boundary' and len(a) in (2, 4):
        r = boundary(a[1], a[3] if len(a) == 4 and a[2] == '--engine' else None)
        if js: print(json.dumps({k: v for k, v in r.items()}, indent=1, default=list))
        else:
            for k, v in r.items():
                if not k.startswith('_'): print(f'{k}: {v}')
        return 0
    print(__doc__); return 1

if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
