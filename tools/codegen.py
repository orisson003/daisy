#!/usr/bin/env python3
"""codegen.py: programs that make machine code while they run (docs/CODEGEN.md).

DAISY runs only code it rewrote ahead of time. A program that writes machine code at run time (a JIT) either gets its
generator swapped for one that runs on the Mac, keeps a generator that falls back to an interpreter when it gets no
code memory, or stops by name. This tool decides which, per program folder, and builds the parts of the first:

  codegen.py scan <folder>                 one JSON line: every generator found, its version and the route (decide())
  codegen.py bridge <lua dll> <out.c>      the LuaJIT bridge for that DLL's exports (tools/luajit_bridge.c + forwarders)
  codegen.py build-luajit <arch> <dir>     the Mac LuaJIT (pinned source, JIT compiled out) as <dir>/libluajit-daisy.dylib
  codegen.py --selftest                    named arms

The decision table (docs/CODEGEN.md):
  LuaJIT 2.1 DLL, the game's bytecode (if any) loadable by the Mac's 2.1 (GC64), no FFI binding Windows functions
      -> swap: the Mac build of LuaJIT 2.1 with LUAJIT_DISABLE_JIT, the game's Lua C API calls bridged to it
  LuaJIT 2.0, or bytecode the Mac build cannot load, or FFI on Windows functions
      -> lift: the game's own lua51.dll is rewritten like its other code; its JIT gets no code memory (VirtualAlloc
         refused, w64/k32.c) and LuaJIT runs Lua in its interpreter
  LuaJIT in a Linux package -> lift: its code memory is never placed in reach of its code (linux/lx_sys.c), so its
      JIT fails to allocate and LuaJIT stays in its interpreter
  CEF / Chromium (libcef.dll) -> the Mac's Chromium Embedded Framework of the same version, when the CEF C API bridge
      exists for that version; until then left out by name (the program runs without its browser views), with the
      version and the Mac framework it would take
  PCRE2/SLJIT JIT -> lift: the JIT gets no code memory and the library falls back to its interpreter, as on a CPU
      without JIT support
  any other generator (V8, SpiderMonkey, asmjit, Xbyak, LLVM, Mono/CoreCLR JIT, HotSpot, emulator dynarecs, hooking
      libraries) -> stop by name when it asks for executable memory, naming the library and the generator
"""
import sys; sys.dont_write_bytecode = True
import os, re, json, struct, hashlib, shutil, subprocess, tempfile

H = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# ---------------------------------------------------------------- generators by their bytes
# (name, patterns, goes on when refused code memory). The patterns are strings each generator's own code carries; one
# hit names it. Kept specific: a library that only mentions a name is not counted twice. A hooking library goes on too:
# MinHook and Detours report a failed trampoline allocation and the program runs without that hook (a crash reporter,
# an overlay, an input or frame limiter); in a lifted program a hook could not take effect anyway, since the bytes it
# patches are not what runs.
GENERATORS = [
    ('LuaJIT', (b'LuaJIT 2.',), True),
    ('PCRE2 JIT', (b'pcre2_jit_compile', b'PCRE2 JIT'), True),
    ('SLJIT', (b'SLJIT', b'sljit_generate_code'), True),
    ('V8 (Chromium, Node.js)', (b'v8::internal', b'V8 is running', b'--jitless'), False),
    ('Chromium Embedded Framework', (b'cef_initialize', b'libcef'), False),
    ('SpiderMonkey', (b'js::jit::', b'SpiderMonkey'), False),
    ('JavaScriptCore', (b'JavaScriptCore',), False),
    ('asmjit', (b'asmjit::', b'AsmJit'), False),
    ('Xbyak', (b'xbyak', b'Xbyak'), False),
    ('LLVM', (b'LLVM ERROR', b'llvm::'), False),
    ('Mono JIT', (b'mono_jit_init', b'Mono JIT compiler'), False),
    ('CoreCLR JIT', (b'clrjit.dll', b'coreclr_initialize'), False),
    ('Java HotSpot', (b'Java HotSpot', b'JVM_CreateJavaVM'), False),
    ('emulator dynarec', (b'dynarec', b'Dynarec', b'recompiler'), False),
    ('function hooking (MinHook, Detours)', (b'MH_CreateHook', b'DetourAttach', b'DetourTransactionBegin'), True),
]


def generator_in(data):
    """(name, falls back) of the first generator whose strings data holds, or None"""
    for name, pats, fb in GENERATORS:
        if any(p in data for p in pats): return name, fb
    return None


# ---------------------------------------------------------------- PE facts (no rewriter needed: pe64 is heavy)
def pe_exports_imports(path):
    """(machine, exports, {dll: [names]}) of a PE file, read directly; (None, [], {}) when it is not one"""
    try: b = open(path, 'rb').read()
    except OSError: return None, [], {}
    if b[:2] != b'MZ' or len(b) < 0x40: return None, [], {}
    pe = struct.unpack_from('<I', b, 0x3c)[0]
    if b[pe:pe + 4] != b'PE\0\0': return None, [], {}
    mach, nsec = struct.unpack_from('<HH', b, pe + 4); osz = struct.unpack_from('<H', b, pe + 20)[0]
    opt = pe + 24; magic = struct.unpack_from('<H', b, opt)[0]
    dd = opt + (112 if magic == 0x20b else 96)
    secs = []
    for k in range(nsec):
        s = pe + 24 + osz + 40 * k
        vs, va, rs, rp = struct.unpack_from('<IIII', b, s + 8)
        secs.append((va, max(vs, rs), rp))
    def off(rva):
        for va, n, rp in secs:
            if va <= rva < va + n: return rp + rva - va
        return None
    def cstr(o):
        e = b.find(b'\0', o); return b[o:e].decode('latin-1') if e >= 0 else ''
    exports, imports = [], {}
    er = struct.unpack_from('<I', b, dd)[0]
    if er and off(er) is not None:
        o = off(er); n, nt = struct.unpack_from('<I', b, o + 24)[0], struct.unpack_from('<I', b, o + 32)[0]
        for k in range(n):
            q = off(nt + 4 * k) if nt else None
            if q is not None:
                p = off(struct.unpack_from('<I', b, q)[0])
                if p is not None: exports.append(cstr(p))
    ir = struct.unpack_from('<I', b, dd + 8)[0]
    o = off(ir) if ir else None
    w = 8 if magic == 0x20b else 4
    while o is not None and o + 20 <= len(b):
        ilt, _, _, nm, iat = struct.unpack_from('<IIIII', b, o)
        if not nm: break
        p = off(nm); dll = cstr(p).lower() if p is not None else '?'
        names, t = [], off(ilt or iat)
        while t is not None and t + w <= len(b):
            v = struct.unpack_from('<Q' if w == 8 else '<I', b, t)[0]
            if not v: break
            if not v >> (w * 8 - 1):
                q = off(v & 0x7fffffff)
                if q is not None: names.append(cstr(q + 2))
            t += w
        imports.setdefault(dll, []).extend(names)
        o += 20
    return mach, exports, imports


