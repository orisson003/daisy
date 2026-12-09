#!/usr/bin/env python3
"""cxx_kit.py: the C++ library an x86-64 Mac program's C++ code expects, built for arm64 (docs/MAC64.md, batch 4).

An x86-64 program's own code holds libc++'s templates as its compiler expanded them with the x86-64 layouts. Apple's
arm64 libc++ differs from its x86-64 one in two ways a program can see:
  - std::string's layout: arm64 uses libc++'s "alternate" layout (the size in the last byte of a short string, the
    long flag in bit 63 of the capacity), x86-64 the classic one (the size times two in the first byte, the long flag
    in bit 0 of the capacity). Every string the program made and the Mac's libc++ read would be misread;
  - type_info comparison: arm64 marks a type's name pointer with bit 63 when its type_info may be duplicated across
    images and then compares names; x86-64 compares the type_info pointers.
So the program's libc++ imports are bound to LLVM's own libc++ (Apache 2.0 with LLVM's exception), built here for
arm64 with x86-64's choices (classic string layout, unique type_info comparison) as libdaisycxx.dylib, with Apple's
libc++abi under it (re-exported: the program's __cxa_* imports come from the same place they did).

Also written: <kit>/libdaisycxx.sret, the exported functions that return their result in memory (a class with a
non-trivial copy or destructor, or larger than 16 bytes): an x86-64 caller passes that memory's address in rdi,
an arm64 one in x8, so those calls are made differently (runtime/m64/m64glue.c). Read from the library's own debug
information (DWARF: the return type's calling convention, its size).

The sources are fetched once, checked by size and SHA-256, into DAISY's caches (DAISY_CXX_CACHE moves it), and
built there the first time a program needs them (a minute or two).

  cxx_kit.py lib [--dry-run]    build if needed; print the folder holding libdaisycxx.dylib and libdaisycxx.sret
  cxx_kit.py --selftest"""
import sys; sys.dont_write_bytecode = True
import hashlib, os, re, shutil, subprocess, tarfile, tempfile, urllib.request
from concurrent.futures import ThreadPoolExecutor

VER = '19.1.7'
PINS = {
    'libcxx': dict(url=f'https://github.com/llvm/llvm-project/releases/download/llvmorg-{VER}/libcxx-{VER}.src.tar.xz', size=4718816,
                   sha256='b736109650ffc750dbdc506483347b3713ded9d0300f48432b820ad66b6a9052'),
    'libcxxabi': dict(url=f'https://github.com/llvm/llvm-project/releases/download/llvmorg-{VER}/libcxxabi-{VER}.src.tar.xz', size=583696,
                      sha256='4d25125109e3febe1393e9e30f93153333d82b48ce7bed637bd2daf52bf40172'),
}
CACHE = os.environ.get('DAISY_CXX_CACHE') or os.path.expanduser('~/Library/Caches/DAISY/cxx')
LIB = 'libdaisycxx.dylib'
# the bump when the recipe below changes: a kit built by an older recipe is rebuilt
RECIPE = 6   # 6: a pure virtual slot typed from its overrider (error_category::message)
# The kit's inline namespace is std::__d, not std::__1, and the program's imports are renamed to it when they are bound
# (tools/build_m64.py: "St3__1" -> "St3__d" in the mangled name, the same length and structure). libc++'s template
# instantiations are weak definitions, and dyld merges a weak definition with any other image's of the same name: with
# std::__1 the Mac's own libc++ (loaded by the system frameworks) won, and a string the program made was built by the
# Mac's arm64-layout code (measured: "abc" read back with the alternate layout).
NS_PROGRAM, NS_KIT = 'St3__1', 'St3__d'


def kit_name(sym):
    """the kit's name for a libc++ symbol the program imports"""
    return sym.replace(NS_PROGRAM, NS_KIT)

