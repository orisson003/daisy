#!/usr/bin/env python3
"""build_m64.py <x86_64 Mach-O program> <out dir> [--with <dylib or bundle>]... [--jobs N]: a 64-bit Intel Mac program
rewritten for Apple silicon (docs/MAC64.md): <out>/program (arm64: the lifted code of the program and of its own
libraries, with the m64 runtime) and one image file per x86-64 image (<out>/program.img for the program,
<out>/program.<k>.img for the others), each mapped at its address when the program starts. Static: nothing is
translated while the program runs.

  1. pe2mac/macho64.py reads the program and every library of its own it links (@rpath, @executable_path,
     @loader_path, a framework in its bundle: any x86-64 image that is not the Mac's), and any further image named with
     --with (a plug-in the program loads with dlopen, a bundle);
  2. each image gets a span of its own from 0x500000000000 up (they are position-independent), its code is found and
     lifted to C (pe2mac/lift_a64.py), and the binds between the program's own images are resolved here, from the
     images' export tries: only symbols of the Mac's libraries are bound when it starts;
  3. tools/m64sigs.py writes the SDK's prototype of every Mac function they import, as type encodings;
  4. clang compiles it all for arm64 with runtime/m64 and links the Mac libraries they link."""
import sys; sys.dont_write_bytecode = True
import json, os, re, shutil, struct, subprocess, tarfile
from concurrent.futures import ThreadPoolExecutor
H = os.path.dirname(os.path.dirname(os.path.abspath(__file__))); sys.path.insert(0, H); sys.path.insert(0, H + '/tools'); sys.path.insert(0, H + '/pe2mac')
from pe2mac.macho64 import MachO64, Disc, x86_64_slice  # noqa: E402

# bound eagerly by the loader: the lazy binder is never reached
SKIP = {'dyld_stub_binder'}
# Where the images go: the arm64 executable is position-independent and dyld places it just above the 4 GB page zero,
# where an x86-64 program's own base (0x100000000) is, so the program moves (it is position-independent too: every
# pointer in its data is in its rebase information, and its code reaches its data RIP-relative) to a span this process
# never uses for anything else; its libraries follow, each on a 16 MB boundary
M64_BASE = 0x500000000000
SYSTEM = ('/System/', '/usr/lib/', '/Library/Apple/')


def q(s): return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'