def luajit_version(data):
    m = re.search(rb'LuaJIT (2\.\d+\.\d+(?:[-\w.]*)?)', data)
    return m.group(1).decode() if m else None


def cef_version(data):
    """the CEF and Chromium versions libcef.dll names (CEF's version string: 120.1.10+g3ce3184+chromium-120.0.6099.129),
    in ASCII or in its UTF-16 version resource"""
    pat = rb'(\d+)\.(\d+)\.(\d+)\+g([0-9a-f]+)\+chromium-(\d+)\.(\d+)\.(\d+)\.(\d+)'
    m = re.search(pat, data) or re.search(pat, data.replace(b'\0', b''))
    if not m: return None
    return dict(cef='.'.join(x.decode() for x in m.groups()[:3]) + '+g' + m.group(4).decode(),
                chromium='.'.join(x.decode() for x in m.groups()[4:]), major=int(m.group(1)))


# ---------------------------------------------------------------- the game's Lua: bytecode and FFI
def lua_files(folder, limit=4000):
    n = 0
    for top, _, fs in os.walk(folder):
        for f in fs:
            p = os.path.join(top, f)
            if f.lower().endswith(('.lua', '.luac', '.lj', '.ljbc', '.bc', '.out')) or f.lower().endswith('.dat'):
                n += 1
                if n > limit: return
                yield p


def bytecode_facts(folder):
    """LuaJIT bytecode files the game ships: {version: count, 'not_gc64': count, ...}. The header: ESC 'L' 'J', a version
    byte (1: LuaJIT 2.0, 2: 2.1), then flags (BCDUMP_F_BE 1, STRIP 2, FFI 4, FR2 8: the two-slot frames of GC64)"""
    out = dict(files=0, v20=0, v21=0, v21_no_fr2=0, big_endian=0, ffi=0, examples=[])
    for p in lua_files(folder):
        try:
            with open(p, 'rb') as f: h = f.read(5)
        except OSError: continue
        if h[:3] != b'\x1bLJ' or len(h) < 5: continue
        out['files'] += 1
        v, fl = h[3], h[4]
        if fl & 1: out['big_endian'] += 1
        if fl & 4: out['ffi'] += 1
        if v == 1: out['v20'] += 1
        elif v == 2:
            out['v21'] += 1
            if not fl & 8: out['v21_no_fr2'] += 1
        if len(out['examples']) < 3: out['examples'].append(os.path.relpath(p, folder))
    return out


FFI_WINDOWS = re.compile(rb'ffi\.load\s*\(|ffi\.C\.\w+|ffi\.C\[')


def ffi_windows(folder):
    """Lua files that reach C functions by name through the FFI (ffi.C.x, ffi.load): on the Mac those names are not the
    Windows functions the game declared, so the Mac build cannot carry them"""
    hits = []
    for p in lua_files(folder):
        try:
            with open(p, 'rb') as f: d = f.read(1 << 20)
        except OSError: continue
        if FFI_WINDOWS.search(d): hits.append(os.path.relpath(p, folder))
        if len(hits) >= 5: break
    return hits


# ---------------------------------------------------------------- the decision
LUA_DLLS = ('lua51.dll', 'luajit.dll', 'lua5.1.dll', 'luajit-5.1.dll', 'libluajit-5.1-2.dll', 'libluajit.dll')


def decide(folder):
    """every run-time code generator in a Windows program folder, with its route:
    {'luajit': {...}, 'cef': {...}, 'generic': [{module, generator, route, why}]}"""
    out = dict(luajit=None, cef=None, generic=[])
    for top, _, fs in os.walk(folder):
        for f in fs:
            lf = f.lower(); p = os.path.join(top, f)
            if not lf.endswith(('.dll', '.exe')): continue
            try: data = open(p, 'rb').read()
            except OSError: continue
            if lf in ('libcef.dll',):
                v = cef_version(data)
                out['cef'] = dict(module=os.path.relpath(p, folder), version=v,
                                  route='left-out', why=('Chromium makes its JavaScript code while it runs; the Mac\'s Chromium Embedded '
                                                         f'Framework {v["cef"] if v else "(version not read)"} would answer it once the CEF C API '
                                                         'bridge exists for that version, and until then the program runs without its browser views'))
                continue
            mach, exps, imps = pe_exports_imports(p)
            if mach is None: continue
            if 'luaJIT_setmode' in exps or 'luaopen_jit' in exps:
                ver = luajit_version(data)
                out['luajit'] = dict(module=os.path.relpath(p, folder), dll=f, version=ver, exports=len(exps), machine=hex(mach))
                continue
            k32 = imps.get('kernel32.dll', []) + imps.get('api-ms-win-core-memory-l1-1-0.dll', [])
            makes = [n for n in ('VirtualAlloc', 'VirtualAllocEx', 'VirtualProtect', 'VirtualProtectEx', 'CreateFileMappingW', 'CreateFileMappingA') if n in k32]
            g = generator_in(data) if makes else None
            if g and g[0] not in ('LuaJIT', 'Chromium Embedded Framework'):
                out['generic'].append(dict(module=os.path.relpath(p, folder), generator=g[0], calls=makes,
                                           route='lift' if g[1] else 'stop',
                                           why=(f'{g[0]} goes on without its hooks when it gets no code memory' if g[0].startswith('function hooking') else
                                                f'{g[0]} falls back to its interpreter when it gets no code memory' if g[1] else
                                                f'{g[0]} writes machine code while the program runs; it stops by name when it asks for executable memory')))
    lj = out['luajit']
    if lj:
        bc, ffi = bytecode_facts(folder), ffi_windows(folder)
        lj['bytecode'] = bc; lj['ffi_windows'] = ffi
        ver = lj['version'] or ''
        if not ver.startswith('2.1'):
            lj['route'], lj['why'] = 'lift', f'LuaJIT {ver or "(version not read)"}: the Mac build is 2.1 (2.0 has no arm64 code generator to compile out, and its bytecode is not 2.1\'s)'
        elif bc['v20'] or bc['v21_no_fr2'] or bc['big_endian']:
            lj['route'], lj['why'] = 'lift', f'the game ships LuaJIT bytecode the Mac build (2.1, two-slot frames) cannot load ({bc["v20"]} of 2.0, {bc["v21_no_fr2"]} without FR2), e.g. {", ".join(bc["examples"])}'
        elif ffi:
            lj['route'], lj['why'] = 'lift', f'its Lua reaches C functions by name through the FFI ({", ".join(ffi[:3])}): those are Windows functions'
        else:
            lj['route'], lj['why'] = 'swap', 'the Mac build of LuaJIT 2.1 with its JIT compiled out; the game\'s calls bridged to it'
    return out