# libc++'s own source list for an Apple build with threads, the random device, localization and the file system, its
# operator new/delete left to libc++abi (src/CMakeLists.txt of this version)
SOURCES = '''algorithm any bind call_once charconv chrono error_category exception expected filesystem/filesystem_clock
filesystem/filesystem_error filesystem/path functional hash legacy_pointer_safety memory memory_resource new_handler
new_helpers optional print random_shuffle ryu/d2fixed ryu/d2s ryu/f2s stdexcept string system_error typeinfo valarray
variant vector verbose_abort atomic barrier condition_variable_destructor condition_variable future mutex_destructor
mutex shared_mutex thread random fstream ios ios.instantiations iostream locale ostream regex strstream
filesystem/directory_entry filesystem/directory_iterator filesystem/operations'''.split()

CONFIG_SITE = '''#ifndef _LIBCPP___CONFIG_SITE
#define _LIBCPP___CONFIG_SITE
/* written by tools/cxx_kit.py: Apple's configuration, with x86-64's type_info comparison (unique: by address), in a
   namespace of its own (see NS in cxx_kit.py) */
#define _LIBCPP_ABI_VERSION 1
#define _LIBCPP_ABI_NAMESPACE __d
#define _LIBCPP_HAS_THREAD_API_PTHREAD
#define _LIBCPP_HAS_NO_VENDOR_AVAILABILITY_ANNOTATIONS
#define _LIBCPP_TYPEINFO_COMPARISON_IMPLEMENTATION 1
#define _LIBCPP_HAS_NO_TIME_ZONE_DATABASE
#define _LIBCPP_HAS_NO_STD_MODULES
#define _LIBCPP_PSTL_BACKEND_SERIAL
#define _LIBCPP_HARDENING_MODE_DEFAULT _LIBCPP_HARDENING_MODE_NONE
#endif
'''
# abi.h turns the alternate string layout on for every Apple target that is not x86 or 32-bit arm; the kit keeps
# x86-64's classic layout. One exact block, asserted.
ABI_ANCHOR = '''#    else
#      define _LIBCPP_ABI_ALTERNATE_STRING_LAYOUT
#    endif
#  endif
#endif'''
ABI_NEW = '''#    else
/* tools/cxx_kit.py: an x86-64 program's layout (classic) on arm64 */
#    endif
#  endif
#endif'''


def say(m): print(f'cxx_kit: {m}', file=sys.stderr, flush=True)


def _safe_extract(tf, where):
    root = os.path.realpath(where)
    for m in tf.getmembers():
        p = os.path.realpath(os.path.join(where, m.name))
        if not (p == root or p.startswith(root + os.sep)) or m.issym() or m.islnk() and not os.path.realpath(os.path.join(where, m.linkname)).startswith(root + os.sep):
            raise SystemExit(f'cxx_kit: the archive names a path outside its folder: {m.name}')
    tf.extractall(where)


def fetch(name, cache, get=None):
    """the pinned archive, downloaded once and checked; returns its path"""
    pin = PINS[name]; dst = os.path.join(cache, os.path.basename(pin['url']))
    if os.path.isfile(dst) and os.path.getsize(dst) == pin['size']:
        return dst
    os.makedirs(cache, exist_ok=True)
    tmp = dst + '.part'
    say(f'fetching {pin["url"]} ({pin["size"] // 1024} KB)')
    if get: get(pin['url'], tmp)
    else:
        with urllib.request.urlopen(pin['url'], timeout=120) as r, open(tmp, 'wb') as o: shutil.copyfileobj(r, o, 1 << 20)
    n = os.path.getsize(tmp); sha = hashlib.sha256(open(tmp, 'rb').read()).hexdigest()
    if n != pin['size'] or sha != pin['sha256']:
        os.remove(tmp)
        raise SystemExit(f'cxx_kit: {pin["url"]} is not the pinned source (size {n}, SHA-256 {sha}; pinned {pin["size"]}, {pin["sha256"]})')
    os.replace(tmp, dst)
    return dst


