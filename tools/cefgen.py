#!/usr/bin/env python3
"""cefgen.py: the CEF bridge - a Windows program's libcef.dll answered by the Mac's Chromium Embedded Framework of the
same major version (docs/CODEGEN.md: CEF's V8 is the browser's own JIT, as Safari's is).

  cefgen.py pinned <major>                    the pin for that major (tools/cef.pin), or a named refusal
  cefgen.py fetch <major> <arch>              the pinned macOS minimal distribution, fetched and checked once, unpacked
                                              into the cache; prints its folder
  cefgen.py bridge <dist> <out.c> [--imports a,b] [--win-hash H]
                                              the bridge, generated from the distribution's own C headers (include/capi)
  cefgen.py helpers <app> <name> <arch> <dist>   the framework and the four helper bundles into <app>/Contents/Frameworks
  cefgen.py --selftest

The pin (tools/cef.pin) is CEF's own build index: for each major, the newest stable minimal distribution for macOS arm64
and x86_64, by file name, SHA-1 and size as CEF publishes them. A distribution is checked against both when it is
fetched, and its SHA-256 is recorded beside the unpacked copy in the cache then (a record of what was checked: the
unpacked copy itself is not hashed again on later use). (The index publishes no SHA-256; fetching every pinned
distribution to make one would be 14 GB.) Unpacking refuses members and links that leave the distribution's folder.

The bridge (tools/cef_bridge.c is its fixed half): every refcounted CEF type gets two faces - a proxy (a Mac object
handed to the program: Windows-convention functions that call the Mac's) and a wrapper (a program object handed to
CEF: Mac functions that call the program's with the Windows convention) - and every exported function a Windows-
convention forwarder. Arguments are converted by their type, read from the headers: objects to their other face,
arrays of objects (with their count) element by element, cef_window_info_t between the Windows and the Mac layout,
window handles (the program's HWND to its NSView), structures by value by the Windows x64 rules (up to 8 bytes in a
register, larger by address, returned through a hidden pointer), floating point by position."""
import sys; sys.dont_write_bytecode = True
import os, re, json, hashlib, shutil, subprocess, tempfile

H = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PIN = os.path.join(H, 'tools', 'cef.pin')
CACHE = os.environ.get('DAISY_CEF_CACHE') or os.path.expanduser('~/Library/Caches/DAISY/cef')
CDN = 'https://cef-builds.spotifycdn.com/'


def pinned(major):
    pins = json.load(open(PIN))['majors']
    p = pins.get(str(major))
    if not p:
        near = sorted(pins, key=int)
        raise SystemExit(f'cefgen: no Mac CEF pinned for major {major} (pinned: {near[0]}-{near[-1]}, {len(near)} majors)')
    return p


def _safe_extract(tf, where):
    """a distribution's members into where: none may leave it, by its name or by a link (the framework's own version
    links, Versions/Current -> A, stay inside and pass); Python's data filter as well where it has one"""
    for m in tf.getmembers():
        if m.name.startswith('/') or '..' in m.name.split('/'): raise SystemExit(f'cefgen: unexpected member {m.name}')
        if m.issym() or m.islnk():
            tgt = os.path.normpath(os.path.join(os.path.dirname(m.name), m.linkname) if m.issym() else m.linkname)
            if m.linkname.startswith('/') or tgt == '..' or tgt.startswith('../'):
                raise SystemExit(f'cefgen: a link that leaves the distribution: {m.name} -> {m.linkname}')
    try: tf.extractall(where, filter='data')
    except TypeError: tf.extractall(where)            # Python before 3.12: the checks above are the guard


def fetch(major, arch, get=None):
    """the pinned distribution's folder (unpacked, checked); get(url) -> bytes is for the selftest"""
    import urllib.request, urllib.parse, tarfile, io
    p = pinned(major)[{'arm64': 'arm64', 'x86_64': 'x86_64'}[arch]]
    d = os.path.join(CACHE, p['name'].replace('.tar.xz', '').replace('.tar.bz2', ''))
    ok = os.path.join(d, '.daisy-sha256')
    if os.path.isfile(ok): return d
    url = CDN + urllib.parse.quote(p['name'])
    def dl(u):
        with urllib.request.urlopen(urllib.request.Request(u, headers={'User-Agent': 'DAISY'}), timeout=600) as r: return r.read()
    data = (get or dl)(url)
    if len(data) != p['size'] or hashlib.sha1(data).hexdigest() != p['sha1']:
        raise SystemExit(f'cefgen: {url} is not the pinned distribution (size or SHA-1 differs)')
    t = tempfile.mkdtemp(prefix='daisy-cef.')
    try:
        with tarfile.open(fileobj=io.BytesIO(data)) as tf: _safe_extract(tf, t)
        top = os.path.join(t, os.listdir(t)[0])
        shutil.rmtree(d, ignore_errors=True); os.makedirs(CACHE, exist_ok=True); shutil.move(top, d)
        open(ok, 'w').write(hashlib.sha256(data).hexdigest() + '\n')
    finally: shutil.rmtree(t, ignore_errors=True)
    return d