# ---------------------------------------------------------------- the Mac LuaJIT
# LuaJIT 2.1 from its official repository, pinned by commit and by the archive's SHA-256 (fetched once into the cache
# and checked, as tools/elf2mac.py pins its Debian packages). LuaJIT is MIT-licensed.
LUAJIT_COMMIT = os.environ.get('DAISY_LUAJIT_COMMIT', '')      # set with its SHA-256 by tools/codegen.py pin-luajit
LUAJIT_SHA256 = os.environ.get('DAISY_LUAJIT_SHA256', '')
LUAJIT_PIN = os.path.join(H, 'tools', 'luajit.pin')            # "<commit> <sha256>", written by pin-luajit
LUAJIT_CACHE = os.environ.get('DAISY_LUAJIT_CACHE') or os.path.expanduser('~/Library/Caches/DAISY/luajit')
# what the Mac build changes in LuaJIT's own configuration (appended to luaconf.h): the hooks route its file, process
# and library calls through DAISY's Windows path layer (tools/luajit_bridge.c), and its buffer size and search paths
# are the Windows build's (luaL_Buffer lives in the game's own stack frames, sized by the Windows header)
DAISY_LJ_H = r'''/* DAISY: appended to luaconf.h for the Mac build that stands in for a Windows game's LuaJIT (tools/codegen.py) */
#ifndef DAISY_NO_HOOKS
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
FILE *daisy_lj_fopen(const char *path, const char *mode);
FILE *daisy_lj_freopen(const char *path, const char *mode, FILE *f);
int daisy_lj_remove(const char *path);
int daisy_lj_rename(const char *from, const char *to);
char *daisy_lj_getenv(const char *name);
int daisy_lj_system(const char *cmd);
FILE *daisy_lj_popen(const char *cmd, const char *mode);
void *daisy_lj_dlopen(const char *path, int mode);
void *daisy_lj_dlsym(void *h, const char *name);
int daisy_lj_dlclose(void *h);
char *daisy_lj_dlerror(void);
#define fopen daisy_lj_fopen
#define freopen daisy_lj_freopen
#define remove daisy_lj_remove
#define rename daisy_lj_rename
#define getenv daisy_lj_getenv
#define system daisy_lj_system
#define popen daisy_lj_popen
#define dlopen daisy_lj_dlopen
#define dlsym daisy_lj_dlsym
#define dlclose daisy_lj_dlclose
#define dlerror daisy_lj_dlerror
#endif
#undef LUAL_BUFFERSIZE
#define LUAL_BUFFERSIZE 512
#undef LUA_PATH_DEFAULT
#define LUA_PATH_DEFAULT "./?.lua;./lua/?.lua;./lua/?/init.lua;./?/init.lua"
#undef LUA_CPATH_DEFAULT
#define LUA_CPATH_DEFAULT "./?.dll;./loadall.dll"
'''


def luajit_pin():
    c, s = LUAJIT_COMMIT, LUAJIT_SHA256
    if (not c or not s) and os.path.isfile(LUAJIT_PIN):
        c, s = open(LUAJIT_PIN).read().split()[:2]
    return c, s


def luajit_source(fetch=None):
    """the pinned LuaJIT source tree (fetched and checked once); fetch(url) -> bytes is for the selftest"""
    import urllib.request, tarfile, io
    c, s = luajit_pin()
    if not c or not s: raise SystemExit('codegen: no LuaJIT pin (tools/luajit.pin: "<commit> <sha256>"; codegen.py pin-luajit writes it)')
    d = os.path.join(LUAJIT_CACHE, 'src-' + c[:12])
    if os.path.isfile(os.path.join(d, '.daisy-ok')): return d
    url = f'https://github.com/LuaJIT/LuaJIT/archive/{c}.tar.gz'
    def get(u):
        with urllib.request.urlopen(urllib.request.Request(u, headers={'User-Agent': 'DAISY'}), timeout=120) as r: return r.read()
    data = (fetch or get)(url)
    if hashlib.sha256(data).hexdigest() != s: raise SystemExit(f'codegen: {url} is not the pinned LuaJIT source (SHA-256 differs)')
    t = tempfile.mkdtemp(prefix='daisy-lj.')
    try:
        with tarfile.open(fileobj=io.BytesIO(data)) as tf:
            for m in tf.getmembers():
                if m.name.startswith('/') or '..' in m.name.split('/') or m.issym() or m.islnk(): raise SystemExit(f'codegen: unexpected member {m.name}')
            tf.extractall(t)
        top = os.path.join(t, os.listdir(t)[0])
        shutil.rmtree(d, ignore_errors=True); os.makedirs(os.path.dirname(d), exist_ok=True); shutil.move(top, d)
        open(os.path.join(d, '.daisy-ok'), 'w').write(c)
    finally: shutil.rmtree(t, ignore_errors=True)
    return d