def _dies(dsym):
    """the DWARF of a dSYM as {offset: {'tag', 'depth', 'parent', 'kids', attributes...}} (dwarfdump's text)"""
    out = subprocess.run(['dwarfdump', '--debug-info', dsym], capture_output=True, text=True, errors='replace').stdout
    dies, cur, stack = {}, None, []
    for line in out.splitlines():
        m = re.match(r'^(0x[0-9a-f]+):( +)(DW_TAG_\w+)', line)
        if m:
            cur = int(m.group(1), 16); depth = len(m.group(2))
            while stack and stack[-1][1] >= depth: stack.pop()
            parent = stack[-1][0] if stack else None
            dies[cur] = {'tag': m.group(3), 'parent': parent, 'kids': []}
            if parent is not None: dies[parent]['kids'].append(cur)
            stack.append((cur, depth)); continue
        m = re.match(r'^\s+(DW_AT_\w+)\s+\((.*)\)\s*$', line)
        if m and cur is not None: dies[cur][m.group(1)] = m.group(2)
    return dies


def _ref(v):
    m = re.match(r'(0x[0-9a-f]+)', v or ''); return int(m.group(1), 16) if m else None


def _num(v):
    m = re.match(r'(0x[0-9a-f]+|\d+)', v or ''); return int(m.group(1), 0) if m else 0