# ---------------------------------------------------------------- the headers
def strip_comments(t):
    t = re.sub(r'/\*.*?\*/', ' ', t, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', t)


def headers(inc):
    """every header under <dist>/include: capi (the C API), internal (its types)"""
    out = []
    for sub in ('capi', os.path.join('capi', 'views'), 'internal', ''):
        d = os.path.join(inc, 'include', sub)
        if os.path.isdir(d): out += [os.path.join(d, f) for f in sorted(os.listdir(d)) if f.endswith('.h')]
    return out


STRUCT = re.compile(r'typedef\s+struct\s+_(cef_\w+_t)\s*\{(.*?)\}\s*(cef_\w+_t)\s*;', re.S)
FNPTR = re.compile(r'^(.*?)\(\s*CEF_CALLBACK\s*\*\s*(\w+)\s*\)\s*\((.*)\)$', re.S)
EXPORT = re.compile(r'CEF_EXPORT\s+([^;{}()]*?)\b(cef_\w+)\s*\(([^;{}]*?)\)\s*;', re.S)
ENUM = re.compile(r'typedef\s+enum\s*\w*\s*\{.*?\}\s*(\w+)\s*;', re.S)
TYPEDEF = re.compile(r'typedef\s+([\w\s\*]+?)\s+(\w+)\s*;')


def split_top(s, sep):
    out, depth, cur = [], 0, ''
    for ch in s:
        if ch in '({': depth += 1
        elif ch in ')}': depth -= 1
        if ch == sep and depth == 0: out.append(cur); cur = ''
        else: cur += ch
    if cur.strip(): out.append(cur)
    return [x.strip() for x in out if x.strip()]


def param(p):
    """(type text, name) of one parameter"""
    p = ' '.join(p.split())
    m = re.match(r'^(.*?)(\w+)$', p)
    if not m or not m.group(1).strip() or m.group(1).strip() in ('const', 'struct', 'unsigned', 'signed'): return p, ''
    return m.group(1).strip(), m.group(2)


def model(inc):
    """{'objects': {name: {'base': 'rc'|'sc'|parent, 'methods': [(ret, name, [(type, pname)])]}}, 'values': {name: [(type, field)]},
    'exports': [(ret, name, params)], 'ints': set of integer-like type names, 'text': {header name: text}}"""
    objs, vals, exps, ints, texts, capi = {}, {}, [], set(), {}, []
    for h in headers(inc):
        t = strip_comments(open(h, encoding='utf-8', errors='replace').read()); texts[os.path.basename(h)] = t
        rel = os.path.relpath(h, inc)
        if rel.startswith(os.path.join('include', 'capi')): capi.append(rel)
        for m in ENUM.finditer(t): ints.add(m.group(1))
        for m in TYPEDEF.finditer(t):
            base = m.group(1).split()[-1].replace('*', '')
            if base in ('int', 'int32_t', 'uint32_t', 'int64_t', 'uint64_t', 'int16_t', 'uint16_t', 'char', 'long', 'short', 'size_t', 'float', 'double') or base.endswith('_t') and base not in ('cef_string_utf16_t', 'cef_string_utf8_t', 'cef_string_wide_t'):
                if '*' not in m.group(1): ints.add(m.group(2))
        for m in STRUCT.finditer(t):
            name, body = m.group(3), m.group(2)
            mem = split_top(body, ';')
            first = ' '.join(mem[0].split()) if mem else ''
            base = None
            if first == 'cef_base_ref_counted_t base': base = 'rc'
            elif first == 'cef_base_scoped_t base': base = 'sc'
            else:
                pm = re.fullmatch(r'(?:struct\s+_)?(cef_\w+_t) base', first)
                if pm and pm.group(1) not in ('cef_base_ref_counted_t', 'cef_base_scoped_t'): base = pm.group(1)
            if base:
                meths = []
                for x in mem[1:]:
                    f = FNPTR.match(' '.join(x.split()))
                    if f: meths.append((' '.join(f.group(1).split()), f.group(2), [param(p) for p in split_top(f.group(3), ',')]))
                objs[name] = dict(base=base, methods=meths)
            else:
                vals[name] = [param(x) for x in mem if not FNPTR.match(' '.join(x.split()))]
        for m in EXPORT.finditer(t):
            ps = [param(p) for p in split_top(m.group(3), ',')]
            if ps == [('void', '')]: ps = []
            exps.append((' '.join(m.group(1).split()), m.group(2), ps))
    # an object type whose base is another object type keeps that type's base kind (cef_window_t: panel: view: rc)
    for n, o in objs.items():
        b, seen = o['base'], set()
        while b not in ('rc', 'sc') and b in objs and b not in seen: seen.add(b); b = objs[b]['base']
        o['root'] = b
    seen, uniq = set(), []
    for e in exps:
        if e[1] not in seen: seen.add(e[1]); uniq.append(e)
    return dict(objects=objs, values=vals, exports=uniq, ints=ints, text=texts, capi=capi)


def tname(t):
    """the type name a parameter's type text names: 'const struct _cef_frame_t*' -> ('cef_frame_t', 1, inner const)"""
    s = ' '.join(t.replace('*', ' * ').split())
    stars = s.count('*')
    words = [w for w in s.replace('*', ' ').split() if w not in ('const', 'struct', 'unsigned', 'signed')]
    base = words[-1] if words else ''
    if base.startswith('_cef_'): base = base[1:]
    const_inner = bool(re.search(r'\*\s*const\s*\*', s))
    return base, stars, const_inner


SIZES = {'int': 4, 'int32_t': 4, 'uint32_t': 4, 'float': 4, 'char': 1, 'uint8_t': 1, 'int16_t': 2, 'uint16_t': 2, 'short': 2,
         'int64_t': 8, 'uint64_t': 8, 'double': 8, 'size_t': 8, 'long': 8, 'int64': 8, 'uint64': 8, 'char16_t': 2}


def vsize(name, M, depth=0):
    """a value structure's size and alignment by the Windows x64 and Mac rules alike (no long, no bit fields)"""
    off, al = 0, 1
    for t, _ in M['values'].get(name, []):
        b, st, _ = tname(t)
        if st: s = a = 8
        elif b in SIZES: s = a = SIZES[b]
        elif b in M['ints']: s = a = 4 if b not in ('cef_time_t',) else 8
        elif b in M['values'] and depth < 4: s, a = vsize(b, M, depth + 1)
        else: s = a = 8
        off = (off + a - 1) // a * a + s; al = max(al, a)
    return (off + al - 1) // al * al, al


def classify(ps, k, M, direction=None):
    """the conversion of parameter k of a list ps"""
    t, n = ps[k]
    b, st, ci = tname(t)
    O = M['objects']
    prev = ps[k - 1] if k else None
    if b in O and st == 1: return ('obj', b)
    if b in O and st == 2:
        if prev and tname(prev[0])[0] == 'size_t' and prev[1].lower().endswith('count'):
            return ('objarr_in', b) if ci or t.strip().startswith('const') else ('objarr_out', b)
        return ('objout', b)
    if b == 'cef_window_info_t' and st == 1: return ('winfo', b)
    if b == 'cef_main_args_t' and st == 1: return ('margs', b)
    if b == 'cef_settings_t' and st == 1: return ('settings', b)
    if b == 'cef_window_handle_t' and st == 0: return ('hwnd', b)
    if b in ('cef_cursor_handle_t', 'cef_event_handle_t', 'cef_shared_texture_handle_t') and st == 0: return ('native', b)
    if b in M['values'] and st == 0 and b not in ('cef_string_utf16_t', 'cef_string_utf8_t', 'cef_string_wide_t'):
        return ('vs', b, vsize(b, M)[0])
    if b == 'double' and st == 0: return ('f64', b)
    if b == 'float' and st == 0: return ('f32', b)
    return ('plain', b)


def rclass(ret, M):
    return classify([(ret, 'r_')], 0, M)


def wtype(t, c):
    """the Windows-facing type of a parameter of a function the program calls"""
    if c[0] == 'vs': return 'uint64_t' if c[2] <= 8 else f'const {c[1]} *'
    return t


# hooks: (type, method) -> a C statement run in the wrapper before the program's function is called
HOOKS = {('cef_life_span_handler_t', 'on_after_created'): 'cef_after_created(a1);'}
# Windows-only exports a program may import: answered as Windows does when the feature is off
WIN_ONLY = {'cef_enable_highdpi_support': 'void', 'cef_set_osmodal_loop': 'void', 'cef_get_current_platform_thread_handle': 'ptr'}
SPECIAL_EXPORTS = {'cef_initialize', 'cef_execute_process', 'cef_api_hash', 'cef_shutdown', 'cef_string_utf16_clear', 'cef_string_utf16_set',
                   'cef_string_utf8_clear', 'cef_string_utf8_set'}


# names that go into the generated C as identifiers and literals: the program's own files name them (its imports), so
# anything that is not a plain C identifier of the expected shape is refused, never written into the source
NAME_CEF = re.compile(r'cef_[A-Za-z0-9_]{1,120}', re.ASCII)
NAME_C = re.compile(r'[A-Za-z_][A-Za-z0-9_]{0,120}', re.ASCII)
C = json.dumps   # a C string literal for an ASCII name (json's escapes are C's)


def safe_names(names, pat, what, refused):
    ok = []
    for n in names:
        if isinstance(n, str) and pat.fullmatch(n): ok.append(n)
        else:
            refused.append(n)
            print(f'cefgen: refused {what} {n!r}: not a plain C name, not written into the bridge', file=sys.stderr)
    return ok


def gen(M, imports=(), win_hash=None, elf_imports=()):
    """the generated half of the bridge (after tools/cef_bridge.c), and the names of exports it stops on (and the
    refused names, as their repr)"""
    O, out, regs, stops = M['objects'], [], [], []
    refused = []
    imports = safe_names(imports, NAME_CEF, 'a CEF import', refused)
    elf_imports = safe_names(elf_imports, NAME_C, 'a chrome_elf import', refused)
    M = dict(M, exports=[e for e in M['exports'] if e[1] in safe_names([e[1]], NAME_CEF, 'a CEF export', refused)])
    if win_hash is not None and not re.fullmatch(r'[0-9a-f]{40}', win_hash): refused.append(win_hash); win_hash = None
    stops += [f'refused: {r!r}' for r in refused]
    inc = ['/* generated by tools/cefgen.py from the pinned CEF\'s own C headers - do not edit */', '#include "w64.h"']
    inc += [f'#include "{h}"' for h in sorted(M['capi'])]
    if 'cef_api_hash.h' in M['text']: inc.append('#include "include/cef_api_hash.h"')
    out.append('\n'.join(inc) + '\n')
    out.append(open(os.path.join(H, 'tools', 'cef_bridge.c')).read())
    out.append('\n/* ---------------- generated */\n')
    rc_full = 'has_at_least_one_ref' in M['text'].get('cef_base_capi.h', '')
    for n in sorted(O):
        out.append(f'static void fill_px_{n}(void *t); static void fill_wr_{n}(void *t);\n'
                   f'#define TOMAC_{n}(p) ((void *)to_mac((void *)(p), sizeof({n}), fill_wr_{n}))\n'
                   f'#define TOAPP_{n}(p) ((void *)to_app((void *)(p), sizeof({n}), fill_px_{n}))\n')
    out.append(WINFO(M))
    out.append(SPECIAL_C(M, win_hash))

    def conv_in_app(ps, cl, pre, args, post, names):
        """program -> CEF (a proxy method or an export the program calls)"""
        for k, ((t, pn), c) in enumerate(zip(ps, cl)):
            a = names[k]
            if c[0] == 'obj': args.append(f'TOMAC_{c[1]}({a})')
            elif c[0] == 'objarr_in':
                cnt = names[k - 1]
                pre.append(f'void **x{k}_ = {a} ? calloc({cnt} + 1, sizeof(void *)) : 0; for (size_t i_ = 0; x{k}_ && i_ < {cnt}; i_++) x{k}_[i_] = TOMAC_{c[1]}({a}[i_]);')
                args.append(f'(void *)x{k}_'); post.append(f'free(x{k}_);')
            elif c[0] == 'objarr_out':
                cnt = names[k - 1]; args.append(a)
                post.append(f'for (size_t i_ = 0; {a} && {cnt} && i_ < *{cnt}; i_++) {a}[i_] = TOAPP_{c[1]}({a}[i_]);')
            elif c[0] == 'objout':
                pre.append(f'void *x{k}_ = {a} ? TOMAC_{c[1]}(*{a}) : 0;'); args.append(f'{a} ? (void *)&x{k}_ : 0')
                post.append(f'if ({a}) *{a} = TOAPP_{c[1]}(x{k}_);')
            elif c[0] == 'winfo':
                pre.append(f'cef_window_info_t x{k}_; memset(&x{k}_, 0, sizeof x{k}_); if ({a}) winfo_w2m((const void *){a}, &x{k}_);')
                args.append(f'{a} ? &x{k}_ : 0')
                if not t.strip().startswith('const'): post.append(f'if ({a}) winfo_m2w(&x{k}_, (void *){a});')
            elif c[0] == 'hwnd': args.append(f'(cef_window_handle_t)w64_view((void *){a})')
            elif c[0] == 'vs':
                pre.append(f'{c[1]} x{k}_; ' + (f'memcpy(&x{k}_, &{a}, sizeof x{k}_);' if c[2] <= 8 else f'x{k}_ = *{a};'))
                args.append(f'x{k}_')
            else: args.append(a)

    def ret_to_app(rc, call):
        if rc[0] == 'obj': return f'return TOAPP_{rc[1]}({call});'
        if rc[0] == 'hwnd': return f'(void)({call}); return 0;   /* not an HWND: the program gets none */'
        if rc[0] == 'native': return f'(void)({call}); return 0;'
        if rc[0] == 'vs':
            if rc[2] <= 8: return f'{rc[1]} r_ = {call}; uint64_t u_ = 0; memcpy(&u_, &r_, sizeof r_); return u_;'
            return f'*ret_ = {call}; return ret_;'
        if rc[0] == 'void' or rc[1] == 'void': return f'{call};'
        return f'return {call};'

    def wsig(rt, rc, name, params):
        """a Windows-convention function's head: (return type, parameter list)"""
        if rc[0] == 'vs': return ('uint64_t', params) if rc[2] <= 8 else (f'{rc[1]} *', [f'{rc[1]} *ret_'] + params)
        if rc[0] in ('hwnd', 'native'): return (rt, params)
        return (rt, params)

    # proxies: the program calls a Mac object's method
    for n in sorted(O):
        for rt, mn, ps in O[n]['methods']:
            ps = [p for p in ps]
            if ps and tname(ps[0][0])[0] in O: ps = ps[1:]           # self
            cl = [classify(ps, k, M) for k in range(len(ps))]
            rc = rclass(rt, M) if rt != 'void' else ('void', 'void')
            names = [f'a{k + 1}' for k in range(len(ps))]
            params = [f'{n} *self'] + [f'{wtype(t, c)} {nm}' for (t, _), c, nm in zip(ps, cl, names)]
            r_t, params = wsig(rt, rc, mn, params)
            pre, args, post = [], [], []
            conv_in_app(ps, cl, pre, args, post, names)
            call = f'm_->{mn}(m_' + ''.join(', ' + a for a in args) + ')'
            body = [f'{n} *m_ = ({n} *)CEF_HDR(self)->other;'] + pre
            if post and rc[1] != 'void':
                rv = 'void *' if rc[0] == 'obj' else rt
                body += [f'{rt} r0_ = {call};'] + post + [ret_to_app(rc, 'r0_')]
            else:
                body += [ret_to_app(rc, call)] + post
            out.append(f'static WINAPI64 {r_t} px_{n}__{mn}({", ".join(params)}) {{\n    ' + '\n    '.join(body) + '\n}\n')

    # wrappers: CEF calls a program object's method
    for n in sorted(O):
        for rt, mn, ps in O[n]['methods']:
            if ps and tname(ps[0][0])[0] in O: ps = ps[1:]
            cl = [classify(ps, k, M) for k in range(len(ps))]
            rc = rclass(rt, M) if rt != 'void' else ('void', 'void')
            names = [f'a{k + 1}' for k in range(len(ps))]
            params = [f'struct _{n} *self'] + [f'{t} {nm}' for (t, _), nm in zip(ps, names)]
            pre, vals, post, wt, wa = [], [], [], [], []
            hidden = rc[0] == 'vs' and rc[2] > 8
            if hidden: pre.append(f'{rc[1]} hr_;'); vals.append('(uint64_t)(uintptr_t)&hr_'); wt.append(f'{rc[1]} *'); wa.append('&hr_')
            vals.append('(uint64_t)(uintptr_t)a_'); wt.append('void *'); wa.append('a_')
            for k, ((t, _), c) in enumerate(zip(ps, cl)):
                a = names[k]
                if c[0] == 'obj': pre.append(f'void *y{k}_ = TOAPP_{c[1]}({a});'); v, ty = f'y{k}_', 'void *'
                elif c[0] == 'objarr_in':
                    cnt = names[k - 1]
                    pre.append(f'void **y{k}_ = {a} ? calloc({cnt} + 1, sizeof(void *)) : 0; for (size_t i_ = 0; y{k}_ && i_ < {cnt}; i_++) y{k}_[i_] = TOAPP_{c[1]}({a}[i_]);')
                    post.append(f'free(y{k}_);'); v, ty = f'y{k}_', 'void *'
                elif c[0] == 'objarr_out':
                    cnt = names[k - 1]; v, ty = a, 'void *'
                    post.append(f'for (size_t i_ = 0; {a} && {cnt} && i_ < *{cnt}; i_++) {a}[i_] = TOMAC_{c[1]}({a}[i_]);')
                elif c[0] == 'objout':
                    pre.append(f'void *y{k}_ = {a} ? TOAPP_{c[1]}(*{a}) : 0;'); v, ty = f'({a} ? (void *)&y{k}_ : 0)', 'void *'
                    post.append(f'if ({a}) *{a} = TOMAC_{c[1]}(y{k}_);')
                elif c[0] == 'winfo':
                    pre.append(f'win_window_info y{k}_; memset(&y{k}_, 0, sizeof y{k}_); if ({a}) winfo_m2w({a}, &y{k}_);')
                    v, ty = f'({a} ? (void *)&y{k}_ : 0)', 'void *'
                    if not t.strip().startswith('const'): post.append(f'if ({a}) winfo_w2m(&y{k}_, (void *){a});')
                elif c[0] in ('hwnd', 'native'): v, ty = '0', 'void *'
                elif c[0] == 'vs':
                    if c[2] <= 8: pre.append(f'uint64_t y{k}_ = 0; memcpy(&y{k}_, &{a}, sizeof {a});'); v, ty = f'y{k}_', 'uint64_t'
                    else: pre.append(f'{c[1]} y{k}_ = {a};'); v, ty = f'&y{k}_', f'{c[1]} *'
                elif c[0] == 'f64': v, ty = a, 'double'
                elif c[0] == 'f32': v, ty = a, 'float'
                else: v, ty = a, t
                wt.append(ty); wa.append(v)
                vals.append(f'bits_d({v})' if c[0] == 'f64' else f'bits_f({v})' if c[0] == 'f32' else f'(uint64_t)(uintptr_t)({v})' if ty.endswith('*') or c[0] in ('obj', 'objarr_in', 'objarr_out', 'objout', 'winfo', 'hwnd', 'native') else f'(uint64_t)({v})')
            # the return
            if rc[1] == 'void' or rc[0] == 'void': wr_t = 'void'
            elif hidden: wr_t = f'{rc[1]} *'
            elif rc[0] == 'vs': wr_t = 'uint64_t'
            elif rc[0] in ('obj',): wr_t = 'void *'
            elif rc[0] == 'f64': wr_t = 'double'
            elif rc[0] == 'f32': wr_t = 'float'
            else: wr_t = rt
            nv = len(vals)
            lifted = f'uint64_t v_[{nv}] = {{{", ".join(vals)}}}; uint64_t r_ = gcall((void *)a_->{mn}, {nv}, v_);'
            typed = f'(({wr_t} (WINAPI64 *)({", ".join(wt)}))a_->{mn})({", ".join(wa)})'
            hook = HOOKS.get((n, mn), '')
            body = [f'{n} *a_ = ({n} *)CEF_HDR(self)->other;', 'w64_thread_attach();']
            dflt = '' if wr_t == 'void' else (' {0}' if rc[0] == 'vs' and False else '')
            body.append(f'if (!a_->{mn}) ' + ('return;' if rt == 'void' else 'return 0;' if rc[0] != 'vs' else f'{{ {rc[1]} z_; memset(&z_, 0, sizeof z_); return z_; }}'))
            body += pre + ([hook] if hook else [])
            if wr_t == 'void':
                body += ['#if W64_LIFTED', '    ' + lifted, '    (void)r_;', '#else', f'    {typed};', '#endif'] + post
            else:
                if rc[0] == 'f64': conv_l, conv_t = 'double rv_; { uint64_t x_ = a64_last_x0(); memcpy(&rv_, &x_, 8); }', f'double rv_ = {typed};'
                elif rc[0] == 'f32': conv_l, conv_t = 'float rv_; { uint64_t x_ = a64_last_x0(); memcpy(&rv_, &x_, 4); }', f'float rv_ = {typed};'
                elif hidden: conv_l, conv_t = '(void)r_;', f'(void){typed};'
                elif rc[0] == 'vs': conv_l, conv_t = 'uint64_t rv_ = r_;', f'uint64_t rv_ = {typed};'
                elif rc[0] == 'obj': conv_l, conv_t = 'void *rv_ = (void *)(uintptr_t)r_;', f'void *rv_ = {typed};'
                else: conv_l, conv_t = f'{rt} rv_ = ({rt})r_;', f'{rt} rv_ = {typed};'
                body += ['#if W64_LIFTED', '    ' + lifted, '    ' + conv_l, '#else', '    ' + conv_t, '#endif'] + post
                if rc[0] == 'obj': body.append(f'return TOMAC_{rc[1]}(rv_);')
                elif hidden: body.append('return hr_;')
                elif rc[0] == 'vs': body.append(f'{rc[1]} o_; memcpy(&o_, &rv_, sizeof o_); return o_;')
                elif rc[0] == 'hwnd': body.append('return (cef_window_handle_t)w64_view((void *)rv_);')
                else: body.append('return rv_;')
            out.append(f'static {rt} wr_{n}__{mn}({", ".join(params)}) {{\n    ' + '\n    '.join(body) + '\n}\n')

    # the tables
    for n in sorted(O):
        o = O[n]
        for side, pfx in (('px', 'px_'), ('wr', 'wr_')):
            lines = []
            if o['base'] == 'rc': lines.append(f'fill_rc_{side}(t, {int(rc_full)});')
            elif o['base'] == 'sc': lines.append(f'fill_sc_{side}(t);')
            else: lines.append(f'fill_{side}_{o["base"]}(t);')
            for rt, mn, ps in o['methods']:
                lines.append(f'(({n} *)t)->{mn} = (__typeof__((({n} *)t)->{mn}))(void *){pfx}{n}__{mn};')
            out.append(f'static void fill_{side}_{n}(void *t) {{\n    ' + '\n    '.join(lines) + '\n}\n')

    # the exports
    known = {e[1] for e in M['exports']}
    for rt, en, ps in M['exports']:
        if en in SPECIAL_EXPORTS: regs.append((en, f'w_cef_{en}')); continue
        if 'wide' in en:
            out.append(f'static WINAPI64 uint64_t w_cef_{en}(void) {{ cef_stop("wchar_t is 16 bits on Windows and 32 on the Mac: the wide string functions are not carried", {C(en)}); }}\n')
            regs.append((en, f'w_cef_{en}')); stops.append(en); continue
        cl = [classify(ps, k, M) for k in range(len(ps))]
        rc = rclass(rt, M) if rt != 'void' else ('void', 'void')
        if any(c[0] in ('margs', 'settings') for c in cl):
            out.append(f'static WINAPI64 uint64_t w_cef_{en}(void) {{ cef_stop("an export taking start-up arguments the bridge has no case for", {C(en)}); }}\n')
            regs.append((en, f'w_cef_{en}')); stops.append(en); continue
        names = [f'a{k + 1}' for k in range(len(ps))]
        params = [f'{wtype(t, c)} {nm}' for (t, _), c, nm in zip(ps, cl, names)]
        r_t, params = wsig(rt, rc, en, params)
        pre, args, post = [], [], []
        conv_in_app(ps, cl, pre, args, post, names)
        ft = f'{rt} (*)({", ".join(t for t, _ in ps) or "void"})'
        call = f'(({ft})cfn({C(en)}))({", ".join(args)})'
        if post and rc[1] != 'void': body = pre + [f'{rt} r0_ = {call};'] + post + [ret_to_app(rc, 'r0_')]
        else: body = pre + [ret_to_app(rc, call)] + post
        out.append(f'static WINAPI64 {r_t} w_cef_{en}({", ".join(params) or "void"}) {{\n    ' + '\n    '.join(body) + '\n}\n')
        regs.append((en, f'w_cef_{en}'))
    for en in sorted(set(imports) - known):
        if en in WIN_ONLY:
            out.append(f'static WINAPI64 uint64_t w_cef_{en}(void) {{ return 0; }}   /* Windows only: nothing to do on the Mac */\n')
        else:
            out.append(f'static WINAPI64 uint64_t w_cef_{en}(void) {{ cef_stop("the program imports a CEF function the Mac CEF of this version does not have", {C(en)}); }}\n'); stops.append(en)
        regs.append((en, f'w_cef_{en}'))
    for en, fn in regs:
        out.append(f'__attribute__((used, section("__DATA,w64nat"))) static const w64_native r_cef_{en} = {{"libcef.dll", {C(en)}, (void *)({fn})}};\n')
    # chrome_elf.dll (crash reporting and the like the program's libraries ask it for): not on the Mac; every function
    # answers 0, as when it reports nothing to do
    for en in sorted(set(elf_imports)):
        out.append(f'static WINAPI64 uint64_t w_elf_{en}(void) {{ return 0; }}\n'
                   f'__attribute__((used, section("__DATA,w64nat"))) static const w64_native r_elf_{en} = {{"chrome_elf.dll", {C(en)}, (void *)(w_elf_{en})}};\n')
    return ''.join(out), stops


def WINFO(M):
    """cef_window_info_t: the Windows layout (cef_types_win.h of the same version: its fields follow the Mac header's
    version markers) and the two conversions"""
    mac = ' '.join(f for _, f in M['values'].get('cef_window_info_t', []))
    has = lambda f: re.search(r'\b' + f + r'\b', mac) is not None
    w = ['typedef struct {']
    if has('size'): w.append('  size_t size;')
    w += ['  uint32_t ex_style;', '  cef_string_t window_name;', '  uint32_t style;', '  cef_rect_t bounds;', '  void *parent_window;',
          '  void *menu;', '  int windowless_rendering_enabled;', '  int shared_texture_enabled;', '  int external_begin_frame_enabled;', '  void *window;']
    if has('runtime_style'): w.append('  int runtime_style;')
    w.append('} win_window_info;')
    bounds_m = 'm->bounds' if has('bounds') else None
    w2m = ['static void winfo_w2m(const void *wv, cef_window_info_t *m) {', '    const win_window_info *w = wv;']
    if has('size'): w2m.append('    m->size = sizeof *m;')
    w2m.append('    m->window_name = w->window_name;   /* the same UTF-16 string; CEF copies it */')
    if bounds_m: w2m.append('    m->bounds = w->bounds;')
    else: w2m.append('    m->x = w->bounds.x; m->y = w->bounds.y; m->width = w->bounds.width; m->height = w->bounds.height;')
    if has('parent_view'): w2m.append('    m->parent_view = (cef_window_handle_t)w64_view(w->parent_window);')
    for f in ('windowless_rendering_enabled', 'shared_texture_enabled', 'external_begin_frame_enabled', 'runtime_style'):
        if has(f): w2m.append(f'    m->{f} = w->{f};')
    if has('hidden'): w2m.append('    m->hidden = (w->style & 0x10000000u) == 0 && w->parent_window == 0 && !w->windowless_rendering_enabled ? 0 : 0;   /* WS_VISIBLE: shown */')
    w2m.append('}')
    m2w = ['static void winfo_m2w(const cef_window_info_t *m, void *wv) {', '    win_window_info *w = wv;']
    if has('size'): m2w.append('    w->size = sizeof *w;')
    m2w.append('    w->window_name = m->window_name;')
    m2w.append('    w->bounds = ' + ('m->bounds;' if bounds_m else '(cef_rect_t){m->x, m->y, m->width, m->height};'))
    for f in ('windowless_rendering_enabled', 'shared_texture_enabled', 'external_begin_frame_enabled', 'runtime_style'):
        if has(f): m2w.append(f'    w->{f} = m->{f};')
    m2w.append('    w->style = 0x50000000u;   /* WS_CHILD | WS_VISIBLE: a popup the program may adjust */')
    m2w.append('}')
    return '\n'.join(w + w2m + m2w) + '\n'


def SPECIAL_C(M, win_hash):
    """the exports written by hand: start-up, the API hash, strings"""
    st = ' '.join(f for _, f in M['values'].get('cef_settings_t', []))
    has = lambda f: re.search(r'\b' + f + r'\b', st) is not None
    fix = []
    if has('no_sandbox'): fix.append('s.no_sandbox = 1;')
    if has('multi_threaded_message_loop'):
        fix.append('int pump = s.multi_threaded_message_loop; s.multi_threaded_message_loop = 0;   /* no such thread on the Mac */')
        if has('external_message_pump'): fix.append('if (pump) s.external_message_pump = 1;')
    else: fix.append('int pump = 0;')
    for f in ('root_cache_path', 'cache_path', 'log_file', 'user_data_path'):
        if has(f): fix.append(f's16_path((cef_s16 *)&s.{f});')
    for f in ('resources_dir_path', 'locales_dir_path', 'browser_subprocess_path'):
        if has(f): fix.append(f'memset(&s.{f}, 0, sizeof s.{f});   /* the framework\'s own (and the helper bundles) */')
    if has('framework_dir_path'): fix.append('s16_from_utf8(fw, (cef_s16 *)&s.framework_dir_path);')
    if has('main_bundle_path'): fix.append('s16_from_utf8(bundle, (cef_s16 *)&s.main_bundle_path);')
    hashsig = M['text'].get('cef_api_hash.h', '')
    two = re.search(r'cef_api_hash\s*\(\s*int\s+\w+\s*,\s*int', hashsig) is not None
    plat = 'CEF_API_HASH_PLATFORM' in hashsig
    wh = json.dumps(win_hash) if win_hash else '0'
    api = (f'static WINAPI64 const char *w_cef_cef_api_hash(int v, int entry) {{\n'
           f'    static const char *win = {wh};   /* the Windows platform hash the program was built with (read from it at build) */\n'
           f'    if (entry == 0 && win) return win;\n'
           f'    return ((const char *(*)(int, int))cfn("cef_api_hash"))(v, entry);\n}}\n') if two else (
           f'static WINAPI64 const char *w_cef_cef_api_hash(int entry) {{\n'
           f'    static const char *win = {wh};   /* the Windows platform hash the program was built with (read from it at build) */\n'
           f'    if (entry == 0 && win) return win;\n'
           f'    return ((const char *(*)(int))cfn("cef_api_hash"))(entry);\n}}\n')
    if not plat: api = api.replace('if (entry == 0 && win) return win;', '(void)win;   /* this version\'s hash is the same on every platform */')
    return ('''
static cef_main_args_t mac_args(void) { cef_main_args_t a; memset(&a, 0, sizeof a); a.argc = *_NSGetArgc(); a.argv = *_NSGetArgv(); return a; }
static void app_paths(char *fw, size_t nf, char *bundle, size_t nb) {
    char exe[1024]; uint32_t n = sizeof exe; _NSGetExecutablePath(exe, &n);
    char *s = strrchr(exe, '/'); if (s) *s = 0;                       /* Contents/MacOS */
    snprintf(fw, nf, "%s/../Frameworks/Chromium Embedded Framework.framework", exe);
    snprintf(bundle, nb, "%s/../..", exe);
}
static void cef_after_created(struct _cef_browser_t *b) {   /* a windowed browser's view follows its parent's size */
    if (!b || !b->get_host) return;
    struct _cef_browser_host_t *h = b->get_host(b); if (!h) return;
    if (h->get_window_handle) cef_view_follow((void *)h->get_window_handle(h));
    h->base.release(&h->base);
}
static WINAPI64 int w_cef_cef_execute_process(const void *args, struct _cef_app_t *app, void *sandbox) {
    (void)args; (void)sandbox;
    cef_main_args_t a = mac_args();
    for (int k = 1; k < a.argc; k++) if (!strncmp(a.argv[k], "--type=", 7)) {   /* a subprocess: no Dock icon */
        id ns = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
        ((void (*)(id, SEL, long))objc_msgSend)(ns, sel_registerName("setActivationPolicy:"), 2);
        break;
    }
    return ((int (*)(const cef_main_args_t *, struct _cef_app_t *, void *))cfn("cef_execute_process"))(&a, TOMAC_cef_app_t(app), 0);
}
static WINAPI64 int w_cef_cef_initialize(const void *args, const cef_settings_t *in, struct _cef_app_t *app, void *sandbox) {
    (void)args; (void)sandbox;
    cef_main_args_t a = mac_args();
    cef_settings_t s; memset(&s, 0, sizeof s);
    if (in) memcpy(&s, in, in->size && in->size < sizeof s ? in->size : sizeof s);
    s.size = sizeof s;
    char fw[1200], bundle[1200]; app_paths(fw, sizeof fw, bundle, sizeof bundle);
    ''' + '\n    '.join(fix) + '''
    cef_mac_app();
    int r = ((int (*)(const cef_main_args_t *, const cef_settings_t *, struct _cef_app_t *, void *))cfn("cef_initialize"))(&a, &s, TOMAC_cef_app_t(app), 0);
    if (r && pump) cef_start_pump();   /* the program expected CEF to run its own loop: the Mac's main loop drives it */
    return r;
}
static WINAPI64 void w_cef_cef_shutdown(void) {
    cef_stop_pump();                   /* no message loop work after shutdown */
    ((void (*)(void))cfn("cef_shutdown"))();
}
''' + api + '''
static WINAPI64 void w_cef_cef_string_utf16_clear(cef_s16 *s) { s16_clear(s); }
static WINAPI64 int w_cef_cef_string_utf16_set(const uint16_t *src, size_t n, cef_s16 *out, int copy) {
    s16_clear(out);   /* the old value's destructor on its own side, before CEF writes */
    return ((int (*)(const uint16_t *, size_t, cef_s16 *, int))cfn("cef_string_utf16_set"))(src, n, out, copy);
}
typedef struct { char *str; size_t length; void (*dtor)(char *); } cef_s8;
static void s8_clear(cef_s8 *s) {
    if (!s) return;
    if (s->dtor && s->str) { if (cef_mac_owned((void *)s->dtor)) s->dtor(s->str); else { uint64_t v[1] = {(uint64_t)(uintptr_t)s->str}; wcall((void *)s->dtor, 1, v); } }
    s->str = 0; s->length = 0; s->dtor = 0;
}
static WINAPI64 void w_cef_cef_string_utf8_clear(cef_s8 *s) { s8_clear(s); }
static WINAPI64 int w_cef_cef_string_utf8_set(const char *src, size_t n, cef_s8 *out, int copy) {
    s8_clear(out);
    return ((int (*)(const char *, size_t, cef_s8 *, int))cfn("cef_string_utf8_set"))(src, n, out, copy);
}
''')


def win_hash_from(paths, mac_universal=None):
    """the Windows platform API hash a program was built with: a 40-hex string in its binaries beside CEF's universal
    hash (both are compiled in by libcef_dll_wrapper), or None"""
    for p in paths:
        try: b = open(p, 'rb').read()
        except OSError: continue
        hs = [(m.start(), m.group().decode()) for m in re.finditer(rb'(?<![0-9a-f])[0-9a-f]{40}(?![0-9a-f])', b)]
        if not hs: continue
        if mac_universal:
            at = next((o for o, h in hs if h == mac_universal), None)
            if at is None: continue
            near = sorted((abs(o - at), h) for o, h in hs if h != mac_universal and abs(o - at) < 512)
            if near: return near[0][1]
    return None


def helpers(app, name, arch, dist):
    """the framework and the helper bundles Chromium starts its subprocesses from, into <app>/Contents/Frameworks"""
    # the app's name goes into a compiler define and the helpers' Info.plist: a plain name only
    if not re.fullmatch(r'[A-Za-z0-9 ._-]{1,64}', name, re.ASCII): raise SystemExit(f'cefgen: refused the app name {name!r} for the helper bundles')
    fwd = os.path.join(app, 'Contents', 'Frameworks'); os.makedirs(fwd, exist_ok=True)
    src = os.path.join(dist, 'Release', 'Chromium Embedded Framework.framework')
    dst = os.path.join(fwd, 'Chromium Embedded Framework.framework')
    shutil.rmtree(dst, ignore_errors=True); shutil.copytree(src, dst, symlinks=True)
    exe = os.path.join(tempfile.mkdtemp(prefix='daisy-cefh.'), 'helper')
    r = subprocess.run(['clang', '-arch', arch, '-O2', '-mmacosx-version-min=11.0', '-DMAIN_EXE=' + C(name), os.path.join(H, 'tools', 'cef_helper.c'), '-o', exe], capture_output=True, text=True)
    if r.returncode: raise SystemExit('cefgen: helper: ' + r.stderr[-800:])
    made = []
    for kind in ('', ' (GPU)', ' (Renderer)', ' (Plugin)', ' (Alerts)'):
        hn = f'{name} Helper{kind}'
        hd = os.path.join(fwd, hn + '.app', 'Contents')
        os.makedirs(os.path.join(hd, 'MacOS'), exist_ok=True)
        shutil.copy2(exe, os.path.join(hd, 'MacOS', hn))
        plist = ('<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict>'
                 f'<key>CFBundleExecutable</key><string>{hn}</string><key>CFBundleIdentifier</key><string>com.nullmoth.daisy.cefhelper.{re.sub(r"[^A-Za-z0-9]", "", name + kind)}</string>'
                 f'<key>CFBundleName</key><string>{hn}</string><key>CFBundlePackageType</key><string>APPL</string>'
                 '<key>LSUIElement</key><string>1</string><key>LSMinimumSystemVersion</key><string>11.0</string></dict></plist>\n')
        open(os.path.join(hd, 'Info.plist'), 'w').write(plist)
        made.append(os.path.dirname(hd))
    for p in [dst] + made:
        c = subprocess.run(['codesign', '-s', '-', '-f', '--deep', p], capture_output=True, text=True)
        if c.returncode: raise SystemExit(f'cefgen: codesign {p}: {c.stderr.strip()}')
    return made


# ---------------------------------------------------------------- selftest
SAMPLE = {
 'include/internal/cef_string_types.h': '''
typedef unsigned short char16;
typedef struct _cef_string_utf16_t { char16* str; size_t length; void (*dtor)(char16* str); } cef_string_utf16_t;
typedef cef_string_utf16_t cef_string_t;
typedef cef_string_utf16_t* cef_string_userfree_t;
CEF_EXPORT int cef_string_utf16_set(const char16* src, size_t src_len, cef_string_utf16_t* output, int copy);
CEF_EXPORT void cef_string_utf16_clear(cef_string_utf16_t* str);
CEF_EXPORT int cef_string_utf8_to_utf16(const char* src, size_t src_len, cef_string_utf16_t* output);
CEF_EXPORT int cef_string_wide_set(const wchar_t* src, size_t src_len, void* output, int copy);
''',
 'include/internal/cef_types.h': '''
#include "include/internal/cef_string_types.h"
typedef struct _cef_rect_t { int x; int y; int width; int height; } cef_rect_t;
typedef struct _cef_size_t { int width; int height; } cef_size_t;
typedef enum { TID_UI, TID_IO } cef_thread_id_t;
typedef unsigned int cef_color_t;
typedef struct _cef_settings_t { size_t size; int no_sandbox; cef_string_t browser_subprocess_path; cef_string_t framework_dir_path;
  cef_string_t main_bundle_path; int multi_threaded_message_loop; int external_message_pump; cef_string_t cache_path;
  cef_string_t root_cache_path; cef_string_t resources_dir_path; cef_string_t locales_dir_path; } cef_settings_t;
#include "include/internal/cef_types_mac.h"
''',
 'include/internal/cef_types_mac.h': '''
typedef void* cef_window_handle_t;
typedef void* cef_cursor_handle_t;
typedef void* cef_event_handle_t;
typedef struct _cef_main_args_t { int argc; char** argv; } cef_main_args_t;
typedef struct _cef_window_info_t { size_t size; cef_string_t window_name; cef_rect_t bounds; int hidden; cef_window_handle_t parent_view;
  int windowless_rendering_enabled; int shared_texture_enabled; int external_begin_frame_enabled; cef_window_handle_t view; } cef_window_info_t;
''',
 'include/capi/cef_base_capi.h': '''
#include <stddef.h>
#include <wchar.h>
#define CEF_CALLBACK
#define CEF_EXPORT
#include "include/internal/cef_types.h"
typedef struct _cef_base_ref_counted_t { size_t size; void(CEF_CALLBACK* add_ref)(struct _cef_base_ref_counted_t* self);
  int(CEF_CALLBACK* release)(struct _cef_base_ref_counted_t* self); int(CEF_CALLBACK* has_one_ref)(struct _cef_base_ref_counted_t* self);
  int(CEF_CALLBACK* has_at_least_one_ref)(struct _cef_base_ref_counted_t* self); } cef_base_ref_counted_t;
typedef struct _cef_base_scoped_t { size_t size; void(CEF_CALLBACK* del)(struct _cef_base_scoped_t* self); } cef_base_scoped_t;
''',
 'include/capi/cef_browser_capi.h': '''
#include "include/capi/cef_base_capi.h"
struct _cef_frame_t; struct _cef_browser_host_t; struct _cef_client_t;
typedef struct _cef_frame_t { cef_base_ref_counted_t base;
  cef_string_userfree_t(CEF_CALLBACK* get_url)(struct _cef_frame_t* self);
  void(CEF_CALLBACK* load_url)(struct _cef_frame_t* self, const cef_string_t* url); } cef_frame_t;
typedef struct _cef_browser_t { cef_base_ref_counted_t base;
  struct _cef_browser_host_t*(CEF_CALLBACK* get_host)(struct _cef_browser_t* self);
  struct _cef_frame_t*(CEF_CALLBACK* get_main_frame)(struct _cef_browser_t* self);
  void(CEF_CALLBACK* get_frames)(struct _cef_browser_t* self, size_t* framesCount, struct _cef_frame_t** frames);
  double(CEF_CALLBACK* get_zoom)(struct _cef_browser_t* self); } cef_browser_t;
typedef struct _cef_browser_host_t { cef_base_ref_counted_t base;
  struct _cef_browser_t*(CEF_CALLBACK* get_browser)(struct _cef_browser_host_t* self);
  cef_window_handle_t(CEF_CALLBACK* get_window_handle)(struct _cef_browser_host_t* self);
  void(CEF_CALLBACK* set_zoom_level)(struct _cef_browser_host_t* self, double zoomLevel);
  cef_rect_t(CEF_CALLBACK* get_bounds)(struct _cef_browser_host_t* self);
  cef_size_t(CEF_CALLBACK* get_size)(struct _cef_browser_host_t* self, cef_size_t hint); } cef_browser_host_t;
CEF_EXPORT int cef_browser_host_create_browser(const cef_window_info_t* windowInfo, struct _cef_client_t* client, const cef_string_t* url, void* settings, void* extra_info, void* request_context);
''',
 'include/capi/cef_client_capi.h': '''
#include "include/capi/cef_browser_capi.h"
typedef struct _cef_life_span_handler_t { cef_base_ref_counted_t base;
  int(CEF_CALLBACK* on_before_popup)(struct _cef_life_span_handler_t* self, struct _cef_browser_t* browser, struct _cef_frame_t* frame,
      const cef_string_t* target_url, cef_window_info_t* windowInfo, struct _cef_client_t** client, int* no_javascript_access);
  void(CEF_CALLBACK* on_after_created)(struct _cef_life_span_handler_t* self, struct _cef_browser_t* browser);
  void(CEF_CALLBACK* on_progress)(struct _cef_life_span_handler_t* self, struct _cef_browser_t* browser, double progress);
  cef_rect_t(CEF_CALLBACK* get_view_rect)(struct _cef_life_span_handler_t* self, struct _cef_browser_t* browser); } cef_life_span_handler_t;
typedef struct _cef_client_t { cef_base_ref_counted_t base;
  struct _cef_life_span_handler_t*(CEF_CALLBACK* get_life_span_handler)(struct _cef_client_t* self); } cef_client_t;
''',
 'include/capi/cef_app_capi.h': '''
#include "include/capi/cef_client_capi.h"
typedef struct _cef_app_t { cef_base_ref_counted_t base;
  void(CEF_CALLBACK* on_before_command_line_processing)(struct _cef_app_t* self, const cef_string_t* process_type, void* command_line); } cef_app_t;
CEF_EXPORT int cef_execute_process(const cef_main_args_t* args, cef_app_t* application, void* windows_sandbox_info);
CEF_EXPORT int cef_initialize(const cef_main_args_t* args, const struct _cef_settings_t* settings, cef_app_t* application, void* windows_sandbox_info);
CEF_EXPORT void cef_shutdown(void);
CEF_EXPORT void cef_do_message_loop_work(void);
''',
 'include/capi/views/cef_view_capi.h': '''
#include "include/capi/cef_base_capi.h"
typedef struct _cef_view_t { cef_base_ref_counted_t base; int(CEF_CALLBACK* get_id)(struct _cef_view_t* self); } cef_view_t;
typedef struct _cef_panel_t { cef_view_t base; int(CEF_CALLBACK* get_child_count)(struct _cef_panel_t* self); } cef_panel_t;
''',
 'include/cef_api_hash.h': '''
#define CEF_API_HASH_UNIVERSAL "1111111111111111111111111111111111111111"
#define CEF_API_HASH_PLATFORM "2222222222222222222222222222222222222222"
CEF_EXPORT const char* cef_api_hash(int entry);
'''}


# the fixed half's harness (selftest): cef_bridge.c included with stubs for what the program's runtime gives it
FACES_HARNESS = r"""#include "w64.h"
#include <stdio.h>
void w64_thread_attach(void) {}
uint64_t a64_call64(uint64_t f, int n, const uint64_t *v) { (void)f; (void)n; (void)v; return 0; }
void *w64_view(void *h) { return h; }
int w64_hpath(const char *w, char *o, int n) { (void)w; (void)o; (void)n; return 0; }
#include "@BRIDGE@"
static void fill_a(void *t) { (void)t; }
static void fill_b(void *t) { (void)t; }
int main(void) {
    char *m = malloc(64), *g = malloc(64);
    void *p1 = to_app(m, 64, fill_a), *p1b = to_app(m, 64, fill_a), *p2 = to_app(m, 64, fill_b);
    printf("px_same=%d px_new=%d\n", p1 == p1b, p2 != p1 && CEF_HDR(p2)->other == m && CEF_HDR(p2)->fill == fill_b && to_app(m, 64, fill_b) == p2);
    void *w1 = to_mac(g, 64, fill_a), *w1b = to_mac(g, 64, fill_a), *w2 = to_mac(g, 64, fill_b);
    printf("wr_same=%d wr_new=%d\n", w1 == w1b, w2 != w1 && CEF_HDR(w2)->other == g && CEF_HDR(w2)->fill == fill_b);
    for (int i = 0; i < 200000; i++) { void *x = to_app((void *)(uintptr_t)(0x100000 + 64 * (uint64_t)i), 64, fill_a); cef_drop(x); }
    int tomb = 0; for (int k = 0; k < MAPN; k++) if (!cef_map[k].k && cef_map[k].kind) tomb++;
    printf("tombstones=%d\n", tomb);
    return 0;
}
"""


def selftest():
    fails = []
    def arm(name, ok, got=''):
        print(('ok    ' if ok else 'FAIL  ') + name + (f'   [{got}]' if not ok else ''))
        if not ok: fails.append(name)
    d = tempfile.mkdtemp(prefix='cefgen-')
    try:
        for p, t in SAMPLE.items():
            os.makedirs(os.path.dirname(os.path.join(d, p)), exist_ok=True); open(os.path.join(d, p), 'w').write('#pragma once\n' + t)   # (CEF's own are guarded)
        # the bridge includes capi headers by "include/capi/<name>", and capi/views ones by their own path
        M = model(d)
        O = M['objects']
        arm('the headers read: refcounted types, an inherited one (cef_panel_t on cef_view_t), value types, exports',
            {'cef_frame_t', 'cef_browser_t', 'cef_browser_host_t', 'cef_client_t', 'cef_life_span_handler_t', 'cef_app_t', 'cef_view_t', 'cef_panel_t'} <= set(O)
            and O['cef_panel_t']['base'] == 'cef_view_t' and O['cef_panel_t']['root'] == 'rc' and 'cef_rect_t' in M['values']
            and {'cef_initialize', 'cef_browser_host_create_browser', 'cef_api_hash'} <= {e[1] for e in M['exports']}, sorted(O))
        ps = O['cef_browser_t']['methods'][2][2][1:]
        arm('an out array of objects with its count is found by the count beside it', classify(ps, 1, M) == ('objarr_out', 'cef_frame_t'), classify(ps, 1, M))
        pp = O['cef_life_span_handler_t']['methods'][0][2][1:]
        arm('on_before_popup: the window info is converted both ways, the client is an in/out object',
            classify(pp, 3, M) == ('winfo', 'cef_window_info_t') and classify(pp, 4, M) == ('objout', 'cef_client_t') and classify(pp, 5, M) == ('plain', 'int'), [classify(pp, k, M) for k in range(len(pp))])
        arm('a structure by value is sized by the Windows x64 rules (cef_rect_t 16: by address; cef_size_t 8: in a register)',
            vsize('cef_rect_t', M)[0] == 16 and vsize('cef_size_t', M)[0] == 8 and rclass('cef_rect_t', M) == ('vs', 'cef_rect_t', 16), vsize('cef_rect_t', M))
        arm('a window handle and a double are told apart from plain values', rclass('cef_window_handle_t', M)[0] == 'hwnd' and classify([('double', 'z')], 0, M)[0] == 'f64', '')
        old = os.getcwd(); os.chdir(d)
        try: src, stops = gen(M, imports=['cef_enable_highdpi_support', 'cef_made_up'], win_hash='3' * 40, elf_imports=['SignalInitializeCrashReporting'])
        finally: os.chdir(old)
        arm('the generated bridge has both faces of each type, a forwarder per export, and registers them under libcef.dll',
            'static WINAPI64 struct _cef_browser_host_t* px_cef_browser_t__get_host(cef_browser_t *self)' in src and 'return TOAPP_cef_browser_host_t(m_->get_host(m_));' in src
            and 'static int wr_cef_life_span_handler_t__on_before_popup(' in src and 'if (a5) *a5 = TOMAC_cef_client_t(y4_);' in src
            and 'r_cef_cef_initialize = {"libcef.dll", "cef_initialize", (void *)(w_cef_cef_initialize)}' in src
            and 'fill_px_cef_view_t(t);' in src, '')
        arm('a structure returned by value over 8 bytes comes back through the hidden pointer on the Windows side',
            'static WINAPI64 cef_rect_t * px_cef_browser_host_t__get_bounds(cef_rect_t *ret_, cef_browser_host_t *self)' in src and '*ret_ = m_->get_bounds(m_); return ret_;' in src, '')
        arm('a structure by value of 8 bytes travels in a register both ways', 'uint64_t px_cef_browser_host_t__get_size(cef_browser_host_t *self, uint64_t a1)' in src
            and 'uint64_t y0_ = 0; memcpy(&y0_, &a1, sizeof a1);' in src, '')
        arm('a double from CEF to the program goes as its bits on arm64 (the lifted call puts it in xmm by position)', 'bits_d(a2)' in src and 'a64_last_x0()' in src, '')
        arm('the after-created hook makes a windowed browser\'s view follow its parent', 'cef_after_created(a1);' in src, '')
        arm('a Windows-only import is answered (no-op), an unknown one and the wide strings stop by name',
            'w_cef_cef_enable_highdpi_support(void) { return 0; }' in src and 'cef_made_up' in stops and 'cef_string_wide_set' in stops, stops)
        bad = 'cef_x(void){system("x");}//'
        old = os.getcwd(); os.chdir(d)
        try: hs, hstops = gen(M, imports=[bad, 'cef_ok_name'], elf_imports=['x"); system("y'], win_hash='3"; system("z')
        finally: os.chdir(old)
        arm('a hostile import name (C in it) is refused, logged and never written into the bridge; a plain one is kept',
            'system(' not in hs.split('/* ---------------- generated */')[1] and f'refused: {bad!r}' in hstops and 'w_cef_cef_ok_name' in hs, hstops)
        arm('chrome_elf.dll\'s functions the program imports answer 0 (no crash reporter on the Mac)', 'r_elf_SignalInitializeCrashReporting = {"chrome_elf.dll"' in src, '')
        arm('the program\'s Windows API hash answers cef_api_hash(0); the Mac\'s is used for anything else', 'static const char *win = "' + '3' * 40 + '"' in src and 'if (entry == 0 && win) return win;' in src, '')
        arm('settings: no sandbox, no multi-threaded loop (an external pump instead), the app\'s framework and bundle paths, Windows cache paths converted',
            all(x in src for x in ('s.no_sandbox = 1;', 's.multi_threaded_message_loop = 0;', 'if (pump) s.external_message_pump = 1;', 's16_from_utf8(fw, (cef_s16 *)&s.framework_dir_path);',
                                   's16_path((cef_s16 *)&s.cache_path);', 'memset(&s.resources_dir_path, 0, sizeof s.resources_dir_path);')), '')
        arm('the window info: the parent HWND becomes its NSView, the Windows layout keeps the version\'s size field',
            'm->parent_view = (cef_window_handle_t)w64_view(w->parent_window);' in src and 'typedef struct {\n  size_t size;\n  uint32_t ex_style;' in src, '')
        bd = os.path.join(d, 'b.c'); open(bd, 'w').write(src)
        for arch, extra in (('x86_64', []), ('arm64', ['-I', os.path.join(H, 'runtime', 'arm64')])):
            r = subprocess.run(['clang', '-arch', arch, '-fsyntax-only', '-Wno-everything', '-Werror=implicit-function-declaration', '-Werror=incompatible-pointer-types',
                                '-I', os.path.join(H, 'w64'), '-I', d] + extra + [bd], capture_output=True, text=True)
            arm(f'the generated bridge compiles against the w64 headers for {arch}', r.returncode == 0, r.stderr[-900:])
        # the fixed half itself, built with stubs and run: faces across address reuse, the map's tombstones
        hh = os.path.join(d, 'faces.c'); open(hh, 'w').write(FACES_HARNESS.replace('@BRIDGE@', os.path.join(H, 'tools', 'cef_bridge.c')))
        he = os.path.join(d, 'faces'); arch_ = os.uname().machine
        r = subprocess.run(['clang', '-arch', arch_, '-O1', '-w', '-I', os.path.join(H, 'w64'), '-I', os.path.join(H, 'runtime', 'arm64'), hh,
                            '-framework', 'CoreFoundation', '-lobjc', '-o', he], capture_output=True, text=True)
        if r.returncode: arm('the bridge\'s fixed half builds with stubs', False, r.stderr[-700:])
        else:
            got = dict(x.split('=', 1) for x in subprocess.run([he], capture_output=True, text=True, timeout=120).stdout.split() if '=' in x)
            arm('an object crossing again keeps its one face (same type, same address)', got.get('px_same') == '1' and got.get('wr_same') == '1', got)
            arm('an address reused for an object of another type gets a new face with that type\'s table, never the stale one',
                got.get('px_new') == '1' and got.get('wr_new') == '1', got)
            arm('200,000 objects made and released leave the map\'s tombstones bounded (lookups stay short)', int(got.get('tombstones', '99999')) < 1000, got)
        b = b'xx' + b'1' * 40 + b'\0\0' + b'3' * 40 + b'\0' + b'a' * 40
        hp = os.path.join(d, 'app.exe'); open(hp, 'wb').write(b'MZ' + b'\0' * 100 + b)
        arm('the Windows API hash is read from the program: the 40-hex string beside the universal one', win_hash_from([hp], '1' * 40) == '3' * 40, win_hash_from([hp], '1' * 40))
        arm('a program without the universal hash gives none (negative control)', win_hash_from([hp], '9' * 40) is None, '')
        pins = json.load(open(PIN))['majors']
        arm('the pin holds both Mac architectures for each major, by file name, SHA-1 and size', pins and all(
            set(v) == {'arm64', 'x86_64'} and all(v[a]['name'].endswith(('.tar.xz', '.tar.bz2')) and len(v[a]['sha1']) == 40 and v[a]['size'] > 1e7 for a in v) for v in pins.values()), len(pins))
        try: pinned(1); err = ''
        except SystemExit as ex: err = str(ex)
        arm('a major with no pin is refused by name (the program keeps the name-and-leave-out route)', 'no Mac CEF pinned for major 1' in err, err)
        global CACHE
        oc, CACHE = CACHE, os.path.join(d, 'cache'); asked = []
        try: fetch(int(sorted(pins, key=int)[-1]), 'arm64', get=lambda u: asked.append(u) or b'not the distribution'); err = ''
        except SystemExit as ex: err = str(ex)
        CACHE = oc
        arm('a download that is not the pinned distribution is refused', 'size or SHA-1 differs' in err and asked and asked[0].startswith(CDN), err)
        import tarfile as _tf, io as _io
        def tarball(links):
            b = _io.BytesIO()
            with _tf.open(fileobj=b, mode='w') as w:
                for name, target in links:
                    ti = _tf.TarInfo(name); ti.type = _tf.SYMTYPE; ti.linkname = target; w.addfile(ti)
            b.seek(0); return _tf.open(fileobj=b)
        bad_ = []
        for name, target in (('cef/Release/x', '/etc/passwd'), ('cef/Release/y', '../../../../home'), ('cef/z', '../..')):
            try: _safe_extract(tarball([(name, target)]), os.path.join(d, 'x1')); bad_.append(target)
            except SystemExit: pass
        try: _safe_extract(tarball([('cef/F.framework/Versions/Current', 'A')]), os.path.join(d, 'x2')); inside = True
        except SystemExit: inside = False
        arm('a distribution whose links leave its folder is refused; the framework\'s own Versions/Current link is kept', not bad_ and inside, bad_ or inside)
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print(f'{"PASS" if not fails else "FAIL"}: {len(fails)} failed')
    return 1 if fails else 0


def main():
    a = sys.argv[1:]
    if not a or a[0] in ('-h', '--help'): print(__doc__); return 0
    if a[0] == '--selftest': return selftest()
    if a[0] == 'pinned' and len(a) == 2: print(json.dumps(pinned(int(a[1])))); return 0
    if a[0] == 'fetch' and len(a) == 3: print(fetch(int(a[1]), a[2])); return 0
    if a[0] == 'bridge' and len(a) >= 3:
        opt = lambda k: a[a.index(k) + 1] if k in a else None
        M = model(a[1]); old = os.getcwd(); os.chdir(a[1])
        try: src, stops = gen(M, (opt('--imports') or '').split(',') if opt('--imports') else (), opt('--win-hash'))
        finally: os.chdir(old)
        open(a[2], 'w').write(src); print(f'bridge: {len(M["objects"])} types, {len(M["exports"])} exports, {len(stops)} stop by name' + (': ' + ', '.join(stops[:10]) if stops else '')); return 0
    if a[0] == 'helpers' and len(a) == 5: print('\n'.join(helpers(a[1], a[2], a[3], a[4]))); return 0
    print(__doc__); return 2


if __name__ == '__main__':
    sys.exit(main())