def build_luajit(arch, out):
    """libluajit-daisy.dylib for arch (arm64 or x86_64): LuaJIT 2.1, LUAJIT_DISABLE_JIT (no code generator: Lua runs in
    LuaJIT's own interpreter, compiled native), internal unwinding (an error crosses the game's rewritten frames by
    LuaJIT's own resume, never by the system unwinder), DAISY's hooks undefined until the program supplies them"""
    if arch not in ('arm64', 'x86_64'): raise SystemExit(f'codegen: --arch {arch}')
    c, _ = luajit_pin()
    cached = os.path.join(LUAJIT_CACHE, f'{c[:12]}-{arch}', 'libluajit-daisy.dylib')
    if not os.path.isfile(cached):
        src = luajit_source()
        w = tempfile.mkdtemp(prefix='daisy-ljb.')
        try:
            shutil.copytree(src, w, dirs_exist_ok=True)
            open(os.path.join(w, 'src', 'daisy_lj.h'), 'w').write(DAISY_LJ_H)
            with open(os.path.join(w, 'src', 'luaconf.h'), 'a') as f: f.write('\n#include "daisy_lj.h"\n')
            env = dict(os.environ, MACOSX_DEPLOYMENT_TARGET='13.0')
            cmd = ['make', '-C', os.path.join(w, 'src'), f'-j{min(4, os.cpu_count() or 1)}', 'BUILDMODE=dynamic', 'libluajit.so',
                   f'TARGET_FLAGS=-arch {arch}', 'HOST_CC=clang', 'XCFLAGS=-DLUAJIT_DISABLE_JIT -DLUAJIT_NO_UNWIND',
                   'HOST_XCFLAGS=-DDAISY_NO_HOOKS', 'TARGET_DYNXLDOPTS=-undefined dynamic_lookup -install_name @rpath/libluajit-daisy.dylib']
            r = subprocess.run(cmd, capture_output=True, text=True, env=env)
            so = os.path.join(w, 'src', 'libluajit.so')
            if r.returncode or not os.path.isfile(so): raise SystemExit('codegen: LuaJIT build failed:\n' + (r.stderr or r.stdout)[-2000:])
            os.makedirs(os.path.dirname(cached), exist_ok=True); shutil.copy2(so, cached + '.tmp'); os.replace(cached + '.tmp', cached)
        finally: shutil.rmtree(w, ignore_errors=True)
    os.makedirs(out, exist_ok=True); dst = os.path.join(out, 'libluajit-daisy.dylib'); shutil.copy2(cached, dst)
    return dst


# ---------------------------------------------------------------- the bridge
# The Lua 5.1 and LuaJIT C API as lua51.dll exports it. Each entry: return type, name, parameter types. Types the
# bridge translates: K a lua_CFunction (the game's code <-> a Mac-callable stand-in), REG a luaL_Reg array, PATH a
# Windows file name. The rest pass as they are: the layouts are the same on Windows x64 and the Mac (LLP64 vs LP64
# differs only in `long`, which the Lua API does not use; luaL_Buffer's size is pinned to the Windows one, DAISY_LJ_H).
API = '''
L lua_newthread(L); void lua_close(L);
int lua_gettop(L); void lua_settop(L,int); void lua_pushvalue(L,int); void lua_remove(L,int); void lua_insert(L,int);
void lua_replace(L,int); void lua_copy(L,int,int); int lua_checkstack(L,int); void lua_xmove(L,L,int);
int lua_isnumber(L,int); int lua_isstring(L,int); int lua_iscfunction(L,int); int lua_isuserdata(L,int); int lua_type(L,int);
cstr lua_typename(L,int); int lua_equal(L,int,int); int lua_rawequal(L,int,int); int lua_lessthan(L,int,int);
num lua_tonumber(L,int); num lua_tonumberx(L,int,ptr); integer lua_tointeger(L,int); integer lua_tointegerx(L,int,ptr);
int lua_toboolean(L,int); cstr lua_tolstring(L,int,ptr); size lua_objlen(L,int); ptr lua_touserdata(L,int); L lua_tothread(L,int);
ptr lua_topointer(L,int);
void lua_pushnil(L); void lua_pushnumber(L,num); void lua_pushinteger(L,integer); void lua_pushlstring(L,cstr,size);
void lua_pushstring(L,cstr); void lua_pushboolean(L,int); void lua_pushlightuserdata(L,ptr); int lua_pushthread(L);
void lua_gettable(L,int); void lua_getfield(L,int,cstr); void lua_rawget(L,int); void lua_rawgeti(L,int,int);
void lua_createtable(L,int,int); ptr lua_newuserdata(L,size); int lua_getmetatable(L,int); void lua_getfenv(L,int);
void lua_settable(L,int); void lua_setfield(L,int,cstr); void lua_rawset(L,int); void lua_rawseti(L,int,int);
int lua_setmetatable(L,int); int lua_setfenv(L,int);
void lua_call(L,int,int); int lua_pcall(L,int,int,int); int lua_resume(L,int); int lua_status(L); int lua_isyieldable(L);
int lua_gc(L,int,int); int lua_error(L); int lua_next(L,int); void lua_concat(L,int);
int lua_getstack(L,int,ptr); int lua_getinfo(L,cstr,ptr); cstr lua_getlocal(L,ptr,int); cstr lua_setlocal(L,ptr,int);
cstr lua_getupvalue(L,int,int); cstr lua_setupvalue(L,int,int); int lua_gethookmask(L); int lua_gethookcount(L);
ptr lua_upvalueid(L,int,int); void lua_upvaluejoin(L,int,int,int,int); ptr lua_version(L);
int luaL_getmetafield(L,int,cstr); int luaL_callmeta(L,int,cstr); int luaL_typerror(L,int,cstr); int luaL_argerror(L,int,cstr);
cstr luaL_checklstring(L,int,ptr); cstr luaL_optlstring(L,int,cstr,ptr); num luaL_checknumber(L,int); num luaL_optnumber(L,int,num);
integer luaL_checkinteger(L,int); integer luaL_optinteger(L,int,integer); void luaL_checkstack(L,int,cstr); void luaL_checktype(L,int,int);
void luaL_checkany(L,int); int luaL_newmetatable(L,cstr); ptr luaL_checkudata(L,int,cstr); ptr luaL_testudata(L,int,cstr);
void luaL_setmetatable(L,cstr); void luaL_where(L,int); int luaL_checkoption(L,int,cstr,ptr); int luaL_ref(L,int); void luaL_unref(L,int,int);
int luaL_loadbuffer(L,cstr,size,cstr); int luaL_loadbufferx(L,cstr,size,cstr,cstr); int luaL_loadstring(L,cstr); L luaL_newstate();
cstr luaL_gsub(L,cstr,cstr,cstr); cstr luaL_findtable(L,int,cstr,int); int luaL_fileresult(L,int,cstr); int luaL_execresult(L,int);
void luaL_traceback(L,L,cstr,int); void luaL_pushmodule(L,cstr,int);
void luaL_buffinit(L,ptr); ptr luaL_prepbuffer(ptr); void luaL_addlstring(ptr,cstr,size); void luaL_addstring(ptr,cstr);
void luaL_addvalue(ptr); void luaL_pushresult(ptr);
int luaopen_base(L); int luaopen_math(L); int luaopen_string(L); int luaopen_table(L); int luaopen_io(L); int luaopen_os(L);
int luaopen_package(L); int luaopen_debug(L); int luaopen_bit(L); int luaopen_jit(L); int luaopen_ffi(L); int luaopen_string_buffer(L);
void luaL_openlibs(L); int luaJIT_setmode(L,int,int);
'''
# written by hand in tools/luajit_bridge.c: callbacks, variadic formats, files, yields, allocators
SPECIAL = {'lua_newstate', 'lua_atpanic', 'lua_tocfunction', 'lua_pushcclosure', 'lua_cpcall', 'lua_load', 'lua_loadx',
           'lua_dump', 'lua_yield', 'lua_pushvfstring', 'lua_pushfstring', 'luaL_error', 'lua_getallocf', 'lua_setallocf',
           'lua_sethook', 'lua_gethook', 'luaL_register', 'luaL_openlib', 'luaL_setfuncs', 'luaL_loadfile', 'luaL_loadfilex',
           'luaJIT_profile_start', 'luaJIT_profile_stop', 'luaJIT_profile_dumpstack'}