def is_x86_64(path):
    try:
        with open(path, 'rb') as f: head = f.read(16)
        if head[:4] == b'\xcf\xfa\xed\xfe': return int.from_bytes(head[4:8], 'little') == 0x01000007
        if head[:4] in (b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf'):
            x86_64_slice(open(path, 'rb').read(), path); return True
    except (OSError, SystemExit, ValueError): return False
    return False


def resolve(path, loader, exe, rpaths):
    """the file a load command names, or None (a library of the Mac's, or one that is not there)"""
    sub = lambda p: p.replace('@executable_path', os.path.dirname(exe)).replace('@loader_path', os.path.dirname(loader))
    if path.startswith('@rpath/'):
        for r in rpaths:
            c = os.path.join(sub(r), path[len('@rpath/'):])
            if os.path.isfile(c): return os.path.realpath(c)
        return None
    if path.startswith(('@executable_path', '@loader_path')):
        c = sub(path); return os.path.realpath(c) if os.path.isfile(c) else None
    if path.startswith(SYSTEM): return None
    return os.path.realpath(path) if os.path.isfile(path) else None


# Libraries of the Mac's that its Intel half has and its Apple-silicon half does not (they are in the x86-64 shared
# cache only, for Rosetta): an Intel program linking them gets the nearest library the Mac has for arm64. OpenSSL 0.9.8:
# LibreSSL's versioned libcrypto and libssl keep 0.9.8's functions and the start of its structures (DH: pad, version,
# p, g, length, pub_key, priv_key), which a program built against 0.9.8's headers reads directly (Transmission 3.00)
STANDINS = {'/usr/lib/libcrypto.0.9.8.dylib': ('/usr/lib/libcrypto.46.dylib', '/usr/lib/libcrypto.44.dylib', '/usr/lib/libcrypto.42.dylib'),
            '/usr/lib/libssl.0.9.8.dylib': ('/usr/lib/libssl.48.dylib', '/usr/lib/libssl.46.dylib', '/usr/lib/libssl.44.dylib')}


def mac_has(path):
    """the Mac's arm64 half can load this library (most are in the shared cache, not on disk: only dlopen tells)"""
    import ctypes
    try: ctypes.CDLL(path); return True
    except OSError: return False


def system_standins(imgs, log):
    """(the -l flags to drop, the arm64 libraries to load first) for the Mac libraries the images link that this Mac's
    arm64 half lacks"""
    drop, pre = set(), []
    for p, m, _ in imgs:
        for lp, weak in m.dylibs:
            if not lp.startswith('/usr/lib/') or mac_has(lp): continue
            drop.add('-l' + os.path.basename(lp)[3:].split('.')[0])
            sub = next((x for x in STANDINS.get(lp, ()) if mac_has(x)), None)
            if sub:
                if sub not in pre: pre.append(sub)
                log(f'build_m64: {os.path.basename(p)} links {lp}, which this Mac has for Intel code only: {sub} instead')
            elif not weak:
                log(f'build_m64: {os.path.basename(p)} links {lp}, which this Mac has for Intel code only and DAISY has nothing for: '
                    'a function of it stops the program by name when called')
    return drop, pre


def arm64_deps(imgs, exe):
    """libraries of the app's the images link that are arm64 already (a runtime tools/rt_swap.py replaced: Mono's
    libmonosgen in a Xamarin.Mac app): the arm64 program loads them itself before binding (their paths from the
    program's folder)"""
    out = []
    for p, m, _ in imgs:
        for lp, weak in m.dylibs:
            r = resolve(lp, p, exe, m.rpaths + imgs[0][1].rpaths)
            if r and not is_x86_64(r) and os.path.relpath(r, os.path.dirname(exe)) not in out: out.append(os.path.relpath(r, os.path.dirname(exe)))
    return out


def gather(src, extras, log):
    """[(path, MachO64, dynamic, deps)]: the program first, then its own libraries (and the --with images), every image after
    the ones it depends on; dynamic: loaded only when the program dlopens it"""
    exe = os.path.realpath(src)
    found, deps, dyn = {}, {}, {}
    def visit(p, dynamic, chain_rpaths):
        if p in found: dyn[p] = dyn[p] and dynamic; return
        m = MachO64(p); found[p] = m; dyn[p] = dynamic; deps[p] = []
        rps = m.rpaths + chain_rpaths
        for lp, weak in m.dylibs:
            r = resolve(lp, p, exe, rps)
            if r and is_x86_64(r):
                deps[p].append(r); visit(r, dynamic, rps)
            elif not r and not lp.startswith(SYSTEM) and not weak:
                log(f'build_m64: {os.path.basename(p)} links {lp}, which is not found next to it: the Mac is asked for it when it starts')
    visit(exe, False, [])
    for e in extras:
        e = os.path.realpath(e)
        if is_x86_64(e) and MachO64(e).ftype in (6, 8): visit(e, True, found[exe].rpaths)   # a dylib or a bundle
        else: log(f'build_m64: {e} has no x86-64 code: left as it is')
    order, seen = [], set()
    def topo(p):
        if p in seen: return
        seen.add(p)
        for d in deps[p]: topo(d)
        order.append(p)
    for p in list(found): topo(p)
    order.remove(exe)
    order = [exe] + order
    ix = {p: k for k, p in enumerate(order)}
    return [(p, found[p], dyn[p] if p != exe else False, [ix[d] for d in deps[p]]) for p in order]


def lib_base(path):
    """a library's span (--library): several may load into one host (an Electron app's .node modules), each with its
    own runtime, so each gets its own region, chosen from its name and size (8 GB apart, 2048 of them from 0x600000000000)"""
    import zlib
    st = os.stat(path)
    return 0x600000000000 + (zlib.crc32(f'{os.path.basename(path)}:{st.st_size}'.encode()) % 2048) * 0x200000000


def redirect(m, prefix, log):
    """the program's own copy of a library it linked in (Mono in a Xamarin.Mac launcher) given up for the arm64 build of
    that library the app now carries: each function of the program whose symbol starts with prefix gets, at its entry,
    jmp [rip+0] and an 8-byte slot (14 bytes), and the slot a bind to the same name, found in that library when the
    program starts. Its callers in the program then reach the arm64 function (the jump through the slot is a call to
    the Mac). Returns [(slot address, name)]; a function shorter than 14 bytes is said and left."""
    syms = sorted(m.symbols().items())
    starts = sorted(set(a for a, _ in syms) | set(m.function_starts()))
    out, short = [], []
    for a, n in syms:
        nm = n[1:] if n.startswith('_') else n
        if not nm.startswith(prefix): continue
        nxt = next((x for x in starts if x > a), a + 14)
        if nxt - a < 14: short.append(nm); continue
        m.img[a - m.base:a - m.base + 14] = b'\xff\x25\x00\x00\x00\x00' + b'\0' * 8
        out.append((a + 6, '_' + nm))
    if short: log(f'build_m64: {len(short)} {prefix}* functions are too short to send on (left as they are): {", ".join(short[:8])}')
    log(f'build_m64: {len(out)} {prefix}* functions of the program sent on to the app\'s arm64 library')
    return out


def build(src, out, jobs=None, log=print, extras=(), library=False, env=(), redirects=(), preloads=(), export_stubs=False):
    import lift_a64, m64sigs, buildcache
    os.makedirs(out, exist_ok=True)
    imgs = gather(src, extras, log)
    deps = [x[3] for x in imgs]; imgs = [x[:3] for x in imgs]
    if not library and imgs[0][1].entry is None: raise SystemExit('build_m64: not a program (no LC_MAIN): a library or plug-in is built with --library')
    if library and imgs[0][1].ftype not in (6, 8): raise SystemExit('build_m64: --library takes a dylib or a bundle')
    name0 = os.path.basename(imgs[0][0]) if library else 'program'
    base0 = lib_base(imgs[0][0]) if library else M64_BASE
    # spans: the program at M64_BASE, each further image after the last on a 16 MB boundary
    bases, nb = [], base0
    for p, m, _ in imgs:
        if not m.is_pie() and m.ftype == 2:
            log(f'build_m64: {os.path.basename(p)} is not position-independent (no MH_PIE): it keeps its own base, which the Mac may not leave free')
            bases.append(m.base)
        else: bases.append(nb)
        nb = (bases[-1] + m.size + 0x1ffffff) & ~0xffffff
    slides = [b - m.base for b, (_, m, _) in zip(bases, imgs)]
    exports = [{n: a + s for n, a in m.exports().items()} for (_, m, _), s in zip(imgs, slides)]
    index = {p: k for k, (p, _, _) in enumerate(imgs)}
    exe = imgs[0][0]
    flags, fws = [], set()
    for _, m, _ in imgs:
        fl, _own = m.link_flags()
        k = 0
        while k < len(fl):
            if fl[k] == '-framework':
                if fl[k + 1] not in fws: fws.add(fl[k + 1]); flags += fl[k:k + 2]
                k += 2; continue
            if fl[k] not in flags: flags.append(fl[k])
            k += 1
    # a library the program linked in, given up for the arm64 one the app carries (--redirect prefix): its functions
    # become jumps through binds, before the program is read for its code
    red = [x for pfx in redirects for x in redirect(imgs[0][1], pfx, log)]
    imgs[0][1].binds.extend((a, n, 0, False) for a, n in red)
    imgs[0][1].bind_lib.update((a, -2) for a, _ in red)
    redset = {a for a, _ in red}   # a flat lookup: no image of the program's has it, the Mac's process does
    # the Mac's libraries the images link that its arm64 half does not have: not linked; a stand-in loaded first
    std_drop, std_pre = system_standins(imgs, log)
    flags = [f for f in flags if f not in std_drop]
    # each image: lifted, its unwind rules, its binds (to the program's own images here, to the Mac at start)
    files, units, urows = [], [], []
    for k, ((p, m, dynamic), base, slide) in enumerate(zip(imgs, bases, slides)):
        ld = os.path.join(out, f'lift{k}'); os.makedirs(ld, exist_ok=True)
        # the lift of an image is kept by the hash of the image, where it is placed and the lifter's own source
        # (tools/buildcache.py): a conversion made again after a change to DAISY's runtime lifts nothing again
        lk = buildcache.key('lift 1', ('file', p), base, k, ('dir', os.path.join(H, 'pe2mac'), '.py'))
        tarp, metap = os.path.join(out, f'lift{k}.tar'), os.path.join(out, f'lift{k}.json')
        if buildcache.get('lift', lk, {'lift.tar': tarp, 'meta.json': metap}):
            with tarfile.open(tarp) as tf: tf.extractall(ld, filter='data') if sys.version_info >= (3, 12) else tf.extractall(ld)
            meta = json.load(open(metap)); log(f'build_m64: {os.path.basename(p)}: the lift reused (cache key {lk[:12]})')
        else:
            d = Disc(m, base); d.discover()
            lf = lift_a64.Lifter(d, 64)
            lf.safepoints = True     # loops poll for a signal waiting for the thread (runtime/m64/m64glue.c sig_deliver)
            emitted = lf.emit(f'm64p{k}', ld)
            meta = dict(files=[os.path.relpath(f, ld) for f in emitted], instructions=d.stats['instructions'], seeds=d.stats['seeds'],
                        blocks=lf.stats['blocks'], unl={x: len(v) for x, v in lf.unimpl.items()},
                        ras=sorted({i.address + i.size - base + m.base for i in d.insns.values() if i.mnemonic.startswith('call')}))
            with tarfile.open(tarp, 'w') as tf:
                for n in sorted(os.listdir(ld)): tf.add(os.path.join(ld, n), arcname=n)
            json.dump(meta, open(metap, 'w')); buildcache.put('lift', lk, {'lift.tar': tarp, 'meta.json': metap})
        os.remove(tarp); os.remove(metap)
        files += [(os.path.join(ld, f), ['-I', ld]) for f in meta['files']]
        unl = meta['unl']
        log(f'build_m64: {os.path.basename(p)}{" (loaded by dlopen)" if dynamic else ""}: {meta["instructions"]} instructions from '
            f'{meta["seeds"]} entries, {meta["blocks"]} blocks at {base:#x}, {sum(unl.values())} not lifted'
            f'{" " + str(dict(sorted(unl.items(), key=lambda kv: -kv[1])[:6])) if unl else ""}')
        ras = meta['ras']
        rules = m.unwind_rules(ras)
        for ra in sorted(rules):
            reg, off, sv, st, ls = rules[ra]
            so = ', '.join(str(sv.get(r, 0x7fff)) for r in m.REGS)
            urows.append((ra + slide, f'    {{{ra + slide:#x}ull, {st + slide:#x}ull, {ls + slide if ls else 0:#x}ull, {off}, {int(reg == "rbp")}, {{{so}}}}},'))
        if m.unwind_missing: log(f'build_m64: {os.path.basename(p)}: {m.unwind_missing} of {len(ras)} call sites have no unwind information')
        img = m.slid_image(slide); binds = []
        own = [resolve(lp, p, exe, m.rpaths + imgs[0][1].rpaths) for lp, _ in m.dylibs]
        lazy = m.code_binds()
        for a, s, add, weak in sorted(m.binds):
            lib = m.bind_lib.get(a, 1)
            mine = lib >= 1 and lib - 1 < len(own) and own[lib - 1] in index
            cands = [index[own[lib - 1]]] if mine else [k] if lib == 0 else [0] if lib == -1 else list(range(len(imgs))) if lib in (-2, -3) else []
            v = None if (k == 0 and a in redset) else next((exports[j][s] for j in cands if s in exports[j]), None)   # a redirect goes to the Mac's process, never back to the program's own copy
            if v is not None: struct.pack_into('<Q', img, a - m.base, (v + add) & 0xffffffffffffffff)
            elif mine:
                if not weak: log(f'build_m64: {os.path.basename(p)} imports {s} from {os.path.basename(own[lib - 1])}, which does not export it')
            else:
                # from libc++ (the library ordinal names it; a flat lookup of a std:: name too): bound to the kit's
                lp = m.dylibs[lib - 1][0] if 1 <= lib <= len(m.dylibs) else ''
                cxx = os.path.basename(lp).startswith('libc++.') or (lib < 0 and s.startswith(('__ZNSt3__1', '__ZNKSt3__1', '__ZTVNSt3__1', '__ZTINSt3__1', '__ZTSNSt3__1')))
                binds.append((a + slide, s, add, weak, a in lazy, cxx))
        with open(os.path.join(out, f'{name0}.img' if k == 0 else f'{name0}.{k}.img'), 'wb') as f: f.write(bytes(img))
        units.append((p, m, dynamic, base, slide, binds))
    # the Mac functions the images import: their prototypes
    base_of = lambda s: (s[1:] if s.startswith('_') else s).split('$')[0]
    names = sorted({base_of(s) for *_, binds in units for _, s, _, _, _, cx in binds if base_of(s) not in SKIP and not cx})
    # a function the program finds with dlsym("name") is called through the pointer it got: with no prototype it was
    # called untyped (a structure argument dropped, stack arguments read as 8-byte words where Apple packs 4-byte
    # ones). The C strings of an image that imports dlsym are the names it may ask for; those the SDK declares are
    # typed too, and the runtime's dlsym gives their pointers these types (m64load.c raw_dlsym)
    dlnames = set()
    for _, m, *_r, binds in units:
        if not any(base_of(s) == 'dlsym' for _, s, *_x in binds): continue
        cs = m.sect('__cstring', ('__TEXT',))
        if not cs: continue
        for w in bytes(m.b[cs['off']:cs['off'] + cs['size']]).split(b'\0'):
            if 3 <= len(w) <= 64 and re.fullmatch(rb'[A-Za-z_][A-Za-z0-9_]*', w): dlnames.add(w.decode())
            if len(dlnames) >= 4000: break
    if dlnames: log(f'build_m64: {len(dlnames)} names in C strings of images that call dlsym, typed when the SDK declares them')
    names = sorted(set(names) | {n for n in dlnames if n not in SKIP})
    # C++: the program's libc++ imports go to libc++ built with x86-64's layouts (tools/cxx_kit.py), placed beside the
    # program; its list of functions returning in memory marks those binds
    sret, ldsigs, vslots, literal = set(), {}, {}, {}
    import cxx_kit
    if any(cx for *_, binds in units for *_, cx in binds):
        kd = cxx_kit.build()
        shutil.copy2(os.path.join(kd, cxx_kit.LIB), os.path.join(out, cxx_kit.LIB))
        sret = {'_' + l.strip() for l in open(os.path.join(kd, 'libdaisycxx.sret')) if l.strip()}
        # functions with a long double: typed calls (their encodings, written by the kit from its DWARF)
        for l in open(os.path.join(kd, 'libdaisycxx.ldsigs')):
            n, _, e = l.rstrip('\n').partition('\t'); ldsigs['_' + n] = e.split()
        for l in open(os.path.join(kd, 'libdaisycxx.vslots')):
            t, k, e = l.rstrip('\n').split('\t'); vslots.setdefault(t, {})[int(k)] = e.split()
        used = {cxx_kit.kit_name(s) for *_, binds in units for _, s, _, _, _, cx in binds if cx}
        literal = {'cxx:' + s: ldsigs[s] for s in used if s in ldsigs}
        log(f'build_m64: C++: libc++ imports bound to {cxx_kit.LIB} (libc++ {cxx_kit.VER} with x86-64\'s layouts), {len(sret)} functions return in memory')
    # the selectors the program sends or implements (its images' method names): those of them the SDK declares with a
    # SIMD vector are typed from the headers, as the runtime cannot read such a method's own encoding
    sels = set()
    for _, m, *_r in units:
        mn = m.sect('__objc_methname', ('__TEXT',))
        if mn: sels.update(w.decode('ascii', 'replace') for w in bytes(m.b[mn['off']:mn['off'] + mn['size']]).split(b'\0') if w)
    ix = m64sigs.generate(os.path.join(out, 'm64_sigs.m'), names, sorted(fws | {'Foundation'}), literal=literal, selectors=sels)
    g = ['/* generated by tools/build_m64.py - do not edit */', '#include "m64.h"', 'extern const m64_sig m64_sigs[];']
    nbind = 0
    for k, (p, m, dynamic, base, slide, binds) in enumerate(units):
        rows = []
        for a, s, add, weak, lazyb, cx in binds:
            if base_of(s) in SKIP: continue
            if cx: s = cxx_kit.kit_name(s)   # std::__1 -> the kit's std::__d (tools/cxx_kit.py NS_KIT)
            nm = s[1:] if s.startswith('_') else s
            sig = ix.get('cxx:' + s, -1) if cx else ix.get(base_of(s), -1)
            rs = cx and s in sret and sig < 0   # a typed call carries its own result through memory ("!")
            fl = (1 if weak else 0) | (2 if sig >= 0 or lazyb or rs else 0) | (4 if cx else 0) | (8 if rs else 0)
            rows.append(f'    {{{a:#x}ull, {q(nm)}, {add}, {fl}u, {sig}}},')
        nbind += len(rows)
        mv = lambda a, slide=slide: a + slide if a else 0
        ob = {n: (mv(a), c) for n, (a, c) in m.objc().items()}
        t0 = m.tlv(); tl = (mv(t0[0]), t0[1], mv(t0[2]), t0[3], t0[4])
        inits = [mv(a) for a in m.inits()]
        ex = sorted((n[1:] if n.startswith('_') else n, a) for n, a in exports[k].items())
        vrows = [(sa + slide, ''.join(e)) for sa, e in m.cxx_overrides(vslots, cxx_kit.kit_name)] if vslots else []
        if vrows: log(f'build_m64: {os.path.basename(p)}: {len(vrows)} overrides of libc++ virtual functions get typed entries')
        g += [f'extern const a64_mod64 m64p{k}_mod;', f'static const m64_bind binds{k}[] = {{'] + rows + ['    {0, 0, 0, 0, -1}};',
              f'static const uint32_t deps{k}[] = {{' + ', '.join(f'{x}u' for x in deps[k]) + ('' if deps[k] else '0') + '};',
              f'static const uint64_t inits{k}[] = {{' + ', '.join(f'{a:#x}ull' for a in inits) + ('' if inits else '0') + '};',
              f'static const m64_export exports{k}[] = {{' + ''.join(f'{{{q(n)}, {a:#x}ull}}, ' for n, a in ex) + '{0, 0}};',
              f'static const m64_vslot vslots{k}[] = {{' + ''.join(f'{{{a:#x}ull, {q(t)}}}, ' for a, t in vrows) + '{0, 0}};',
              f'static const m64_image img{k} = {{',
              f'    {q(os.path.basename(p))}, {q(os.path.relpath(p, os.path.dirname(exe)))}, {base:#x}ull, {m.size:#x}ull, {mv(m.entry) if k == 0 and m.entry else 0:#x}ull, binds{k}, {len(rows)}u, inits{k}, {len(inits)}u,',
              '    ' + ', '.join(f'{ob[n][0]:#x}ull, {ob[n][1]}ull' for n in ('__objc_classlist', '__objc_nlclslist', '__objc_catlist', '__objc_nlcatlist',
                                                                         '__objc_selrefs', '__objc_protolist', '__objc_protorefs')) + ',',
              '    ' + ', '.join(f'{v:#x}ull' for v in tl) + ',',
              f'    &m64p{k}_mod, exports{k}, {len(ex)}u, {int(dynamic)}u, {k}u, deps{k}, {len(deps[k])}u, vslots{k}, {len(vrows)}u}};']
    # a program that replaces operator new and delete: this executable's own forward to it (runtime/m64/m64new.cpp)
    NEWS = ('__Znwm', '__Znam', '__ZdlPv', '__ZdaPv', '__ZdlPvm', '__ZdaPvm')
    newrepl = [exports[0].get(n, 0) for n in NEWS]
    if newrepl[0] or newrepl[2]:
        g += ['const uint64_t m64_new_guest[6] = {' + ', '.join(f'{a:#x}ull' for a in newrepl) + '};']
        log(f'build_m64: the program replaces operator new/delete ({", ".join(n[1:] for n, a in zip(NEWS, newrepl) if a)}): the library allocates through it')
    urows.sort()
    pre = arm64_deps(imgs, exe) + [x for x in preloads if x not in arm64_deps(imgs, exe)] + [x for x in std_pre if x not in preloads]
    if pre: log(f'build_m64: arm64 libraries of the app\'s loaded first: {", ".join(pre)}')
    g += ['const char *const m64_preload[] = {' + ''.join(q(x) + ', ' for x in pre) + '0};',
          # environment the program starts with (NODE_OPTIONS=--jitless for a packaged Node): put before any value it has
          'const char *const m64_env[] = {' + ''.join(q(x) + ', ' for x in env) + '0};']
    g += ['static const m64_urule urules[] = {'] + [r for _, r in urows] + ['    {0, 0, 0, 0, 0, {0}}};',
          'static const m64_image *const images[] = {' + ', '.join(f'&img{k}' for k in range(len(units))) + '};',
          f'const m64_program m64_prog = {{images, {len(units)}u, m64_sigs, {len(ix)}u, urules, {len(urows)}u}};']
    open(os.path.join(out, 'm64_image.c'), 'w').write('\n'.join(g) + '\n')
    log(f'build_m64: {len(units)} images, {nbind} imports from the Mac ({len(ix)} with an SDK prototype), {len(urows)} unwind rules')
    # compile and link
    rt = os.path.join(H, 'runtime')
    inc = ['-I', rt + '/m64', '-I', rt + '/arm64']
    cc = ['clang', '-arch', 'arm64', '-mmacosx-version-min=11.0', '-O2', '-w', '-fno-strict-aliasing', f'-ffile-prefix-map={H}=.', f'-ffile-prefix-map={out}=.'] + (['-DM64_LIBRARY'] if library else [])
    srcs = files + [(os.path.join(rt, 'm64', x), ['-fexceptions'] if x == 'm64glue.c' else ['-std=c++17'] if x.endswith('.cpp') else [])
                    for x in ('m64glue.c', 'm64abi.c', 'm64load.c', 'm64posix.c', 'm64objc.m', 'm64exc.mm', 'm64test.m') + (('m64new.cpp',) if newrepl[0] or newrepl[2] else ())] + \
           [(os.path.join(out, 'm64_image.c'), []), (os.path.join(out, 'm64_sigs.m'), [])]
    if library or export_stubs:
        # each export of the library: a function becomes a stub into its lifted code (x16 = the program's address, then
        # the untyped entry, as a callback pool slot does); a variable an absolute symbol at its address in the image.
        # A program's own exports too, with --export-stubs: an arm64 runtime it hands its code to looks them up by name
        # (Mono's DllImport("__Internal") of a Xamarin.Mac launcher's xamarin_* functions, through dlsym)
        m0 = imgs[0][1]; code = [(x['addr'] + slides[0], x['addr'] + x['size'] + slides[0]) for x in m0.sects if x['flags'] & 0x80000400]
        asm, syms = ['.text', '.p2align 2'], []
        skip = {'_main', '__mh_execute_header', '__mh_dylib_header', '__mh_bundle_header'} | {n for _, n in red}
        for n, a in sorted(exports[0].items()):
            if n in skip or n.startswith(('_m64', '_a64_', '_g_cbt')) or (not library and not any(lo <= a < hi for lo, hi in code)): continue
            qn = '"' + n + '"'
            syms.append(n)
            if any(lo <= a < hi for lo, hi in code):
                asm += [f'.globl {qn}', f'{qn}:', ' ldr x16, 1f', ' b _m64_entry_tramp', ' .p2align 3', f'1: .quad {a:#x}']
            else: asm += [f'.globl {qn}', f'.set {qn}, {a:#x}']
        open(os.path.join(out, 'm64_exports.s'), 'w').write('\n'.join(asm) + '\n')
        open(os.path.join(out, 'm64_exports.txt'), 'w').write(''.join(x + '\n' for x in syms))
        srcs.append((os.path.join(out, 'm64_exports.s'), []))
        log(f'build_m64: {len(syms)} exports carried ({sum(1 for l in asm if l.startswith(" ldr"))} functions)')
    # each object kept by the hash of its source, the headers in its include folders, the options and the compiler:
    # after a change to one runtime file only that file compiles again (the lifted program's shards are reused)
    ccid = subprocess.run(['clang', '--version'], capture_output=True, text=True).stdout + subprocess.run(['xcrun', '--sdk', 'macosx', '--show-sdk-version'], capture_output=True, text=True).stdout
    hdig = {}
    def hdirs(args): return [args[i + 1] for i, a in enumerate(args) if a == '-I' and i + 1 < len(args)]
    def comp(job):
        f, extra = job
        o = os.path.join(out, 'obj', (os.path.relpath(f, out) if f.startswith(out + os.sep) else os.path.basename(f)).replace(os.sep, '_').rsplit('.', 1)[0] + '.o')
        cx = ['clang++'] + cc[1:] if f.endswith(('.mm', '.cpp')) else cc
        for dd in hdirs(inc + extra):
            if dd not in hdig: hdig[dd] = buildcache.key(('dir', dd, ('.h', '.inc', '.def')))
        ok_ = buildcache.key('cc 1', ccid, *[x.replace(out, '<out>').replace(H, '<H>') for x in cx + inc + extra], ('file', f),
                             *[hdig[dd] for dd in hdirs(inc + extra)])
        if buildcache.get('obj', ok_, {'o': o}): return o, 0, ''
        r = subprocess.run(cx + inc + extra + ['-c', f, '-o', o], capture_output=True, text=True)
        if r.returncode == 0: buildcache.put('obj', ok_, {'o': o})
        return o, r.returncode, r.stderr[-800:]
    os.makedirs(os.path.join(out, 'obj'), exist_ok=True)
    objs = []
    with ThreadPoolExecutor(jobs or max(1, (os.cpu_count() or 2) - 1)) as ex_:
        for o, rc, err in ex_.map(comp, srcs):
            if rc: raise SystemExit(f'build_m64: {o}: {err}')
            objs.append(o)
    prog = os.path.join(out, name0)
    # a library: the host's symbols (napi_*, a JVM's) are found when it is loaded, and only the original's exports are
    # visible (several such libraries each carry a runtime)
    lk = (['-dynamiclib' if imgs[0][1].ftype == 6 else '-bundle', '-undefined', 'dynamic_lookup', '-Wl,-exported_symbols_list,' + os.path.join(out, 'm64_exports.txt')]
          + (['-install_name', imgs[0][1].install_name or '@rpath/' + name0] if imgs[0][1].ftype == 6 else [])) if library else []
    r = subprocess.run(['clang', '-arch', 'arm64', '-mmacosx-version-min=11.0', '-o', prog] + lk + objs + flags + ['-framework', 'Foundation', '-lobjc', '-lffi', '-lc++'],
                       capture_output=True, text=True)
    if r.returncode: raise SystemExit('build_m64: link failed:\n' + '\n'.join(l for l in r.stderr.splitlines() if 'error' in l or 'ndefined' in l or '"_' in l)[:3000])
    rep = dict(program=prog, images=[dict(path=p, base=hex(b), dynamic=dy) for (p, _, dy, b, _, _) in units], imports=nbind, typed=len(ix),
               frameworks=sorted(fws), unwind_rules=len(urows))
    json.dump(rep, open(os.path.join(out, 'build_m64.json'), 'w'), indent=1)
    log(f'build_m64: {prog} ({os.path.getsize(prog)} bytes)')
    return rep


if __name__ == '__main__':
    a = sys.argv[1:]
    jobs, extras = None, []
    if '--jobs' in a: k = a.index('--jobs'); jobs = int(a[k + 1]); del a[k:k + 2]
    while '--with' in a: k = a.index('--with'); extras.append(a[k + 1]); del a[k:k + 2]
    lib = '--library' in a
    if lib: a.remove('--library')
    env, reds = [], []
    while '--env' in a: k = a.index('--env'); env.append(a[k + 1]); del a[k:k + 2]
    while '--redirect' in a: k = a.index('--redirect'); reds.append(a[k + 1]); del a[k:k + 2]
    pres = []
    xs = '--export-stubs' in a
    if xs: a.remove('--export-stubs')
    while '--preload' in a: k = a.index('--preload'); pres.append(a[k + 1]); del a[k:k + 2]   # a path from the program's folder
    if len(a) != 2: print(__doc__); sys.exit(2)
    build(os.path.abspath(a[0]), os.path.abspath(a[1]), jobs, extras=extras, library=lib, env=env, redirects=reds, preloads=pres, export_stubs=xs)