class Types:
    """ObjC-style type encodings (runtime/m64/m64abi.c reads them) of DWARF types, the x86-64 caller's view:
    'D' long double, '^D' a pointer or reference to one, '!{...}' a class returned through memory (not trivially
    copyable), '^v' any other pointer and a class passed by value that is not trivially copyable (both ABIs pass its
    address), '{...}' a trivially copyable structure by value"""
    def __init__(self, dies): self.d = dies
    def strip(self, k):
        for _ in range(32):
            x = self.d.get(k)
            if not x or x['tag'] not in ('DW_TAG_typedef', 'DW_TAG_const_type', 'DW_TAG_volatile_type', 'DW_TAG_restrict_type'): return k
            k = _ref(x.get('DW_AT_type'))
        return k
    def is_class(self, k):
        x = self.d.get(self.strip(k)); return bool(x) and x['tag'] in ('DW_TAG_class_type', 'DW_TAG_structure_type', 'DW_TAG_union_type')
    def indirect(self, k):
        x = self.d.get(self.strip(k))
        if not x or not self.is_class(k): return False
        return 'pass_by_reference' in x.get('DW_AT_calling_convention', '') or _num(x.get('DW_AT_byte_size')) > 16
    def enc(self, k, depth=0):
        if k is None: return 'v'
        k = self.strip(k); x = self.d.get(k)
        if not x or depth > 16: return '^v'
        t = x['tag']
        if t == 'DW_TAG_base_type':
            n = x.get('DW_AT_name', '').strip('"'); sz = _num(x.get('DW_AT_byte_size')); e = x.get('DW_AT_encoding', '')
            if n == 'long double': return 'D'
            if 'float' in e: return {4: 'f', 8: 'd'}.get(sz, 'd')
            if 'boolean' in e: return 'B'
            uns = 'unsigned' in e or 'UTF' in e
            return {1: 'C' if uns else 'c', 2: 'S' if uns else 's', 4: 'I' if uns else 'i', 8: 'Q' if uns else 'q', 16: '{i128=qq}'}.get(sz, 'q')
        if t in ('DW_TAG_pointer_type', 'DW_TAG_reference_type', 'DW_TAG_rvalue_reference_type'):
            p = self.strip(_ref(x.get('DW_AT_type'))); px = self.d.get(p)
            return '^D' if px and px['tag'] == 'DW_TAG_base_type' and px.get('DW_AT_name', '').strip('"') == 'long double' else '^v'
        if t == 'DW_TAG_enumeration_type': return {1: 'c', 2: 's', 4: 'i', 8: 'q'}.get(_num(x.get('DW_AT_byte_size')), 'i')
        if t == 'DW_TAG_array_type':
            n = 1
            for c in x['kids']:
                cx = self.d[c]
                if cx['tag'] == 'DW_TAG_subrange_type': n *= _num(cx.get('DW_AT_count')) or (_num(cx.get('DW_AT_upper_bound')) + 1)
            return f'[{n}{self.enc(_ref(x.get("DW_AT_type")), depth + 1)}]'
        if t in ('DW_TAG_class_type', 'DW_TAG_structure_type', 'DW_TAG_union_type'):
            if self.indirect(k): return '^v'
            o, c = ('(', ')') if t == 'DW_TAG_union_type' else ('{', '}')
            mem = [self.enc(_ref(self.d[m].get('DW_AT_type')), depth + 1) for m in x['kids']
                   if self.d[m]['tag'] == 'DW_TAG_member' and 'DW_AT_external' not in self.d[m] and 'DW_AT_declaration' not in self.d[m]]
            mem += [self.enc(_ref(self.d[m].get('DW_AT_type')), depth + 1) for m in x['kids'] if self.d[m]['tag'] == 'DW_TAG_inheritance']
            return f'{o}t={"".join(mem) or "C" * _num(x.get("DW_AT_byte_size"))}{c}'
        return '^v'
    def ret(self, k):
        if k is not None and self.indirect(k):
            return '!{r=' + 'q' * max(1, (_num(self.d[self.strip(k)].get('DW_AT_byte_size')) + 7) // 8) + '}'
        return self.enc(k)


def analyze(dylib):
    """what the program's calls to and from the library need beyond the generic adapter, from its DWARF:
      sret    exported functions returning a class through memory (the result's address: rdi vs x8);
      ldsigs  {exported function: encodings}: those with a long double anywhere (an argument, the result, *p);
      vslots  {type (the mangled name after _ZTV): {slot: encodings}}: the virtual functions of the library's classes
              that return through memory or carry a long double: a program's override of one is called by the
              library with Apple's convention and gets a typed entry (runtime/m64/m64load.c)"""
    dsym = dylib + '.dSYM'
    if not os.path.isdir(dsym): subprocess.run(['dsymutil', dylib, '-o', dsym], check=True, capture_output=True)
    dies = _dies(dsym); ty = Types(dies)
    exported = set(l.split()[-1][1:] for l in subprocess.run(['nm', '-gU', dylib], capture_output=True, text=True).stdout.splitlines() if l.strip())
    by_pc, sret, ldsigs = {}, set(), {}
    for k, d in dies.items():
        if d['tag'] != 'DW_TAG_subprogram': continue
        spec = dies.get(_ref(d.get('DW_AT_specification')) or -1, {})
        ln = (d.get('DW_AT_linkage_name') or spec.get('DW_AT_linkage_name') or '').strip('"')
        rt = _ref(d.get('DW_AT_type') or spec.get('DW_AT_type'))
        params = [_ref(dies[c].get('DW_AT_type')) for c in d['kids'] if dies[c]['tag'] == 'DW_TAG_formal_parameter']
        if not ln: continue
        encs = [ty.ret(rt)] + [ty.enc(p) for p in params]
        if 'DW_AT_low_pc' in d: by_pc[_num(d['DW_AT_low_pc'])] = (ln, encs, rt is not None and ty.indirect(rt))
        if ln not in exported: continue
        if rt is not None and ty.indirect(rt): sret.add(ln)
        if any('D' in e for e in encs) and d.get('DW_AT_low_pc'): ldsigs[ln] = encs
    # the library's vtables: each slot's function, from the dyld fixups (a rebase to the function's address)
    syms = sorted((int(l.split()[0], 16), l.split()[-1]) for l in subprocess.run(['nm', '-n', dylib], capture_output=True, text=True).stdout.splitlines()
                  if len(l.split()) == 3 and l.split()[1] in 'SsDd')
    fix = {}
    for l in subprocess.run(['xcrun', 'dyld_info', '-fixups', dylib], capture_output=True, text=True).stdout.splitlines():
        m = re.match(r'\s+\S+\s+\S+\s+(0x[0-9A-Fa-f]+)\s+rebase\s+(0x[0-9A-Fa-f]+)', l)
        if m: fix[int(m.group(1), 16)] = int(m.group(2), 16); continue
        m = re.match(r'\s+\S+\s+\S+\s+(0x[0-9A-Fa-f]+)\s+bind\s', l)
        if m: fix[int(m.group(1), 16)] = None   # a slot bound to another library (__cxa_pure_virtual): a slot all the same
    vslots, pure = {}, []
    for n, (a, s) in enumerate(syms):
        if not s.startswith('__ZTV'): continue
        end = syms[n + 1][0] if n + 1 < len(syms) else a + 4096
        # every slot to the vtable's end: one bound elsewhere (a pure virtual's __cxa_pure_virtual) is skipped, not the end.
        # Stopping there would leave out error_category::message (after the pure virtual name()): an override called
        # untyped writes the std::string it returns over the category object.
        for slot, at in enumerate(range(a + 16, end, 8)):
            if at not in fix: break
            f = fix[at]
            if f is None: pure.append((s[5:], slot)); continue
            e = by_pc.get(f)
            if e and (e[2] or any('D' in x for x in e[1])): vslots.setdefault(s[5:], {})[slot] = e[1]
    # A pure virtual has no code, so its slot's type comes from a class of the library that overrides it (the same
    # function, the same slot: a base at offset 0 is a prefix of the class's vtable). libc++'s error_category::message
    # is pure: without this the abstract class had no row, a program's category (derived from error_category itself)
    # got no typed entry for message(), and the library's call wrote the string over the category object (tests: cx2).
    # The bases come from the type_info objects: __si_class_type_info {vptr, name, base}, one public base at offset 0
    # (multiple inheritance is left out: its base offsets are data the fixups do not show).
    at_sym = {a: s for a, s in syms}
    bases = {}
    for a, s in syms:
        if not s.startswith('__ZTI'): continue
        bs = []
        b = at_sym.get(fix.get(a + 16) or -1)
        if b and b.startswith('__ZTI'): bs.append(b[5:])
        bases[s[5:]] = bs
    def ancestors(t, seen=None):
        seen = seen if seen is not None else set()
        for b in bases.get(t, []):
            if b not in seen: seen.add(b); ancestors(b, seen)
        return seen
    for t, slot in pure:
        if slot in vslots.get(t, {}): continue
        for d, ks in sorted(vslots.items()):
            if slot in ks and t in ancestors(d): vslots.setdefault(t, {})[slot] = ks[slot]; break
    return sorted(sret), ldsigs, vslots


def sret_names(dylib, log=say):
    names = analyze(dylib)[0]
    if not names: raise SystemExit('cxx_kit: no function of the library returns in memory, per its DWARF: the reader found nothing (it must find std::to_string)')
    return names


def ts_rename(dylib):
    """the library's type_info names (the strings of its _ZTS symbols) say std::__1, as the program's and an Intel
    Mac's do: typeid(std::string).name() reads the same, and a name compared with a program's (exceptions, dynamic_cast
    across images) matches. Only those strings change, in place (same length); the symbols keep std::__d. Returns the
    number of names changed."""
    import struct as st
    b = bytearray(open(dylib, 'rb').read())
    if st.unpack_from('<I', b, 0)[0] != 0xfeedfacf: raise SystemExit(f'cxx_kit: {dylib} is not a thin 64-bit Mach-O')
    ncmds = st.unpack_from('<I', b, 16)[0]; p = 32; segs = []
    for _ in range(ncmds):
        cmd, sz = st.unpack_from('<II', b, p)
        if cmd == 0x19: vm, vs, fo, fs = st.unpack_from('<QQQQ', b, p + 24); segs.append((vm, vs, fo))
        p += sz
    def off(a): return next((fo + a - vm for vm, vs, fo in segs if vm <= a < vm + vs), None)
    n = 0
    for l in subprocess.run(['nm', '-n', dylib], capture_output=True, text=True).stdout.splitlines():
        f = l.split()
        if len(f) != 3 or not f[2].startswith('__ZTS'): continue
        o = off(int(f[0], 16))
        if o is None: continue
        e = b.index(0, o); s = bytes(b[o:e])
        if NS_KIT.encode() in s: b[o:e] = s.replace(NS_KIT.encode(), NS_PROGRAM.encode()); n += 1
    open(dylib, 'wb').write(bytes(b))
    return n


def build(cache=None, dry=False, get=None, jobs=None):
    cache = cache or CACHE
    out = os.path.join(cache, f'kit-{VER}-r{RECIPE}')
    if all(os.path.isfile(os.path.join(out, f)) for f in (LIB, 'libdaisycxx.sret', 'libdaisycxx.ldsigs', 'libdaisycxx.vslots')): return out
    if dry:
        say(f'would fetch libc++ and libc++abi {VER} ({sum(p["size"] for p in PINS.values()) // 1024} KB) and build {out}/{LIB}'); return out
    src = {n: fetch(n, cache, get) for n in PINS}
    w = tempfile.mkdtemp(prefix='build-', dir=cache)
    try:
        for n, a in src.items():
            with tarfile.open(a) as tf: _safe_extract(tf, w)
        cx, ca = os.path.join(w, f'libcxx-{VER}.src'), os.path.join(w, f'libcxxabi-{VER}.src')
        gen = os.path.join(w, 'gen'); os.makedirs(gen)
        open(os.path.join(gen, '__config_site'), 'w').write(CONFIG_SITE)
        shutil.copy(os.path.join(cx, 'vendor/llvm/default_assertion_handler.in'), os.path.join(gen, '__assertion_handler'))
        abi = os.path.join(cx, 'include/__configuration/abi.h'); s = open(abi).read()
        if s.count(ABI_ANCHOR) != 1: raise SystemExit(f'cxx_kit: abi.h of libc++ {VER} does not have the string-layout block once')
        open(abi, 'w').write(s.replace(ABI_ANCHOR, ABI_NEW))
        sdk = subprocess.run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], capture_output=True, text=True).stdout.strip()
        cc = ['clang++', '-arch', 'arm64', '-isysroot', sdk, '-mmacosx-version-min=11.0', '-std=c++23', '-O2', '-g', '-fPIC', '-nostdinc++',
              '-I', gen, '-I', os.path.join(cx, 'include'), '-I', os.path.join(cx, 'src'), '-I', os.path.join(ca, 'include'),
              '-D_LIBCPP_BUILDING_LIBRARY', '-DLIBCXX_BUILDING_LIBCXXABI', '-D_LIBCPP_DISABLE_DEPRECATION_WARNINGS',
              '-fvisibility-inlines-hidden', '-w', f'-ffile-prefix-map={w}=libcxx']
        def comp(n):
            o = os.path.join(w, 'obj', n.replace('/', '_') + '.o')
            r = subprocess.run(cc + ['-c', os.path.join(cx, 'src', n + '.cpp'), '-o', o], capture_output=True, text=True)
            return n, r.returncode, r.stderr[-1500:]
        os.makedirs(os.path.join(w, 'obj'))
        say(f'building libc++ {VER} for arm64 with the x86-64 layouts ({len(SOURCES)} files)')
        with ThreadPoolExecutor(jobs or max(1, min(8, (os.cpu_count() or 2) - 1))) as ex:
            for n, rc, err in ex.map(comp, SOURCES):
                if rc: raise SystemExit(f'cxx_kit: {n}.cpp did not compile:\n{err}')
        tmpout = out + '.part'; shutil.rmtree(tmpout, ignore_errors=True); os.makedirs(tmpout)
        lib = os.path.join(tmpout, LIB)
        r = subprocess.run(['clang++', '-arch', 'arm64', '-isysroot', sdk, '-mmacosx-version-min=11.0', '-dynamiclib', '-nostdlib++',
                            '-install_name', '@rpath/' + LIB, '-o', lib] + sorted(os.path.join(w, 'obj', x) for x in os.listdir(os.path.join(w, 'obj'))) +
                           ['-lc++abi', '-Wl,-reexport-lc++abi', '-lSystem'], capture_output=True, text=True)
        if r.returncode: raise SystemExit('cxx_kit: the library did not link:\n' + r.stderr[-3000:])
        names, ldsigs, vslots = analyze(lib)
        if not names or not any('to_string' in x for x in names):
            raise SystemExit('cxx_kit: the DWARF reader found no function returning in memory (it must find std::to_string)')
        open(os.path.join(tmpout, 'libdaisycxx.sret'), 'w').write('\n'.join(names) + '\n')
        # long double functions and the virtual slots of the library's classes that need a typed call or entry
        open(os.path.join(tmpout, 'libdaisycxx.ldsigs'), 'w').write(''.join(f'{n}\t{" ".join(e)}\n' for n, e in sorted(ldsigs.items())))
        open(os.path.join(tmpout, 'libdaisycxx.vslots'), 'w').write(''.join(f'{t}\t{k}\t{" ".join(e)}\n' for t, ks in sorted(vslots.items()) for k, e in sorted(ks.items())))
        shutil.rmtree(lib + '.dSYM', ignore_errors=True)
        nts = ts_rename(lib)
        if not nts: raise SystemExit('cxx_kit: no std::__d type_info name was found to name std::__1 (there are hundreds)')
        subprocess.run(['strip', '-S', '-x', lib], check=True)
        subprocess.run(['codesign', '-s', '-', '-f', lib], check=True, capture_output=True)
        say(f'{out}/{LIB}: {os.path.getsize(lib)} bytes, {len(names)} functions return in memory')
        shutil.rmtree(out, ignore_errors=True); os.replace(tmpout, out)
        return out
    finally:
        shutil.rmtree(w, ignore_errors=True)