CT = {'L': 'void *', 'void': 'void', 'int': 'int', 'cstr': 'const char *', 'num': 'double', 'integer': 'int64_t',
      'size': 'uint64_t', 'ptr': 'void *'}


def api_table():
    out = {}
    for d in API.replace('\n', ' ').split(';'):
        d = d.strip()
        if not d: continue
        m = re.fullmatch(r'(\w+)\s+(\w+)\((.*)\)', d)
        if not m: raise ValueError(f'API line: {d}')
        ps = [p.strip() for p in m.group(3).split(',') if p.strip()]
        out[m.group(2)] = (m.group(1), ps)
    return out


def bridge_c(dll, exports):
    """the bridge for one LuaJIT DLL: tools/luajit_bridge.c, then one forwarder per plain export, a registration per
    export (under the DLL's own file name), and a named stop for an export the bridge does not know"""
    api = api_table()
    q = json.dumps   # a C string literal: the names below are checked ASCII identifiers, json's escapes are C's
    # the DLL's file name and its export names come from the program's files: only plain names are written into C
    if not re.fullmatch(r'[A-Za-z0-9_.+-]{1,64}', dll, re.ASCII): raise SystemExit(f'codegen: refused the LuaJIT DLL name {dll!r}: not a plain file name')
    out = [open(os.path.join(H, 'tools', 'luajit_bridge.c')).read(), '\n/* ---------------- generated by tools/codegen.py bridge for ' + dll + ' */\n']
    regs, unknown = [], []
    for nm in sorted(set(exports)):
        if not re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]{0,120}', nm, re.ASCII):
            print(f'codegen: refused the export name {nm!r}: not a plain C name, not written into the bridge', file=sys.stderr); unknown.append(f'refused: {nm!r}'); continue
        if nm in SPECIAL:
            regs.append((nm, f'w_lj_{nm}'))
        elif nm in api:
            ret, ps = api[nm]
            args = ', '.join(f'{CT[t]} a{k}' for k, t in enumerate(ps)) or 'void'
            call = ', '.join(f'a{k}' for k in range(len(ps)))
            mt = f'{CT[ret]} (*)({", ".join(CT[t] for t in ps) or "void"})'
            body = (f'return (({mt})LJ_ONCE({q(nm)}))({call});' if ret != 'void' else f'(({mt})LJ_ONCE({q(nm)}))({call});')
            out.append(f'static WINAPI64 {CT[ret]} w_lj_{nm}({args}) {{ {body} }}\n')
            regs.append((nm, f'w_lj_{nm}'))
        elif nm.startswith('luaJIT_version_'):
            # the version symbol a game links to say which LuaJIT it was built for: answered (the Mac build is 2.1)
            out.append(f'static WINAPI64 void w_lj_{nm}(void) {{ }}\n'); regs.append((nm, f'w_lj_{nm}'))
        else:
            out.append(f'static WINAPI64 uint64_t w_lj_{nm}(void) {{ lj_stop("the bridge does not carry this LuaJIT export", {q(nm)}); return 0; }}\n')
            regs.append((nm, f'w_lj_{nm}')); unknown.append(nm)
    for nm, fn in regs:
        out.append(f'__attribute__((used, section("__DATA,w64nat"))) static const w64_native r_lj_{nm} = {{{q(dll)}, {q(nm)}, (void *)({fn})}};\n')
    return ''.join(out), unknown


# ---------------------------------------------------------------- selftest
# w64/codegen.c's harness (selftest): four libraries by the strings they carry, each asking for writable code outside
# every library; a child per case, so a stop (exit 77) is seen as one
CODEGEN_HARNESS = r"""#include "w64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
int w64_codegen(uint64_t addr, uint64_t n, uint32_t prot, const char *call, uint64_t ret);
static w64_mod *mods[4];
static w64_mod *mk(const char *name, const char *carries) {
    w64_mod *m = calloc(1, sizeof *m + 32); char *img = calloc(1, 4096); strcpy(img + 100, carries);
    m->base = (uint64_t)(uintptr_t)img; m->size = 4096; strcpy(m->name, name); return m;
}
const w64_mod *w64_mod_at(uint64_t a) { for (int k = 0; k < 4; k++) if (mods[k] && a - mods[k]->base < mods[k]->size) return mods[k]; return 0; }
#if W64_LIFTED
cpu_t *a64_cpu(void) { return 0; }
#endif
static const char *run(uint64_t addr, uint32_t prot, uint64_t ret) {
    pid_t p = fork();
    if (p == 0) _exit(w64_codegen(addr, 4096, prot, "VirtualAlloc", ret));
    int st = 0; waitpid(p, &st, 0);
    int c = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    return c == 77 ? "stopped" : c == 1 ? "refused" : c == 0 ? "passed" : "other";
}
int main(void) {
    mods[0] = mk("hook.dll", "MH_CreateHook"); mods[1] = mk("plain.dll", "nothing to see");
    mods[2] = mk("lua51.dll", "LuaJIT 2.1.1700000000"); mods[3] = mk("v8.dll", "v8::internal::Isolate");
    uint64_t heap = 0x7000000000ull;
    printf("hook=%s plain=%s luajit=%s v8=%s inside=%s noexec=%s\n", run(heap, 0x40, mods[0]->base + 8), run(heap, 0x40, mods[1]->base + 8),
           run(heap, 0x40, mods[2]->base + 8), run(heap, 0x40, mods[3]->base + 8), run(mods[1]->base, 0x40, mods[3]->base + 8),
           run(heap, 0x04, mods[3]->base + 8));
    return 0;
}
"""


def _raises(fn):
    try: fn()
    except SystemExit: return True
    return False