def selftest():
    fails = [0]
    def arm(name, ok, got=''):
        print(('ok   ' if ok else 'FAIL ') + name + ('' if ok else f': {got}')); fails[0] += not ok
    for n, p in PINS.items():
        arm(f'{n}: pinned by size and SHA-256, a release archive of this version', p['size'] > 0 and re.fullmatch(r'[0-9a-f]{64}', p['sha256'])
            and f'llvmorg-{VER}/' in p['url'] and p['url'].endswith('.src.tar.xz'), p)
    arm('the source list has the string, the streams, the locale and the file system', all(x in SOURCES for x in ('string', 'ios', 'locale', 'filesystem/operations')))
    arm('operator new and delete are left to libc++abi (not in the list)', 'new' not in SOURCES)
    arm('type_info compares by address, as on x86-64', '_LIBCPP_TYPEINFO_COMPARISON_IMPLEMENTATION 1' in CONFIG_SITE)
    arm('a program import is renamed into the kit namespace, same length, std:: names left alone',
        kit_name('__ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE4findEPKcmm') == '__ZNKSt3__d12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE4findEPKcmm'
        and kit_name('__ZNSt11logic_errorC2EPKc') == '__ZNSt11logic_errorC2EPKc' and '_LIBCPP_ABI_NAMESPACE __d' in CONFIG_SITE)
    blk = 'x\n' + ABI_ANCHOR + '\ny'
    arm('the abi.h edit takes out the alternate string layout and nothing else',
        'ALTERNATE_STRING_LAYOUT' not in blk.replace(ABI_ANCHOR, ABI_NEW) and blk.replace(ABI_ANCHOR, ABI_NEW).count('endif') == blk.count('endif'))
    with tempfile.TemporaryDirectory() as t:
        # a type_info name of the kit's namespace, beside a plain string that holds the same text: only the first changes
        src = os.path.join(t, 'ts.c'); lib = os.path.join(t, 'libts.dylib')
        open(src, 'w').write('const char ts[] __asm__("__ZTSNSt3__d3barE") = "NSt3__d3barE";\n'
                             'const char other[] = "NSt3__d3barE is not a type_info name";\n')
        r = subprocess.run(['clang', '-arch', 'arm64', '-dynamiclib', src, '-o', lib], capture_output=True, text=True)
        if r.returncode: arm('the type_info name rename (test library built)', False, r.stderr[-300:])
        else:
            n = ts_rename(lib); b = open(lib, 'rb').read()
            arm('a type_info name is renamed std::__d -> std::__1 in place, another string with the same text is not',
                n == 1 and b'NSt3__13barE\0' in b and b'NSt3__d3barE is not' in b, (n, b.count(b'NSt3__1')))
    with tempfile.TemporaryDirectory() as t:
        # a class whose vtable has a pure virtual (bound to __cxa_pure_virtual) before a function returning a std::string:
        # that slot must be found (the walk once stopped at the pure virtual)
        src = os.path.join(t, 'vt.cpp'); lib = os.path.join(t, 'libvt.dylib')
        # and a pure virtual returning a std::string (libc++'s error_category::message): its type from an override
        open(src, 'w').write('#include <string>\nstruct Cat { virtual ~Cat(); virtual const char *name() const = 0; virtual std::string message(int) const; };\n'
                             'Cat::~Cat() {}\nstd::string Cat::message(int k) const { return std::to_string(k); }\n'
                             'struct Gen : Cat { const char *name() const override { return "g"; } };\nGen g; const Cat &gen() { return g; }\n'
                             'struct Abs { virtual ~Abs(); virtual std::string message(int) const = 0; };\nAbs::~Abs() {}\n'
                             'struct Impl : Abs { std::string message(int k) const override; };\nstd::string Impl::message(int k) const { return std::to_string(k); }\n'
                             'const Abs &impl() { static Impl i; return i; }\n')
        r = subprocess.run(['clang++', '-arch', 'arm64', '-std=c++17', '-g', '-O1', '-dynamiclib', src, '-o', lib], capture_output=True, text=True)
        if r.returncode: arm('vtable walk (test library built)', False, r.stderr[-300:])
        else:
            vs = analyze(lib)[2]
            arm('a slot returning a class in memory after a pure virtual is found (error_category::message after name())',
                vs.get('3Cat', {}).get(3) == ['!{r=qqq}', '^v', 'i'], vs)
            arm('a pure virtual returning a class in memory gets its overrider\'s type (an abstract base: error_category::message)',
                vs.get('3Abs', {}).get(2) == ['!{r=qqq}', '^v', 'i'], {k: v for k, v in vs.items() if 'Abs' in k or 'Impl' in k})
    with tempfile.TemporaryDirectory() as t:
        def bad(url, dst): open(dst, 'wb').write(b'not the archive')
        try: fetch('libcxx', t, get=bad); arm('negative control: a download that is not the pinned archive is refused', False, 'accepted')
        except SystemExit as e: arm('negative control: a download that is not the pinned archive is refused', 'not the pinned source' in str(e), e)
        arm('the refused download is not left behind', not os.listdir(t), os.listdir(t))
    print(f'cxx_kit selftest: {fails[0]} failed'); return 1 if fails[0] else 0


def main(a):
    if a[:1] == ['--selftest']: return selftest()
    if a[:1] == ['lib']: print(build(dry='--dry-run' in a)); return 0
    print(__doc__); return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