def selftest():
    fails = []
    def arm(name, ok, got=''):
        print(('ok    ' if ok else 'FAIL  ') + name + (f'   [{got}]' if not ok else ''))
        if not ok: fails.append(name)
    d = tempfile.mkdtemp(prefix='codegen-')
    try:
        def pe(path, exports=(), imports=None, extra=b''):
            """a minimal PE32+: one section holding the export and import directories, then extra bytes"""
            imports = imports or {}
            sec_va, sec_off = 0x1000, 0x200
            body = bytearray(0x800)
            strs = {}
            def put(s, at=[0x300]):
                o = at[0]; body[o:o + len(s) + 1] = s + b'\0'; at[0] += len(s) + 2; return sec_va + o
            names = [put(n.encode()) for n in exports]
            nt = 0x100; [struct.pack_into('<I', body, nt + 4 * k, v) for k, v in enumerate(names)]
            ed = 0x40; struct.pack_into('<IIIIIIIIII', body, ed, 0, 0, 0, 0, 0, len(exports), len(exports), 0, sec_va + nt, 0)
            idt = 0x500; k = 0
            for dll, fns in imports.items():
                hint = [put(b'\0\0' + f.encode()) for f in fns]
                ilt = 0x600 + 0x40 * k
                for j, h in enumerate(hint): struct.pack_into('<Q', body, ilt + 8 * j, h)
                struct.pack_into('<IIIII', body, idt + 20 * k, sec_va + ilt, 0, 0, put(dll.encode()), sec_va + ilt); k += 1
            b = bytearray(0x200) + body
            b[0:2] = b'MZ'; struct.pack_into('<I', b, 0x3c, 0x80)
            b[0x80:0x84] = b'PE\0\0'; struct.pack_into('<HH', b, 0x84, 0x8664, 1); struct.pack_into('<H', b, 0x84 + 16, 240)
            opt = 0x98; struct.pack_into('<H', b, opt, 0x20b)
            struct.pack_into('<II', b, opt + 112, sec_va + ed, 40); struct.pack_into('<II', b, opt + 112 + 8, sec_va + idt if imports else 0, 40)
            s = 0x98 + 240; b[s:s + 8] = b'.data\0\0\0'; struct.pack_into('<IIII', b, s + 8, 0x800, sec_va, 0x800, sec_off)
            open(path, 'wb').write(bytes(b) + extra)
        g = os.path.join(d, 'game'); os.makedirs(os.path.join(g, 'scripts'))
        pe(os.path.join(g, 'lua51.dll'), ['lua_pushnumber', 'luaJIT_setmode', 'lua_pushfstring', 'luaJIT_version_2_1_1700000000', 'lua_strange'],
           extra=b'LuaJIT 2.1.1700000000 -- Copyright')
        pe(os.path.join(g, 'game.exe'), [], {'lua51.dll': ['lua_pushnumber']})
        pe(os.path.join(g, 'dyn.dll'), [], {'kernel32.dll': ['VirtualAlloc', 'VirtualProtect']}, extra=b'asmjit::x86::Assembler')
        pe(os.path.join(g, 'regex.dll'), [], {'kernel32.dll': ['VirtualAlloc']}, extra=b'pcre2_jit_compile_8')
        pe(os.path.join(g, 'plain.dll'), [], {'kernel32.dll': ['VirtualAlloc']}, extra=b'nothing to see')
        open(os.path.join(g, 'scripts', 'main.lua'), 'w').write('print("hi")\n')
        m, e, i = pe_exports_imports(os.path.join(g, 'dyn.dll'))
        arm('a PE\'s exports and imports are read without the rewriter', m == 0x8664 and i.get('kernel32.dll') == ['VirtualAlloc', 'VirtualProtect'], (m, e, i))
        r = decide(g)
        lj = r['luajit'] or {}
        arm('LuaJIT 2.1 is found by its exports and version string, and takes the swap route (no bytecode, no FFI)',
            lj.get('version') == '2.1.1700000000' and lj.get('route') == 'swap', lj)
        gen = {x['module']: x for x in r['generic']}
        arm('asmjit in a library that asks for code memory is named, and stops by name', gen.get('dyn.dll', {}).get('generator') == 'asmjit' and gen['dyn.dll']['route'] == 'stop', gen)
        arm('PCRE2\'s JIT falls back to its interpreter: lifted, not stopped', gen.get('regex.dll', {}).get('route') == 'lift', gen)
        arm('a library that allocates memory but names no generator is not reported (negative control)', 'plain.dll' not in gen, gen)
        open(os.path.join(g, 'scripts', 'old.luac'), 'wb').write(b'\x1bLJ\x01\x02rest')
        r = decide(g)
        arm('LuaJIT 2.0 bytecode in the game keeps its own LuaJIT (lift: the Mac 2.1 cannot load it)', r['luajit']['route'] == 'lift' and '2.0' in r['luajit']['why'], r['luajit'])
        os.remove(os.path.join(g, 'scripts', 'old.luac'))
        open(os.path.join(g, 'scripts', 'ok.luac'), 'wb').write(b'\x1bLJ\x02\x0a')   # 2.1, STRIP | FR2
        open(os.path.join(g, 'scripts', 'win.lua'), 'w').write('local ffi = require("ffi")\nffi.cdef[[int MessageBoxA(void*, const char*, const char*, int);]]\nffi.C.MessageBoxA(nil, "x", "y", 0)\n')
        r = decide(g)
        arm('2.1 bytecode with FR2 is loadable, but FFI calls to Windows functions keep the game\'s own LuaJIT', r['luajit']['bytecode']['v21'] == 1 and r['luajit']['route'] == 'lift' and 'FFI' in r['luajit']['why'], r['luajit'])
        os.remove(os.path.join(g, 'scripts', 'win.lua'))
        arm('with the FFI file gone the same game swaps again', decide(g)['luajit']['route'] == 'swap')
        open(os.path.join(g, 'libcef.dll'), 'wb').write(b'MZ' + b'\0' * 64 + '120.1.10+g3ce3184+chromium-120.0.6099.129'.encode('utf-16le'))
        c = decide(g)['cef']
        arm('CEF\'s version is read from its UTF-16 version string, and the route names the Mac framework it needs', c and c['version']['major'] == 120 and
            c['version']['chromium'] == '120.0.6099.129' and '120.1.10' in c['why'] and c['route'] == 'left-out', c)
        src, unknown = bridge_c('lua51.dll', ['lua_pushnumber', 'luaJIT_setmode', 'lua_pushfstring', 'luaJIT_version_2_1_1700000000', 'lua_strange'])
        arm('the bridge forwards a plain export with its types (a double stays a double), keeps a special one, answers the version symbol',
            'static WINAPI64 void w_lj_lua_pushnumber(void * a0, double a1)' in src and 'r_lj_lua_pushfstring = {"lua51.dll", "lua_pushfstring", (void *)(w_lj_lua_pushfstring)}' in src
            and 'w_lj_luaJIT_version_2_1_1700000000(void) { }' in src, '')
        bad = 'lua_x(void){system("x");}//'
        hsrc, hunk = bridge_c('lua51.dll', [bad, 'lua_pushnumber'])
        arm('a hostile export name (C in it) is refused and never written into the bridge; a hostile DLL name is refused',
            'system("x")' not in hsrc.split('/* ---------------- generated')[1] and f'refused: {bad!r}' in hunk and 'w_lj_lua_pushnumber' in hsrc
            and _raises(lambda: bridge_c('lua51.dll"); system("x', [])), hunk)
        arm('an export the bridge does not know stops by name when called, never guessed', unknown == ['lua_strange'] and 'lj_stop("the bridge does not carry this LuaJIT export", "lua_strange")' in src, unknown)
        fixed = src.split('/* ---------------- generated')[0]
        run_ = fixed[fixed.index('static int cf_run('):fixed.index('#define CF(k)')]
        arm('a C closure keeps its upvalues: the stand-in\'s own are pushed for the game\'s function, and copied back after it',
            'cf_nup(L)' in run_ and 'lua_pushvalue, void *, int)(L, LJ_UPVALUE(i))' in run_ and 'lua_pushcclosure, void *, void *, int)(L, (void *)cf_tramp, nup)' in run_
            and 'lua_getupvalue, void *, int, int)(L, 1, i)' in run_ and 'lua_replace, void *, int)(L, LJ_UPVALUE(i))' in run_ and 'LJ_UPVALUE(1)' not in fixed[fixed.index('static int cf_tramp('):fixed.index('static int cf_nup(')], '')
        arm('every Mac function is looked up once per call site, not on each call', 'mac(#name))' not in fixed and 'LJ_ONCE("lua_pushnumber")' in src.split('/* ---------------- generated')[1], '')
        arm('every entry of the API table parses and names only types the bridge knows', all(t in CT for r_, ps in api_table().values() for t in [r_] + ps), '')
        arm('no special function is also a plain forwarder (one definition each)', not (SPECIAL & set(api_table())), SPECIAL & set(api_table()))
        bdir = os.path.join(d, 'bridge'); os.makedirs(bdir)
        open(os.path.join(bdir, 'b.c'), 'w').write(src)
        r = subprocess.run(['clang', '-arch', 'x86_64', '-fsyntax-only', '-Wall', '-Wno-unused-function', '-I', os.path.join(H, 'w64'), os.path.join(bdir, 'b.c')], capture_output=True, text=True)
        arm('the generated bridge compiles against the w64 headers (x86-64 Windows convention)', r.returncode == 0, r.stderr[-600:])
        r = subprocess.run(['clang', '-arch', 'arm64', '-fsyntax-only', '-Wall', '-Wno-unused-function', '-I', os.path.join(H, 'w64'), '-I', os.path.join(H, 'runtime', 'arm64'),
                            os.path.join(bdir, 'b.c')], capture_output=True, text=True)
        arm('the generated bridge compiles for the lifted arm64 build too', r.returncode == 0, r.stderr[-600:])
        # w64/codegen.c itself, compiled with a stub module table and called: which requests stop the program
        hd = os.path.join(d, 'cg'); os.makedirs(hd)
        open(os.path.join(hd, 'h.c'), 'w').write(CODEGEN_HARNESS)
        exe_ = os.path.join(hd, 'h'); arch_ = os.uname().machine
        r = subprocess.run(['clang', '-arch', arch_, '-O0', '-w', '-I', os.path.join(H, 'w64'), '-I', os.path.join(H, 'runtime', 'arm64'),
                            os.path.join(hd, 'h.c'), os.path.join(H, 'w64', 'codegen.c'), '-o', exe_], capture_output=True, text=True)
        if r.returncode: arm('w64/codegen.c builds with a stub module table', False, r.stderr[-600:])
        else:
            r = subprocess.run([exe_], capture_output=True, text=True, timeout=60, env=dict(os.environ, W64_NOALERT='1'))
            got = dict(ln.split('=', 1) for ln in r.stdout.split() if '=' in ln)
            arm('a hooking library (MinHook) asking for writable code is refused and goes on, never stopped', got.get('hook') == 'refused', got)
            arm('a request no generator explains is refused and goes on (as before the check), never stopped', got.get('plain') == 'refused', got)
            arm('LuaJIT is refused its code memory (its interpreter runs)', got.get('luajit') == 'refused', got)
            arm('V8 asking for writable code still stops by name (positive control)', got.get('v8') == 'stopped', got)
            arm('memory inside a library and memory without execute pass through untouched', got.get('inside') == 'passed' and got.get('noexec') == 'passed', got)
        asked = []
        os.environ['DAISY_LUAJIT_CACHE'] = os.path.join(d, 'ljcache')
        global LUAJIT_CACHE, LUAJIT_COMMIT, LUAJIT_SHA256
        old = (LUAJIT_CACHE, LUAJIT_COMMIT, LUAJIT_SHA256)
        LUAJIT_CACHE, LUAJIT_COMMIT, LUAJIT_SHA256 = os.path.join(d, 'ljcache'), 'a' * 40, 'b' * 64
        try: luajit_source(fetch=lambda u: asked.append(u) or b'not the archive'); err = ''
        except SystemExit as ex: err = str(ex)
        LUAJIT_CACHE, LUAJIT_COMMIT, LUAJIT_SHA256 = old
        arm('a LuaJIT source download that is not the pinned archive is refused', 'SHA-256 differs' in err and asked and asked[0].endswith('a' * 40 + '.tar.gz'), err)
        want = [(n, fb) for n, _, fb in GENERATORS]
        for f_ in ('w64/codegen.c', 'linux/lx_common.c'):
            got = [(m.group(1), m.group(2) == '1') for m in re.finditer(r'\{"([^"]+)", \{[^}]*\}, ([01])\}', open(os.path.join(H, f_)).read())]
            arm(f'{f_} holds the same generators, in the same order and with the same fallbacks, as this file', got == want, got)
        lsys = open(os.path.join(H, 'linux', 'lx_sys.c')).read(); k32 = open(os.path.join(H, 'w64', 'k32.c')).read(); nat = open(os.path.join(H, 'w64', 'natives.c')).read()
        arm('VirtualAlloc (writable code) and VirtualProtect (execute) go through the named check; Linux notes PROT_EXEC and denies LuaJIT its code-memory hint',
            'w64_codegen(a, n, p, "VirtualAlloc"' in k32 and 'w64_codegen((uint64_t)p, n, prot, "VirtualProtect"' in nat
            and lsys.count('lxc_code_note(') >= 2 and 'lxc_code_note(a[0], a[1], "mprotect PROT_EXEC")' in lsys and '"mmap PROT_' in lsys and 'luajit_near(a[0])' in lsys,
            lsys.count('lxc_code_note('))   # mmap's notes (one per mmap path) and mprotect's
        arm('the Mac build compiles the JIT out and pins the Windows buffer size and search paths',
            'LUAL_BUFFERSIZE 512' in DAISY_LJ_H and 'LUA_CPATH_DEFAULT "./?.dll' in DAISY_LJ_H and '#define fopen daisy_lj_fopen' in DAISY_LJ_H
            and 'LUAJIT_DISABLE_JIT' in open(__file__).read(), '')
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print(f'{"PASS" if not fails else "FAIL"}: {len(fails)} failed')
    return 1 if fails else 0


def main():
    a = sys.argv[1:]
    if not a or a[0] in ('-h', '--help'): print(__doc__); return 0
    if a[0] == '--selftest': return selftest()
    if a[0] == 'scan' and len(a) == 2: print(json.dumps(decide(a[1]))); return 0
    if a[0] == 'bridge' and len(a) == 3:
        _, exps, _ = pe_exports_imports(a[1])
        src, unknown = bridge_c(os.path.basename(a[1]), exps)
        open(a[2], 'w').write(src)
        print(f'bridge: {len(exps)} exports, {len(unknown)} not carried' + (': ' + ', '.join(unknown[:12]) if unknown else '')); return 0
    if a[0] == 'build-luajit' and len(a) == 3: print(build_luajit(a[1], a[2])); return 0
    if a[0] == 'pin-luajit' and len(a) == 2:
        import urllib.request
        url = f'https://github.com/LuaJIT/LuaJIT/archive/{a[1]}.tar.gz'
        with urllib.request.urlopen(urllib.request.Request(url, headers={'User-Agent': 'DAISY'}), timeout=120) as r: data = r.read()
        open(LUAJIT_PIN, 'w').write(f'{a[1]} {hashlib.sha256(data).hexdigest()}\n'); print('pinned', a[1]); return 0
    print(__doc__); return 2


if __name__ == '__main__':
    sys.exit(main())
