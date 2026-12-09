#!/usr/bin/env python3
"""elf2mac.py: Linux programs into native Mac programs (DAISY 1.3 section D, docs/LINUX.md).

  elf2mac.py identify <file or folder>         one JSON line: what it is (ELF, AppImage, .deb, .rpm, tar, snap, ...),
                                                its machine, how it links, what it needs, and the route DAISY takes
  elf2mac.py unpack <package> <out folder>     any package identify names (AppImage, .deb, .rpm, tar.*, makeself, snap)
                                                becomes a folder (its Linux "/"); one JSON line: the folder, what was
                                                refused, and the programs in it best first ({path, score, why})
  elf2mac.py rank <folder> [name]               the programs in an unpacked folder, best first
  elf2mac.py debfetch <amd64|arm64> <out> [--deb] <package> ...   named Debian 13 packages (pinned, checked), unpacked or saved
  elf2mac.py build <elf> <out folder> [--name N] [--arch arm64] [--root <package folder>] [--kit <userland folder>]
                    [--dlopen libA.so.1,libB.so] [--no-cache]
                                                an x86-64 Linux program -> a native arm64 Mac program (a dynamic one
                                                linked at build time with its DT_NEEDED libraries from --root): its code
                                                lifted by pe2mac/lift_a64.py (the same lifter as the Windows 64-bit
                                                work), its system calls answered by linux/ (the Linux layer).
                                                An arm64 Linux program (static, static-pie or dynamic) -> a native Mac
                                                program for --arch arm64, x86_64 or universal: linked at build time like
                                                an x86-64 one (arm64 relocations, TLS variant I), its code lifted to
                                                LLVM IR by tools/a64lift/la64.py, its system calls answered by the same
                                                layer, its bridged libraries called with the Mac's conventions
                                                An i386 (32-bit) program takes the 32-bit lifter and the i386 layer
                                                (linux/lx32_*.c, docs/LINUX.md 8b)
  elf2mac.py gen-header                         rewrite linux/lx_sysnr.h from SYSCALLS below
  elf2mac.py gen-header32                       rewrite linux/lx32_sysnr.h from I386_SYSCALLS below
  elf2mac.py gen-header-arm                     rewrite linux/lr32_sysnr.h from ARM_SYSCALLS below
  elf2mac.py gen-header-mips                    rewrite linux/lm32_sysnr.h from MIPS_O32_SYSCALLS below
  elf2mac.py --selftest                         named arms: every format identified from tiny files made here, the
                                                system call table, the header in step with it

Nothing here runs the program's code at build time, and nothing translates at run time: the program's x86-64 code
becomes C, and an arm64 program's code LLVM IR, compiled once by clang into the Mac program."""
import sys; sys.dont_write_bytecode = True   # no .pyc cache: it records the folder the tools ran from
import os, io, re, glob, json, hashlib, time, struct, subprocess, tarfile, gzip, bz2, lzma, shutil, tempfile
H = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# ================================================================ ELF
# EM 21 is 64-bit POWER; Elf reads only little-endian files, so a 64-bit EM 21 here is ppc64le (ELFv2)
EM = {3: 'i386', 62: 'x86_64', 183: 'arm64', 40: 'arm', 243: 'riscv64', 8: 'mips', 21: 'ppc64le', 2: 'sparc'}
OSABI = {0: 'sysv', 3: 'linux', 6: 'solaris', 9: 'freebsd', 12: 'openbsd'}
PT_LOAD, PT_DYNAMIC, PT_INTERP, PT_NOTE, PT_PHDR, PT_TLS = 1, 2, 3, 4, 6, 7
DT_NEEDED, DT_RELA, DT_RELASZ, DT_RELAENT, DT_STRTAB, DT_SONAME, DT_RPATH, DT_RUNPATH, DT_FLAGS_1 = 1, 7, 8, 9, 5, 14, 15, 29, 0x6ffffffb
DT_VERNEED, DT_VERNEEDNUM, DT_JMPREL, DT_PLTRELSZ = 0x6ffffffe, 0x6fffffff, 23, 2
DT_REL, DT_RELSZ, DT_PLTGOT = 17, 18, 3
R_386_32, R_386_PC32, R_386_GLOB_DAT, R_386_JMP_SLOT, R_386_RELATIVE, R_386_IRELATIVE = 1, 2, 6, 7, 8, 42
# what a library a program links says about the Linux layer it needs (docs/LINUX.md, D2)
NEEDS = [('libSDL2', 'sdl2'), ('libSDL3', 'sdl3'), ('libSDL-1.2', 'sdl1'), ('libX11', 'x11'), ('libxcb', 'x11'),
         ('libwayland-client', 'wayland'), ('libGL.', 'gl'), ('libGLX', 'gl'), ('libEGL', 'egl'), ('libGLESv2', 'gles'),
         ('libvulkan', 'vulkan'), ('libasound', 'alsa'), ('libpulse', 'pulse'), ('libpipewire', 'pipewire'),
         ('libopenal', 'openal'), ('libgtk-3', 'gtk3'), ('libgtk-4', 'gtk4'), ('libQt5', 'qt5'), ('libQt6', 'qt6'),
         ('libfontconfig', 'fontconfig'), ('libfreetype', 'freetype'), ('libstdc++', 'libstdc++'),
         ('libgcc_s', 'libgcc'), ('libpthread', 'threads'), ('libdl', 'dl'), ('libudev', 'udev'), ('libdbus', 'dbus'),
         ('libsteam_api', 'steam'), ('libluajit', 'luajit'), ('libmono', 'mono'), ('libcoreclr', 'dotnet')]


class Elf:
    """the parts of an ELF file DAISY reads: header, program and section headers, the dynamic section (DT_NEEDED,
    soname, run paths, relocations), symbol versions the program asks of glibc, symbols"""

    def __init__(self, data, path='', end_only=False):
        self.path, b = path, data
        if b[:4] != b'\x7fELF': raise ValueError('not ELF')
        self.cls = {1: 32, 2: 64}.get(b[4]); self.le = b[5] == 1
        if not self.cls or not self.le: raise ValueError('ELF: class %r / big-endian not handled' % b[4])
        self.osabi = b[7]; self.b = b
        if self.cls == 64:
            (self.type, self.machine, _, self.entry, self.phoff, self.shoff, _, _, self.phentsize, self.phnum,
             self.shentsize, self.shnum, self.shstrndx) = struct.unpack_from('<HHIQQQIHHHHHH', b, 16)
        else:
            (self.type, self.machine, _, self.entry, self.phoff, self.shoff, _, _, self.phentsize, self.phnum,
             self.shentsize, self.shnum, self.shstrndx) = struct.unpack_from('<HHIIIIIHHHHHH', b, 16)
        # where the ELF itself ends: an AppImage's file system starts there (the AppImage runtime computes it the same way)
        self.end = max(self.shoff + self.shnum * self.shentsize, self.phoff + self.phnum * self.phentsize)
        self.phdrs, self.shdrs = [], []
        for k in range(self.phnum):
            o = self.phoff + k * self.phentsize
            if o + self.phentsize > len(b): break
            if self.cls == 64:
                t, fl, off, va, _, fsz, msz, al = struct.unpack_from('<IIQQQQQQ', b, o)
            else:
                t, off, va, _, fsz, msz, fl, al = struct.unpack_from('<IIIIIIII', b, o)
            self.phdrs.append(dict(type=t, flags=fl, offset=off, vaddr=va, filesz=fsz, memsz=msz, align=al))
            self.end = max(self.end, off + fsz)
        if end_only: return
        for k in range(self.shnum):
            o = self.shoff + k * self.shentsize
            if not self.shoff or o + self.shentsize > len(b): break
            if self.cls == 64:
                nm, t, fl, ad, off, sz, ln, inf, al, es = struct.unpack_from('<IIQQQQIIQQ', b, o)
            else:
                nm, t, fl, ad, off, sz, ln, inf, al, es = struct.unpack_from('<IIIIIIIIII', b, o)
            self.shdrs.append(dict(name_off=nm, type=t, flags=fl, addr=ad, offset=off, size=sz, link=ln, info=inf, entsize=es))
        if self.shdrs and self.shstrndx < len(self.shdrs):
            st = self.shdrs[self.shstrndx]
            for s in self.shdrs: s['name'] = self._cstr(st['offset'] + s['name_off'])
        self.interp = None
        for p in self.phdrs:
            if p['type'] == PT_INTERP: self.interp = b[p['offset']:p['offset'] + p['filesz']].rstrip(b'\0').decode('utf-8', 'replace')
        self.dyn = self._dynamic()

    def _cstr(self, o):
        e = self.b.find(b'\0', o)
        return self.b[o:e if e >= 0 else len(self.b)].decode('utf-8', 'replace')

    def off(self, va):
        """file offset of a virtual address, or None"""
        for p in self.phdrs:
            if p['type'] == PT_LOAD and p['vaddr'] <= va < p['vaddr'] + p['filesz']: return p['offset'] + va - p['vaddr']
        return None

    def _dynamic(self):
        d = {}
        for p in self.phdrs:
            if p['type'] != PT_DYNAMIC: continue
            w, f = (16, '<qQ') if self.cls == 64 else (8, '<iI')
            for o in range(p['offset'], p['offset'] + p['filesz'] - w + 1, w):
                t, v = struct.unpack_from(f, self.b, o)
                if t == 0: break
                d.setdefault(t, []).append(v)
        return d

    def dstr(self, v):
        s = self.dyn.get(DT_STRTAB, [None])[0]
        o = self.off(s) if s is not None else None
        return self._cstr(o + v) if o is not None else None

    @property
    def needed(self): return [self.dstr(v) for v in self.dyn.get(DT_NEEDED, [])]

    @property
    def soname(self): return self.dstr(self.dyn[DT_SONAME][0]) if DT_SONAME in self.dyn else None

    @property
    def runpath(self): return [self.dstr(v) for v in self.dyn.get(DT_RUNPATH, []) + self.dyn.get(DT_RPATH, [])]

    def versions(self):
        """{library: [version names]} the program asks for (.gnu.version_r): GLIBC_2.34, GLIBCXX_3.4.29, ..."""
        out, vn = {}, self.dyn.get(DT_VERNEED, [None])[0]
        o = self.off(vn) if vn is not None else None
        for _ in range(self.dyn.get(DT_VERNEEDNUM, [0])[0] if o is not None else 0):
            _, cnt, fil, aux, nxt = struct.unpack_from('<HHIII', self.b, o)
            lib, a, names = self.dstr(fil), o + aux, []
            for _ in range(cnt):
                _, _, _, nm, an = struct.unpack_from('<IHHII', self.b, a)
                names.append(self.dstr(nm)); a += an
                if not an: break
            out[lib] = sorted(set(names))
            if not nxt: break
            o += nxt
        return out

    def symbols(self, kind='.symtab'):
        """(name, value, size, type, bind, shndx) from .symtab or .dynsym (Elf64_Sym: 24 bytes, Elf32_Sym: 16)"""
        for s in self.shdrs:
            if s.get('name') != kind: continue
            strs = self.shdrs[s['link']]['offset']
            if self.cls == 64:
                for o in range(s['offset'], s['offset'] + s['size'] - 23, 24):
                    nm, info, _, shn, val, sz = struct.unpack_from('<IBBHQQ', self.b, o)
                    yield self._cstr(strs + nm), val, sz, info & 15, info >> 4, shn
            else:
                for o in range(s['offset'], s['offset'] + s['size'] - 15, 16):
                    nm, val, sz, info, _, shn = struct.unpack_from('<IIIBBH', self.b, o)
                    yield self._cstr(strs + nm), val, sz, info & 15, info >> 4, shn

    def kind(self):
        """static, static-pie, dynamic, pie (dynamic), shared-library, object, core"""
        if self.type == 1: return 'object'
        if self.type == 4: return 'core'
        has_dyn = any(p['type'] == PT_DYNAMIC for p in self.phdrs)
        if self.type == 2: return 'dynamic' if self.interp else 'static'
        if self.type == 3:
            pie = any(v & 0x08000000 for v in self.dyn.get(DT_FLAGS_1, []))
            if self.interp: return 'pie'
            if pie or (has_dyn and self.entry and not self.soname and not self.needed): return 'static-pie'
            return 'shared-library'
        return 'unknown'

    def section(self, name):
        return next((s for s in self.shdrs if s.get('name') == name), None)

    def facts(self):
        k = self.kind()
        needed = self.needed
        f = dict(cls=self.cls, machine=EM.get(self.machine, f'em{self.machine}'), osabi=OSABI.get(self.osabi, str(self.osabi)),
                 type=k, entry=hex(self.entry), interp=self.interp, needed=needed, soname=self.soname,
                 runpath=[r for r in self.runpath if r], stripped=self.section('.symtab') is None and bool(self.shdrs),
                 tls=any(p['type'] == PT_TLS for p in self.phdrs))
        v = self.versions()
        glibc = sorted({n for ns in v.values() for n in ns if n.startswith('GLIBC_')}, key=_vkey)
        if glibc: f['glibc_min'] = glibc[-1]
        cxx = sorted({n for ns in v.values() for n in ns if n.startswith('GLIBCXX_')}, key=_vkey)
        if cxx: f['libstdcxx_min'] = cxx[-1]
        libc = ('musl' if self.interp and 'musl' in self.interp else 'glibc' if (glibc or (self.interp and 'ld-linux' in self.interp)) else
                'bionic' if self.interp and 'linker' in self.interp else None)
        names = {s.get('name') for s in self.shdrs}
        lang = 'go' if names & {'.go.buildinfo', '.gopclntab', '.note.go.buildid'} else 'rust' if any('rust' in (n or '') for n in names) else None
        if libc: f['libc'] = libc
        if lang: f['language'] = lang   # Go makes its own system calls (no libc): the syscall table is its whole boundary
        f['needs'] = sorted({tag for n in needed for pre, tag in NEEDS if n and n.startswith(pre)})
        return f


def _vkey(v):
    return tuple(int(x) if x.isdigit() else 0 for x in v.split('_')[-1].split('.'))


def route(f):
    """what DAISY does with an ELF program (docs/LINUX.md)"""
    if f['cls'] == 64 and f['machine'] == 'x86_64':
        if f['type'] in ('static', 'static-pie'): return 'lift-x86_64'            # works now (build)
        if f['type'] in ('dynamic', 'pie', 'shared-library'): return 'lift-x86_64-dynamic'   # D2/D3: libraries beside it
    if f['cls'] == 64 and f['machine'] == 'arm64':
        # lifted, never re-linked: Linux's AAPCS64 is not Apple's (x18, variadic arguments, long double, TLS, svc), so
        # the code is rewritten for the Mac (tools/a64lift/la64.py); a dynamic one is linked at build time first
        if f['type'] in ('static', 'static-pie'): return 'lift-arm64'
        return 'lift-arm64-dynamic'
    if f['machine'] == 'mips':
        # little-endian MIPS (big-endian is refused before this, by name): n64 (64-bit) is lifted by tools/glift
        # (mips64.py); o32 (32-bit, mipsel) has no route yet - its 32-bit layer and lift are named in docs/LINUX.md 1c
        if f['cls'] == 64: return 'lift-mips64el' + ('' if f['type'] in ('static', 'static-pie') else '-dynamic')
        return 'lift-mipsel'
    if f['cls'] == 64 and f['machine'] in ('riscv64', 'ppc64le'):
        # lifted the same way, by tools/glift (rv64.py, ppc64.py): decoded here, never run as it was
        if f['type'] in ('static', 'static-pie'): return 'lift-' + f['machine']
        return 'lift-' + f['machine'] + '-dynamic'
    if f['cls'] == 32 and f['machine'] == 'i386': return 'lift-i386'                # the 1.2 32-bit lifter, Linux ABI
    if f['cls'] == 32 and f['machine'] == 'arm': return 'lift-arm'                  # A32/Thumb-2 lifted to C (la32)
    return 'refused: ' + f['machine'] + ' ' + str(f['cls']) + '-bit has no route'


# ================================================================ packages
def _head(path, n=1 << 20):
    with open(path, 'rb') as h: return h.read(n)


def _ar_file(fh):
    """members of a Unix ar archive read from its headers only: [(name, offset, size)]"""
    out, o = [], 8
    fh.seek(0, 2); end = fh.tell()
    while o + 60 <= end:
        fh.seek(o); h = fh.read(60)
        nm, sz = h[:16].decode('ascii', 'replace').strip().rstrip('/'), int(h[48:58].strip() or 0)
        out.append((nm, o + 60, sz)); o += 60 + sz + (sz & 1)
    return out


def _tar_names(fobj):
    """(name, mode, first bytes) of every member of a tar stream"""
    out = []
    with tarfile.open(fileobj=fobj, mode='r|') as t:
        for m in t:
            hd = b''
            if m.isfile():
                x = t.extractfile(m); hd = x.read(64) if x else b''
            out.append((m.name.lstrip('./'), m.mode, hd))
    return out


def _cpio_names(fobj):
    """(name, mode, first bytes) of every member of a cpio "newc" stream (an rpm's payload)"""
    out = []
    while True:
        h = fobj.read(110)
        if len(h) < 110 or h[:6] not in (b'070701', b'070702'): break
        mode, fsz, nsz = int(h[14:22], 16), int(h[54:62], 16), int(h[94:102], 16)
        name = fobj.read(nsz)[:-1].decode('utf-8', 'replace'); fobj.read((4 - (110 + nsz) % 4) % 4)
        if name == 'TRAILER!!!': break
        data = fobj.read(fsz); fobj.read((4 - fsz % 4) % 4)
        out.append((name.lstrip('./'), mode, data[:64]))
    return out


RPMTAG = {1000: 'name', 1001: 'version', 1002: 'release', 1022: 'arch', 1124: 'payload_format', 1125: 'payload_compressor'}


def _rpm(b):
    """an rpm's header tags and where its payload starts"""
    o = 96                                     # the lead
    tags = {}
    for k in range(2):                         # signature header, then the main header
        if b[o:o + 3] != b'\x8e\xad\xe8': raise ValueError('rpm: no header')
        n, sz = struct.unpack_from('>II', b, o + 8)
        idx, store = o + 16, o + 16 + 16 * n
        if k == 1:
            for e in range(n):
                tag, typ, off, cnt = struct.unpack_from('>IIII', b, idx + 16 * e)
                if tag in RPMTAG and typ in (6, 8, 9):
                    tags[RPMTAG[tag]] = b[store + off:b.index(b'\0', store + off)].decode('utf-8', 'replace')
        o = store + sz
        if k == 0: o = (o + 7) & ~7            # the signature header is padded to 8 bytes
    return tags, o


BE_EM = {21: 'ppc64', 20: 'ppc', 22: 's390x', 8: 'mips', 2: 'sparc', 43: 'sparc64', 183: 'arm64'}


def big_endian_elf(b, path):
    """a big-endian ELF (Elf reads only little-endian ones): its facts and the refusal that names it. 64-bit POWER
    big-endian is ELFv1 (Debian's ppc64, older distributions): function descriptors in .opd instead of code addresses,
    a TOC pointer each call loads from the descriptor, and big-endian memory throughout. Lifting it is a front end of its
    own (every load and store byte-swapped on the Mac's little-endian memory, every indirect call through a descriptor),
    which DAISY does not have: it stops here, by name"""
    cls = {1: 32, 2: 64}.get(b[4], 0)
    etype, em = struct.unpack_from('>HH', b, 16)
    flags = struct.unpack_from('>I', b, 48)[0] if cls == 64 and len(b) >= 52 else 0
    mach = BE_EM.get(em, f'em{em}')
    abi = ' ELFv1' if em == 21 and (flags & 3) in (0, 1) else ' ELFv2' if em == 21 else ''
    why = (f'refused: big-endian {mach}{abi} ({cls}-bit) has no route' +
           (': function descriptors and big-endian memory need a front end of their own (DAISY lifts ppc64le, ELFv2)' if em == 21 else ''))
    return dict(kind='elf', path=path, cls=cls, machine=mach, endian='big', type={2: 'static', 3: 'pie'}.get(etype, str(etype)), route=why)


def _candidates(members):
    """programs in a package's file list: ELF executables (not libraries), best first"""
    out = []
    for name, mode, hd in members:
        if hd[:4] != b'\x7fELF': continue
        if len(hd) > 18 and hd[5] == 2:                     # big-endian: listed with its machine, its route refuses it
            em = struct.unpack_from('>H', hd, 18)[0]
            out.append((9, name, BE_EM.get(em, str(em)) + ' (big-endian)')); continue
        try: e = Elf(hd + b'\0' * 64, name, end_only=True)
        except ValueError: continue
        if e.type not in (2, 3): continue
        base = os.path.basename(name)
        lib = '.so' in base or '/lib' in '/' + name
        rank = (0 if '/bin/' in '/' + name or '/games/' in '/' + name else 1 if '/opt/' in '/' + name else 2) + (5 if lib else 0)
        out.append((rank, name, EM.get(e.machine, str(e.machine))))
    return [dict(path=n, machine=m) for _, n, m in sorted(out)]


def _desktop(members):
    return [n for n, _, _ in members if n.endswith('.desktop')]


# ---------------------------------------------------------------- Flatpak (an installed app's folder)
def _keyfile(text):
    """a freedesktop key file (Flatpak's metadata, .flatpakref): {group: {key: value}}"""
    out, g = {}, None
    for ln in text.splitlines():
        ln = ln.strip()
        if not ln or ln.startswith('#'): continue
        if ln.startswith('[') and ln.endswith(']'): g = out.setdefault(ln[1:-1], {}); continue
        if g is not None and '=' in ln: k, v = ln.split('=', 1); g[k.strip()] = v.strip()
    return out


def flatpak_app(path):
    """an installed Flatpak app at or below path: (its deploy folder, metadata), else None. The deploy folder holds
    `metadata` (an [Application] group: name, runtime, command) and `files/`, which the app sees as /app. Found from the
    app's folder as Flatpak installs it (app/<id>/<arch>/<branch>/active or a commit folder), the deploy folder itself,
    or a folder holding one of those (a copy of ~/.local/share/flatpak or /var/lib/flatpak)"""
    if not os.path.isdir(path): return None
    best = None
    for top, dirs, files in os.walk(path):
        depth = top[len(path):].count(os.sep)
        if depth > 6: dirs[:] = []; continue
        dirs.sort(key=lambda x: (x != 'active', x))                     # the active deploy before older commits
        if 'metadata' in files and os.path.isdir(os.path.join(top, 'files')):
            try: meta = _keyfile(open(os.path.join(top, 'metadata'), encoding='utf-8', errors='replace').read())
            except OSError: continue
            if 'Application' in meta and (best is None or depth < best[2]): best = (top, meta, depth)
        if best and depth >= best[2]: dirs[:] = []
    return best[:2] if best else None


def flatpak_runtime(deploy, meta, search=()):
    """the folder the app's runtime (metadata runtime=<id>/<arch>/<branch>) is installed in, which the app sees as
    /usr: runtime/<id>/<arch>/<branch>/active/files of the same installation, or under one of the search folders;
    None when it is not there"""
    ref = (meta.get('Application') or {}).get('runtime', '')
    parts = ref.split('/')
    if len(parts) != 3: return None
    rel = os.path.join('runtime', *parts)
    roots, p = list(search), os.path.abspath(deploy)
    while p != os.path.dirname(p):
        if os.path.basename(p) == 'app': roots.insert(0, os.path.dirname(p))
        p = os.path.dirname(p)
    for r in roots:
        for top, dirs, _ in os.walk(r):
            if top[len(r):].count(os.sep) > 4: dirs[:] = []; continue
            d = os.path.join(top, rel)
            if os.path.isdir(d):
                for sub in ['active'] + sorted(os.listdir(d)):
                    f = os.path.join(d, sub, 'files')
                    if os.path.isdir(os.path.join(f, 'lib')): return f
    return None


def _ostree():
    sys.path.insert(0, os.path.join(H, 'tools'))
    import ostree
    return ostree


def _elf_needed(path):
    try:
        with open(path, 'rb') as h: b = h.read()
        if b[:4] != b'\x7fELF': return []
        return Elf(b, path).needed
    except (OSError, ValueError, struct.error): return []


def flatpak_runtime_fetch(repo_url, ref, app_root, dest, get=None, keys=None, unsigned_ok=False, sdk=None):
    """the libraries an app needs from its runtime, fetched from the runtime's repository by name: the DT_NEEDED of
    every ELF in the app, then of each library fetched, until none is new (a symbolic link's target comes with it).
    Only those files are fetched, each checked against its SHA-256; the rest of the runtime (hundreds of MB) is not.
    A library DAISY answers with the Mac's own (BRIDGES: GL, X11, SDL, audio) or with nothing (ABSENT_LIBS: Wayland,
    GBM, DRM) is not fetched; the C headers a bridge reads its functions from come from the app's Sdk (sdk=<ref> in its
    metadata, the same repository), under <dest>/files/usr/include. Returns (runtime files folder, [names fetched],
    [names the runtime does not have], {name: what answers it instead})"""
    ost = _ostree()
    repo = ost.Repo(repo_url, get, keys, unsigned_ok)
    refs = repo.refs(ref.split('/')[2] if ref.count('/') >= 2 else None)
    if ref not in refs: raise ost.Bad(f'the runtime {ref} is not in {repo_url}')
    ents = ost.walk_commit(repo.store, refs[ref], repo.fetch)
    libdirs = tuple('files/' + d for d in ('lib/x86_64-linux-gnu', 'lib/aarch64-linux-gnu', 'lib/i386-linux-gnu', 'lib', 'lib64'))
    byname = {}
    for path, kind, _, fc in ents:
        if kind == 'file' and os.path.dirname(path) in libdirs: byname.setdefault(os.path.basename(path), (path, fc))
    todo, have, missing, instead = [], set(), [], {}
    for top, _, files in os.walk(app_root):
        for fn in files: todo += _elf_needed(os.path.join(top, fn))
    R = _Root(dest)
    while todo:
        n = todo.pop()
        if n in have: continue
        have.add(n)
        if n in BRIDGES: instead[n] = f'the Mac\'s {BRIDGES[n]["name"]} (a bridge)'; continue
        if n in ABSENT_LIBS: instead[n] = 'absent: ' + ABSENT_LIBS[n]; continue
        if n not in byname: missing.append(n); continue
        path, fc = byname[n]
        repo.fetch_file(fc)
        mode, _, _, target, _ = repo.store.files[fc]
        if (mode & 0o170000) == 0o120000:   # a link: its target too (same folder)
            t = os.path.basename(target)
            if t in byname and t not in have: todo.append(t)
        ost.write_tree(repo.store, [e for e in ents if e[0] == path or (e[1] == 'dir' and path.startswith(e[0] + '/'))], R)
        f = os.path.join(R.root, path)
        if os.path.isfile(f) and not os.path.islink(f): todo += _elf_needed(f)
    # the bridges' headers, from the Sdk: usr/include/<x> there is files/include/<x>
    heads = sorted({h[len('usr/include/'):] for n in instead if n in BRIDGES for h in BRIDGES[n]['headers']})
    if heads and sdk:
        try:
            srefs = repo.refs(sdk.split('/')[1] if sdk.count('/') >= 2 else None)   # <id>/<arch>/<branch>
            sref = 'runtime/' + sdk
            if sref in srefs:
                sents = ost.walk_commit(repo.store, srefs[sref], repo.fetch)
                pick = lambda p: p.startswith('files/include/') and any(p[len('files/include/'):] == h or p[len('files/include/'):].startswith(h.rstrip('/') + '/') for h in heads)
                sel = [('files/usr/include/' + e[0][len('files/include/'):] if e[0].startswith('files/include/') else e[0], *e[1:])
                       for e in sents if e[1] == 'dir' or pick(e[0])]
                ost.write_tree(repo.store, [e for e in sel if e[1] != 'dir' or any(x[0].startswith(e[0] + '/') for x in sel if x[1] == 'file')],
                               R, None, repo.fetch_file)
                instead['(headers)'] = f'{len([e for e in sel if e[1] == "file"])} from {sref}'
            else: instead['(headers)'] = f'{sref} is not in the repository: the bridges need their headers in --kit'
        except ost.Bad as ex: instead['(headers)'] = f'not fetched: {ex}'
    R.finish()
    return os.path.join(R.root, 'files'), sorted(have - set(missing) - set(instead)), sorted(missing), instead


def flatpak_keys(b64):
    """the trusted OpenPGP keys of a .flatpakref/.flatpakrepo GPGKey (base64 of a binary keyring), or None"""
    if not b64: return None
    import base64
    sys.path.insert(0, os.path.join(H, 'tools'))
    import openpgp
    try: return openpgp.keyring(base64.b64decode(b64))
    except (ValueError, openpgp.Bad) as ex: raise SystemExit(f'elf2mac: the GPGKey is not an OpenPGP key: {ex}')


def runtime_repo_source(rru, url, key, unsigned_ok, get=None):
    """(repository URL, GPGKey, error or None) for a .flatpakref's RuntimeRepo (a .flatpakrepo). It names the runtime's
    repository and the key its libraries are checked with, so it is taken only over https (or a local file) when the
    app's own repository is signed: over plain http anyone on the network could name their own repository and key. A
    .flatpakrepo with no or an empty GPGKey keeps the app's key: it cannot turn checking off. url and key are the app's,
    kept when the .flatpakrepo is not used"""
    if not rru.startswith(('https://', 'file://')) and key and not unsigned_ok:
        return url, key, f'RuntimeRepo {rru} is not https: not used (DAISY_FLATPAK_UNSIGNED=1 uses it anyway)'
    ost = _ostree()
    try: rr = _keyfile((get or (lambda u: ost.Repo._urlopen(u, ost.MAX_PAGE)))(rru).decode('utf-8', 'replace')).get('Flatpak Repo', {})
    except Exception as ex: return url, key, str(ex)
    return rr.get('Url') or url, rr.get('GPGKey') or key, None


def flatpak_arch():
    """the Flatpak arch to take when a repository has both: the one this Mac runs natively"""
    return 'aarch64' if os.uname().machine == 'arm64' else 'x86_64'


def identify(path):
    """what a dropped file or folder is, as a dict (intake.py's JSON style)"""
    if os.path.isdir(path) and flatpak_app(path):
        deploy, meta = flatpak_app(path); a = meta['Application']
        files = os.path.join(deploy, 'files')
        out = identify(files); out.update(kind='flatpak-app', path=path, deploy=deploy, flatpak_id=a.get('name', ''),
                                         runtime=a.get('runtime', ''), command=a.get('command', ''),
                                         route='the app is files/ (/app); its libraries from files/lib, then the runtime (/usr)')
        return out
    if os.path.isdir(path):
        found = []
        for root, _, files in os.walk(path):
            for fn in files:
                p = os.path.join(root, fn)
                try:
                    if os.path.islink(p) or os.path.getsize(p) < 64: continue
                    hd = _head(p, 64)
                except OSError: continue
                if hd[:4] == b'\x7fELF':
                    found.append((os.path.relpath(p, path), 0o755 if os.access(p, os.X_OK) else 0o644, hd))
        return dict(kind='folder', path=path, candidates=_candidates(found))
    # Only the first 64 MB are read whole: a package or AppImage can be gigabytes, and intake.py asks this of every
    # Linux file dropped on DAISY. Archive members are listed by streaming from the file.
    b = _head(path, 64 << 20); size = os.path.getsize(path); name = os.path.basename(path).lower()
    if b[:4] == b'\x7fELF':
        # AppImage: type 2 marks itself "AI\x02" in e_ident and carries a squashfs right after the ELF runtime;
        # type 1 "AI\x01" carries an ISO 9660 image. The runtime is small, so its headers are in the head; the image
        # after it is never read here.
        if len(b) > 52 and b[5] == 2: return big_endian_elf(b, path)
        e0 = Elf(b, path, end_only=True)
        with open(path, 'rb') as h: h.seek(e0.end); sq = h.read(96)
        if b[8:11] == b'AI\x02' or sq[:4] == b'hsqs':
            e = Elf(b, path); f = e.facts()
            comp = {1: 'gzip', 2: 'lzma', 3: 'lzo', 4: 'xz', 5: 'lz4', 6: 'zstd'}.get(struct.unpack_from('<H', sq, 20)[0] if len(sq) >= 22 else 0)
            return dict(kind='appimage', path=path, appimage_type=2, runtime=f, fs='squashfs', fs_offset=e.end,
                        fs_compression=comp, route='unpack squashfs at fs_offset, then AppRun / the .desktop Exec program')
        if b[8:11] == b'AI\x01':
            return dict(kind='appimage', path=path, appimage_type=1, runtime=Elf(b, path).facts(), fs='iso9660',
                        route='unpack ISO 9660, then AppRun')
        full = b if size <= len(b) else open(path, 'rb').read()   # a plain program: its section headers sit at the end
        e = Elf(full, path); f = e.facts()
        f['route'] = route(f)
        return dict(kind='elf', path=path, **f)
    if b[:8] == b'!<arch>\n':
        fh = open(path, 'rb')
        try:
            mem = _ar_file(fh)
            names = [m[0] for m in mem]
            if 'debian-binary' not in names:
                return dict(kind='ar', path=path, members=names)
            d = next((m for m in mem if m[0].startswith('data.tar')), None)
            out = dict(kind='deb', path=path, members=names, data=d[0] if d else None)
            if d:
                r = _stream(_Slice(fh, d[1], d[2]), d[0])
                if r is None: out['note'] = 'zstd data member: needs Python 3.14 compression.zstd'
                else:
                    files = _tar_names(r); out['candidates'] = _candidates(files); out['desktop'] = _desktop(files); out['files'] = len(files)
            c = next((m for m in mem if m[0].startswith('control.tar')), None)
            if c:
                r = _stream(_Slice(fh, c[1], c[2]), c[0])
                if r:
                    with tarfile.open(fileobj=r, mode='r|') as t:
                        for m in t:
                            if m.name.lstrip('./') == 'control':
                                for ln in t.extractfile(m).read().decode('utf-8', 'replace').splitlines():
                                    k, _, v = ln.partition(':')
                                    if k in ('Package', 'Version', 'Architecture', 'Depends', 'Pre-Depends'): out[k.lower()] = v.strip()
            return out
        finally:
            fh.close()
    if b[:4] == b'\xed\xab\xee\xdb':
        tags, po = _rpm(b)                     # the headers are in the head; the payload is streamed
        out = dict(kind='rpm', path=path, **tags)
        with open(path, 'rb') as fh:
            r = _stream(_Slice(fh, po))
            if r is None: out['note'] = 'zstd payload: needs Python 3.14 compression.zstd'
            else:
                files = _cpio_names(r); out['candidates'] = _candidates(files); out['desktop'] = _desktop(files); out['files'] = len(files)
        return out
    if b[:4] == b'hsqs':
        return dict(kind='snap' if name.endswith('.snap') else 'squashfs', path=path, route='unpack squashfs, then meta/snap.yaml apps')
    if name.endswith('.flatpak') or name.endswith('.flatpakref'):
        # a single-file bundle is an OSTree static delta, read by tools/ostree.py; a .flatpakref names a remote OSTree
        # repository the app (and the libraries it needs from its runtime) is fetched from
        if name.endswith('.flatpakref'):
            ref = _keyfile(b[:65536].decode('utf-8', 'replace')).get('Flatpak Ref', {})
            return dict(kind='flatpakref', path=path, flatpak_id=ref.get('Name', ''), url=ref.get('Url', ''), branch=ref.get('Branch', 'stable'),
                        runtime_repo=ref.get('RuntimeRepo', ''), gpgkey=ref.get('GPGKey', ''),
                        route='fetch the app from its OSTree repository, then its runtime\'s libraries')
        return dict(kind='flatpak', path=path, route='the OSTree static delta inline in the bundle, then files/ (the app\'s /app)')
    if b[:2] == b'#!' and (b'makeself' in b[:20000].lower() or name.endswith('.run')):
        return dict(kind='makeself', path=path, route='the archive after the shell header (offset from its script), then tar')
    if b[257:262] == b'ustar' or b[:2] == b'\x1f\x8b' or b[:6] == b'\xfd7zXZ\0' or b[:3] == b'BZh' or b[:4] == b'\x28\xb5\x2f\xfd':
        with open(path, 'rb') as fh:
            r = _stream(fh, name)
            try:
                files = _tar_names(r) if r else None
            except (tarfile.TarError, EOFError, OSError, lzma.LZMAError):
                files = None
        if files is not None:
            return dict(kind='tar', path=path, files=len(files), candidates=_candidates(files), desktop=_desktop(files))
    return dict(kind='unknown', path=path)


# ================================================================ unpack and rank (D1)
# A package becomes a folder that stands for the Linux file system root (a .deb's data.tar, an rpm's cpio, an AppImage's
# squashfs), and the program to run is chosen from what the package itself says starts it: a .desktop entry's Exec=,
# an AppImage's AppRun, a start script, and only then the ELF files themselves. Archives are untrusted input: no
# member is written outside the folder, an absolute symbolic link is re-aimed inside it (the folder IS "/" for the
# package), and a link that still leaves the folder is removed and listed.
_KITBIN = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'bin')   # DAISY.app's Resources/bin
SEVENZ = shutil.which('7zz') or next((p for p in (os.path.join(_KITBIN, '7zz'), '/opt/homebrew/bin/7zz') if os.path.isfile(p)), '/opt/homebrew/bin/7zz')   # 7-Zip, which intake.py already uses: squashfs and ISO 9660
ZSTD = next((p for p in (os.path.join(_KITBIN, 'zstd'), shutil.which('zstd') or '', '/opt/homebrew/bin/zstd') if p and os.path.isfile(p)), '')
# names of programs a package ships beside the one to run (crash reporters, sandboxes, updaters, launchers' helpers)
HELPER = ('crash', 'reporter', 'helper', 'sandbox', 'updater', 'update', 'uninstall', 'unins', 'minidump', 'breakpad',
          'crashpad', 'bwrap', 'zsync', 'xdg-', 'desktop-file', 'gdb', 'chrome_crashpad', 'test', 'bench', 'debug',
          'symbolizer', 'checker', 'diagnostic', 'unpack', 'mojosetup', 'xdg-open')
NOT_NAME = {'x86', '64', 'x86_64', 'amd64', 'x64', 'i386', 'i686', 'linux', 'appimage', 'setup', 'installer', 'run',
            'deb', 'rpm', 'tar', 'gz', 'xz', 'zst', 'bz2', 'tgz', 'snap', 'aarch64', 'arm64', 'release', 'portable', 'bin'}


class _Slice(io.RawIOBase):
    """a byte range of an open file as a readable, seekable stream (an ar member, an rpm payload, a makeself tail)"""
    def __init__(self, fh, start, size=None):
        self.fh, self.start = fh, start
        fh.seek(0, 2); end = fh.tell()
        self.size = (end - start) if size is None else min(size, end - start); self.pos = 0
    def readable(self): return True
    def seekable(self): return True
    def tell(self): return self.pos
    def seek(self, o, whence=0):
        self.pos = max(0, min(self.size, o if whence == 0 else self.pos + o if whence == 1 else self.size + o)); return self.pos
    def readinto(self, b):
        n = min(len(b), self.size - self.pos)
        if n <= 0: return 0
        self.fh.seek(self.start + self.pos); d = self.fh.read(n); b[:len(d)] = d; self.pos += len(d); return len(d)


def _stream(fobj, name=''):
    """a decompressing stream over fobj, chosen by magic (then name); None for zstd without Python 3.14"""
    p = fobj.tell(); hd = fobj.read(6); fobj.seek(p)
    if hd[:2] == b'\x1f\x8b' or (not hd and name.endswith('.gz')): return gzip.GzipFile(fileobj=fobj)
    if hd[:6] == b'\xfd7zXZ\0' or hd[:3] == b']\0\0': return lzma.LZMAFile(fobj)
    if hd[:3] == b'BZh': return bz2.BZ2File(fobj)
    if hd[:4] == b'\x28\xb5\x2f\xfd':
        try:
            from compression import zstd
            return zstd.ZstdFile(fobj)
        except ImportError:
            # Python before 3.14 (DAISY.app ships 3.12): the zstd program DAISY ships decompresses it as a stream.
            # Ubuntu and Debian packages hold data.tar.zst, so this is the common case, not a rare one.
            if not ZSTD: return None
            import threading
            pr = subprocess.Popen([ZSTD, '-dc', '-q'], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
            def feed():
                try:
                    while True:
                        b = fobj.read(1 << 20)
                        if not b: break
                        pr.stdin.write(b)
                except (BrokenPipeError, OSError): pass
                finally:
                    try: pr.stdin.close()
                    except OSError: pass
            threading.Thread(target=feed, daemon=True).start()
            return pr.stdout
    return io.BufferedReader(fobj) if isinstance(fobj, io.RawIOBase) else fobj


class _Root:
    """writes members under one folder and refuses any that would land outside it"""
    def __init__(self, root):
        self.root = os.path.realpath(root); os.makedirs(self.root, exist_ok=True)
        self.skipped, self.collisions, self.files, self.seen = [], [], 0, {}
        self.links = []

    def rel(self, name):
        n = name.replace('\\', '/').lstrip('/')
        while n.startswith('./'): n = n[2:]
        parts = [x for x in n.split('/') if x not in ('', '.')]
        if not parts or '..' in parts: return None
        low = '/'.join(parts).lower()   # a Mac disk is usually case-insensitive: two names that differ only in case collide
        prev = self.seen.setdefault(low, '/'.join(parts))
        if prev != '/'.join(parts): self.collisions.append(['/'.join(parts), prev])
        return '/'.join(parts)

    def _inside(self, p):
        rp = os.path.realpath(p)
        return rp == self.root or rp.startswith(self.root + os.sep)

    def _place(self, name):
        r = self.rel(name)
        if r is None: self.skipped.append([name, 'leaves the folder']); return None
        p = os.path.join(self.root, r)
        # checked BEFORE the folders are made: makedirs follows a link the package wrote earlier (a -> /somewhere, then
        # a/b/c/x), and would make b/c out there even though x itself is then refused
        if not self._inside(os.path.dirname(p)): self.skipped.append([name, 'its folder is a link out of the package']); return None
        os.makedirs(os.path.dirname(p), exist_ok=True)
        if not self._inside(os.path.dirname(p)): self.skipped.append([name, 'its folder is a link out of the package']); return None
        if os.path.islink(p) or (os.path.exists(p) and not os.path.isdir(p)): os.unlink(p)
        return p

    def file(self, name, src, mode=0o644):
        p = self._place(name)
        if p is None: return None
        with open(p, 'wb') as o:
            if isinstance(src, (bytes, bytearray)): o.write(src)
            else: shutil.copyfileobj(src, o, 1 << 20)
        os.chmod(p, (mode & 0o777) | 0o600); self.files += 1
        return p

    def dir(self, name):
        r = self.rel(name)
        if r is None: return
        p = os.path.join(self.root, r)
        if not self._inside(p): self.skipped.append([name, 'its folder is a link out of the package']); return
        if not os.path.lexists(p): os.makedirs(p, exist_ok=True)

    def link(self, name, target):
        p = self._place(name)
        if p is None: return
        self.links.append(p); os.symlink(target, p)

    def finish(self):
        """re-aim absolute links inside the folder (it is the package's "/"), then drop any link that still leaves it"""
        self.files = 0
        for top, dirs, files in os.walk(self.root):
            for fn in dirs + files:
                p = os.path.join(top, fn)
                if not os.path.islink(p):
                    self.files += fn in files
                    continue
                t = os.readlink(p)
                if t.startswith('/'):
                    t2 = os.path.relpath(os.path.join(self.root, t.lstrip('/')), top)
                    os.unlink(p); os.symlink(t2, p)
                lex = os.path.normpath(os.path.join(top, os.readlink(p)))
                if not (lex == self.root or lex.startswith(self.root + os.sep)) or (os.path.exists(p) and not self._inside(p)):
                    self.skipped.append([os.path.relpath(p, self.root), 'link leaves the package: ' + t]); os.unlink(p)


def _untar(fobj, R):
    with tarfile.open(fileobj=fobj, mode='r|*') as t:
        for m in t:
            if m.isdir(): R.dir(m.name)
            elif m.issym(): R.link(m.name, m.linkname)
            elif m.islnk():
                r = R.rel(m.linkname)
                src = os.path.join(R.root, r) if r else None
                if src and os.path.isfile(src) and R._inside(src):
                    with open(src, 'rb') as h: R.file(m.name, h, m.mode)
                else: R.skipped.append([m.name, 'hard link to ' + m.linkname])
            elif m.isfile():
                x = t.extractfile(m)
                if x: R.file(m.name, x, m.mode)
            else: R.skipped.append([m.name, 'device or fifo'])


def _uncpio(fobj, R):
    hard = {}
    while True:
        h = fobj.read(110)
        if len(h) < 110 or h[:6] not in (b'070701', b'070702'): break
        ino, mode, nlink, fsz, nsz = int(h[6:14], 16), int(h[14:22], 16), int(h[38:46], 16), int(h[54:62], 16), int(h[94:102], 16)
        name = fobj.read(nsz)[:-1].decode('utf-8', 'replace'); fobj.read((4 - (110 + nsz) % 4) % 4)
        if name == 'TRAILER!!!': break
        data = fobj.read(fsz); fobj.read((4 - fsz % 4) % 4)
        kind = mode & 0o170000
        if kind == 0o040000: R.dir(name)
        elif kind == 0o120000: R.link(name, data.decode('utf-8', 'replace'))
        elif kind == 0o100000:
            # newc hard links: every name of the file comes with nlink > 1, the data only with the last one
            p = R.file(name, data, mode)
            if nlink > 1:
                hard.setdefault(ino, []).append(name)
                if fsz:
                    for other in hard[ino][:-1]: R.file(other, data, mode)
        else: R.skipped.append([name, 'device or fifo'])


def _rpm_payload(fh):
    """(header tags, payload offset) read from an open rpm without loading the whole file"""
    o, k = 96, 0
    while k < 2:
        fh.seek(o); h = fh.read(16)
        if h[:3] != b'\x8e\xad\xe8': raise ValueError('rpm: no header')
        n, sz = struct.unpack_from('>II', h, 8)
        end = o + 16 + 16 * n + sz
        if k == 1:
            fh.seek(0); tags, po = _rpm(fh.read(end))
            return tags, po
        o = (end + 7) & ~7; k += 1


def _makeself_size(fh):
    """the archive's length a makeself script declares (filesizes="N"), or None: a GOG installer has a zip after it"""
    import re
    fh.seek(0); m = re.search(rb'filesizes="?(\d+)', fh.read(1 << 18))
    return int(m.group(1)) if m else None


def _makeself_offset(fh):
    """where a makeself installer's archive starts: the script says how many lines it has (skip="N" / head -n N)"""
    import re
    fh.seek(0); hd = fh.read(1 << 18)
    m = re.search(rb'skip="?(\d+)"?', hd) or re.search(rb'head -n "?(\d+)"?', hd)
    if m:
        n, o = int(m.group(1)), 0
        for _ in range(n):
            o = hd.find(b'\n', o) + 1
            if o == 0: break
        if o: return o
    for mg in (b'\n\x1f\x8b\x08', b'\n\xfd7zXZ\0', b'\nBZh', b'\n\x28\xb5\x2f\xfd'):   # the first compressed stream after a line
        k = hd.find(mg)
        if k >= 0: return k + 1
    return None


def _7z(src, root, typ=None):
    if not os.path.exists(SEVENZ): raise SystemExit('elf2mac: unpack needs 7-Zip (7zz), which intake.py also uses')
    r = subprocess.run([SEVENZ, 'x', '-y', '-bd', '-o' + root] + (['-t' + typ] if typ else []) + [src], capture_output=True, text=True)
    # exit 1 is 7-Zip's warning (a link or attribute it could not set) with the files extracted: an extraction that
    # worked was wiped on it. 2 and above are errors.
    if r.returncode > 1 or (r.returncode == 1 and not os.listdir(root)):
        raise SystemExit(f'elf2mac: 7zz could not open {os.path.basename(src)}: {(r.stdout + r.stderr)[-600:]}')


def _pkg_name(path, info):
    """the package's own name, lower case: the control/rpm name, else the file name without version and machine"""
    import re
    if info.get('package') or info.get('name'): return (info.get('package') or info.get('name')).lower()
    base = os.path.basename(path.rstrip('/')).lower()
    toks = re.split(r'[-_. ]+', base)
    keep = []
    for t in toks:
        if not t or t[0].isdigit() or t in NOT_NAME or (t[0] == 'v' and t[1:2].isdigit()): break
        keep.append(t)
    return '-'.join(keep) or toks[0]


def _deb_data(fh, R):
    """a .deb's data member (data.tar.*) unpacked into R"""
    fh.seek(0, 2); end = fh.tell(); o = 8
    while o + 60 <= end:
        fh.seek(o); h = fh.read(60)
        nm, sz = h[:16].decode('ascii', 'replace').strip().rstrip('/'), int(h[48:58].strip() or 0)
        if nm.startswith('data.tar'):
            s = _stream(_Slice(fh, o + 60, sz), nm)
            if s is None: raise SystemExit('elf2mac: zstd data member: needs Python 3.14 (compression.zstd)')
            _untar(s, R)
        o += 60 + sz + (sz & 1)


# ---------------------------------------------------------------- a .deb's dependencies
# A .deb names the packages it needs (Depends) and carries none of them: its data package (blobwars-data), the
# libraries it links (SDL2_image, freetype, ...) and theirs. They come from Debian 13 as one pinned snapshot: the
# Packages index of snapshot.debian.org at DEBIAN_SNAPSHOT (SHA-256 below, the same file InRelease of 2026-11-21 lists),
# each package then checked against the SHA-256 that index gives it, fetched from the snapshot (which never drops a
# version). What the Mac or the userland kit answers is not fetched: glibc's set (the kit) and every library a bridge
# or an absent stand-in answers (SDL2, GL, X11, ALSA, PulseAudio, Vulkan, Wayland, GBM, DRM), with what only they need.
DEBIAN_SNAPSHOT = '20261121T120000Z'
DEBIAN_INDEX = {'amd64': 'be3d7d96a040eda0505c1808cccc67f183bbc05dff0842c50f88e6c396557412',
                'arm64': '5b9a010e6730e4019e90fcb81c92ad59f061955890d691b7d111637d3f8d3dab'}
DEB_SKIP = {
    # the userland kit's glibc set, and system daemons and tools no program links (libraries stay: libsystemd0 and
    # libxkbcommon0 are DT_NEEDED by libdbus and GTK)
    'libc6', 'libgcc-s1', 'libstdc++6', 'libc-bin', 'libc-l10n', 'locales', 'gcc-14-base', 'debconf', 'dpkg', 'adduser',
    'init-system-helpers', 'sensible-utils', 'debianutils', 'lsb-base', 'sysvinit-utils', 'dbus', 'dbus-bin', 'dbus-daemon',
    'dbus-session-bus-common', 'dbus-system-bus-common', 'systemd', 'systemd-sysv', 'udev', 'perl-base',
    # the bridges (BRIDGES) and absent stand-ins (ABSENT_LIBS): the Mac's libraries answer them
    'libsdl2-2.0-0', 'libgl1', 'libglx0', 'libopengl0', 'libegl1', 'libglx-mesa0', 'libegl-mesa0', 'libgl1-mesa-dri',
    'libvulkan1', 'mesa-vulkan-drivers', 'libgles2', 'libx11-6', 'libxext6', 'libxi6', 'libxrandr2', 'libxrender1', 'libxcb1',
    'libasound2t64', 'libasound2-data', 'libpulse0', 'libdrm2', 'libgbm1', 'libwayland-client0', 'libwayland-cursor0',
    'libwayland-egl1', 'libwayland-server0', 'libdecor-0-0',
    # XCB's protocol extensions (ABSENT_LIBS, for Qt)
    'libxcb-randr0', 'libxcb-shape0', 'libxcb-sync1', 'libxcb-xfixes0', 'libxcb-xinerama0', 'libxcb-xinput0', 'libxcb-xkb1',
    'libxcb-glx0', 'libxkbcommon-x11-0'}
DEB_MAX_PACKAGES, DEB_MAX_BYTES = 400, 2 << 30


def deb_index(arch, fetch=None, where=None):
    """{package: control fields} of Debian 13 main for arch at DEBIAN_SNAPSHOT, and {virtual: package} from Provides;
    fetched once into the cache and checked against DEBIAN_INDEX"""
    import lzma, urllib.request
    if arch not in DEBIAN_INDEX: raise SystemExit(f'elf2mac: no pinned Debian index for {arch}')
    where = where or os.path.expanduser('~/Library/Caches/DAISY/debian-index')
    f = os.path.join(where, f'{arch}-{DEBIAN_INDEX[arch][:16]}.xz')
    if not os.path.isfile(f) or hashlib.sha256(open(f, 'rb').read()).hexdigest() != DEBIAN_INDEX[arch]:
        url = f'https://snapshot.debian.org/archive/debian/{DEBIAN_SNAPSHOT}/dists/trixie/main/binary-{arch}/Packages.xz'
        def get(u):
            with urllib.request.urlopen(urllib.request.Request(u, headers={'User-Agent': 'DAISY'}), timeout=300) as r: return r.read(64 << 20)
        b = (fetch or get)(url)
        if hashlib.sha256(b).hexdigest() != DEBIAN_INDEX[arch]:
            raise SystemExit(f'elf2mac: the Debian {arch} index from the snapshot is not the pinned one (SHA-256 differs)')
        os.makedirs(where, exist_ok=True); open(f + '.tmp', 'wb').write(b); os.replace(f + '.tmp', f)
    idx, prov = {}, {}
    for st in lzma.decompress(open(f, 'rb').read(), memlimit=512 << 20).decode('utf-8', 'replace').split('\n\n'):
        d = {}
        for ln in st.split('\n'):
            if ln and not ln[0].isspace() and ': ' in ln:
                k, v = ln.split(': ', 1); d[k] = v
        if 'Package' not in d: continue
        idx.setdefault(d['Package'], d)
        for pv in (d.get('Provides') or '').split(','):
            pv = pv.strip().split(' ')[0]
            if pv: prov.setdefault(pv, d['Package'])
    return idx, prov


def deb_closure(depends, idx, prov, skip=DEB_SKIP):
    """the packages a Depends line needs, transitively, less skip: for each alternative group the first one the index
    has (or provides). ([package fields], [names nothing in the index gives])"""
    out, missing, seen, want = [], [], set(), []
    def groups(line):
        for g in (line or '').split(','):
            alts = [a.strip().split(' ')[0].split(':')[0] for a in g.split('|') if a.strip()]
            if alts: want.append(alts)
    groups(depends)
    while want:
        alts = want.pop(0)
        if any(a in skip for a in alts): continue          # the kit or a bridge answers this group
        name = next((a for a in alts if a in idx), None) or next((prov[a] for a in alts if a in prov), None)
        if name is None: missing.append(alts[0]); continue
        if name in seen or name in skip: continue
        seen.add(name); d = idx[name]; out.append(d)
        if len(out) > DEB_MAX_PACKAGES: raise SystemExit(f'elf2mac: the package needs more than {DEB_MAX_PACKAGES} Debian packages')
        groups(d.get('Pre-Depends')); groups(d.get('Depends'))
    return out, missing


DEB_CACHE = os.environ.get('DAISY_DEB_CACHE') or os.path.expanduser('~/Library/Caches/DAISY/debs')


def deb_cache_get(sha, size):
    """a Debian package fetched before, by the SHA-256 the pinned index gives it (checked again: a cache is not trusted)"""
    if not sha: return None
    f = os.path.join(DEB_CACHE, sha[:2], sha)
    if not os.path.isfile(f) or os.path.getsize(f) != size: return None
    b = open(f, 'rb').read()
    return b if hashlib.sha256(b).hexdigest() == sha else None


def deb_cache_put(sha, b):
    f = os.path.join(DEB_CACHE, sha[:2], sha)
    try:
        os.makedirs(os.path.dirname(f), exist_ok=True); open(f + '.tmp', 'wb').write(b); os.replace(f + '.tmp', f)
    except OSError: pass   # a cache that cannot be written only means the next conversion fetches it again


def deb_deps(info, R, fetch=None, where=None):
    """the packages a .deb needs (deb_closure of its Depends) fetched from the pinned Debian 13 snapshot, each checked
    against the index's SHA-256, and unpacked into the same folder: a Linux "/" holding the program, its data and its
    libraries. Returns ['name version', ...]."""
    import urllib.request
    arch = info.get('architecture') or ''
    if arch == 'all' or arch not in DEBIAN_INDEX: return []
    idx, prov = deb_index(arch, fetch, where)
    pk = (info.get('pre-depends') + ', ' if info.get('pre-depends') else '') + (info.get('depends') or '')
    pkgs, missing = deb_closure(pk, idx, prov)
    # what a toolkit loads by listing its plug-in folders, which no Depends names (docs/LINUX.md 5c): Qt's SVG image and
    # icon plug-ins (FeatherPad's icons are SVG; without them they are blank, as on a Linux box without the package)
    names = {d['Package'] for d in pkgs}
    extra = [x for gui, x in (('libqt6gui6', 'qt6-svg-plugins'), ('libqt5gui5t64', 'libqt5svg5'), ('libqt5gui5', 'libqt5svg5'))
             if gui in names and x in idx and x not in names]
    if extra:
        more, miss2 = deb_closure(', '.join(extra), idx, prov)
        pkgs += [d for d in more if d['Package'] not in names]; missing += miss2
    # a GTK or gdk-pixbuf program draws its icons from SVG (Adwaita's symbolic icons): librsvg's pixbuf loader, which
    # Debian has as a recommendation, comes along (deb_postinst lists it in loaders.cache)
    if {d['Package'] for d in pkgs} & {'libgtk-3-0t64', 'libgdk-pixbuf-2.0-0'} and 'librsvg2-common' in idx:
        pkgs, missing = deb_closure(pk + ', librsvg2-common', idx, prov)
    if missing: print(f'elf2mac: Debian 13 has no package for {", ".join(missing)} (needed by {info.get("package")})')
    total = sum(int(d.get('Size') or 0) for d in pkgs)
    if total > DEB_MAX_BYTES: raise SystemExit(f'elf2mac: its Debian dependencies are {total >> 20} MB, over {DEB_MAX_BYTES >> 20} MB')
    def get(u, n):
        with urllib.request.urlopen(urllib.request.Request(u, headers={'User-Agent': 'DAISY'}), timeout=600) as r: return r.read(n + 1)
    done = []
    for d in pkgs:
        n = int(d.get('Size') or 0)
        url = f'https://snapshot.debian.org/archive/debian/{DEBIAN_SNAPSHOT}/{d["Filename"]}'
        b = deb_cache_get(d.get('SHA256'), n) if not fetch else None
        if b is None: b = fetch(url) if fetch else get(url, n)
        if len(b) != n or hashlib.sha256(b).hexdigest() != d.get('SHA256'):
            raise SystemExit(f'elf2mac: {d["Package"]} from the Debian snapshot is not the file its index names (size or SHA-256 differs)')
        if not fetch: deb_cache_put(d['SHA256'], b)
        _deb_data(io.BytesIO(b), R)
        done.append(f'{d["Package"]} {d["Version"]}')
    if done: print(f'elf2mac: {len(done)} Debian 13 packages it needs, fetched and checked: {", ".join(done)}')
    deb_postinst(R.root)
    return done


def deb_fetch_named(arch, out, names, keep=False, fetch=None, where=None):
    """named Debian 13 packages from the pinned snapshot, no dependency closure: each checked against the pinned index's
    size and SHA-256, then unpacked into out (a Linux "/" for building test programs, with Debian's merged /lib ->
    usr/lib and /lib64 -> usr/lib64) or, keep=True, saved there as the .deb itself (an app's package, converted as a
    user's download is). A name the index lacks stops by name. Returns [path or 'name version', ...]."""
    import urllib.request
    idx, prov = deb_index(arch, fetch, where)
    miss = [n for n in names if n not in idx and n not in prov]
    if miss: raise SystemExit(f'elf2mac: Debian 13 {arch} has no package {", ".join(miss)}')
    os.makedirs(out, exist_ok=True); R = None if keep else _Root(out); done = []
    for n in names:
        d = idx.get(n) or idx[prov[n]]; size = int(d.get('Size') or 0)
        url = f'https://snapshot.debian.org/archive/debian/{DEBIAN_SNAPSHOT}/{d["Filename"]}'
        b = deb_cache_get(d.get('SHA256'), size) if not fetch else None
        if b is not None: pass
        elif fetch: b = fetch(url)
        else:
            with urllib.request.urlopen(urllib.request.Request(url, headers={'User-Agent': 'DAISY'}), timeout=600) as r: b = r.read(size + 1)
        if len(b) != size or hashlib.sha256(b).hexdigest() != d.get('SHA256'):
            raise SystemExit(f'elf2mac: {d["Package"]} from the Debian snapshot is not the file its index names (size or SHA-256 differs)')
        if not fetch: deb_cache_put(d['SHA256'], b)
        if keep:
            f = os.path.join(out, os.path.basename(d['Filename'])); open(f + '.tmp', 'wb').write(b); os.replace(f + '.tmp', f); done.append(f)
        else:
            _deb_data(io.BytesIO(b), R); done.append(f'{d["Package"]} {d["Version"]}')
    if not keep:
        for ln, to in (('lib', 'usr/lib'), ('lib64', 'usr/lib64')):
            if not os.path.lexists(os.path.join(out, ln)) and os.path.isdir(os.path.join(out, to)): os.symlink(to, os.path.join(out, ln))
    return done


# the svg loader's line in gdk-pixbuf's loaders.cache (librsvg's fill_info: scalable and thread-safe, its MIME types,
# extensions and the two signatures gdk-pixbuf sniffs)
PIXBUF_SVG = ('"svg" 6 "rsvg" "Scalable Vector Graphics" "LGPL"\n'
              '"image/svg+xml" "image/svg" "image/svg-xml" "image/vnd.adobe.svg+xml" "text/xml-svg" "image/svg+xml-compressed" ""\n'
              '"svg" "svgz" "svg.gz" ""\n" <svg" "*    " 100\n" <!DOCTYPE svg" "*             " 100\n\n')


def deb_postinst(root):
    """what Debian's maintainer scripts would make in a package folder, made here: the compiled GSettings schemas
    (tools/gschema.py) and gdk-pixbuf's loaders.cache (the svg loader; png and jpeg are built into gdk-pixbuf). Each
    step says what it did; a schema GLib's own tool would be needed for is named, not guessed."""
    sd = os.path.join(root, 'usr', 'share', 'glib-2.0', 'schemas')
    if os.path.isdir(sd) and any(f.endswith('.gschema.xml') for f in os.listdir(sd)):
        sys.path.insert(0, os.path.join(H, 'tools'))
        import gschema
        try:
            b = gschema.compile_schemas(sd)
            open(os.path.join(sd, 'gschemas.compiled.tmp'), 'wb').write(b); os.replace(os.path.join(sd, 'gschemas.compiled.tmp'), os.path.join(sd, 'gschemas.compiled'))
            print(f'elf2mac: GSettings schemas compiled ({len(b)} bytes)')
        except (gschema.Bad, ValueError, KeyError) as ex:
            print(f'elf2mac: GSettings schemas not compiled: {ex}')
    for top, dirs, files in os.walk(os.path.join(root, 'usr', 'lib')):
        if os.path.basename(top) == 'loaders' and 'gdk-pixbuf-2.0' in top:
            svg = next((f for f in files if f.startswith('libpixbufloader') and 'svg' in f and f.endswith('.so')), None)
            if svg:
                rel = '/' + os.path.relpath(os.path.join(top, svg), root)
                open(os.path.join(os.path.dirname(top), 'loaders.cache'), 'w').write(f'"{rel}"\n' + PIXBUF_SVG)
                print(f'elf2mac: gdk-pixbuf loaders.cache written ({rel})')


def unpack(path, out, deps=False, deb_fetch=None):
    """a package -> a folder (its Linux root) and the programs in it, best first (JSON like intake.py's). deps: a
    .deb's Depends are fetched from Debian and unpacked with it (deb_deps)"""
    info = identify(path); kind = info['kind']
    if kind == 'flatpak-app':
        # an installed Flatpak app: its files/ is the package's root (the app's /app), its runtime the second library
        # folder (kit: what the app sees as /usr); without the runtime, glibc comes from DAISY's pinned kit and any other
        # runtime library is named as missing (build says which)
        meta = _keyfile(open(os.path.join(info['deploy'], 'metadata'), encoding='utf-8', errors='replace').read())
        root = os.path.join(info['deploy'], 'files')
        rt = flatpak_runtime(info['deploy'], meta, [os.path.abspath(path)])
        res = dict(kind=kind, path=path, root=os.path.abspath(root), kit=rt, runtime=info['runtime'], flatpak_id=info['flatpak_id'],
                   runtime_found=bool(rt))
        res['name'] = info['flatpak_id'].split('.')[-1] or _pkg_name(path, info)
        res.update(rank(res['root'], res['name']))
        cmd = info.get('command')
        if cmd:   # metadata's command is what `flatpak run` starts: files/bin/<command>
            c0 = next((c for c in res['candidates'] if c['path'] == os.path.join('bin', cmd)), None)
            if c0: res['candidates'] = [dict(c0, why='the Flatpak metadata command' + (', ' + c0['why'] if c0.get('why') else ''))] + [c for c in res['candidates'] if c is not c0]
        return res
    if os.path.isdir(path):
        res = dict(kind=kind, path=path, root=os.path.abspath(path))
    else:
        if os.path.exists(out) and os.listdir(out): raise SystemExit(f'elf2mac: {out} is not empty')
        R = _Root(out); res = dict(kind=kind, path=path, root=R.root)
        with open(path, 'rb') as fh:
            if kind == 'appimage' and info.get('fs') == 'squashfs':
                # the squashfs starts where the ELF runtime ends; 7-Zip reads it from a file of its own
                tmp = R.root + '.squashfs'
                with open(tmp, 'wb') as o: shutil.copyfileobj(_Slice(fh, info['fs_offset']), o, 1 << 20)
                try: _7z(tmp, R.root, 'SquashFS')
                finally: os.unlink(tmp)
            elif kind == 'appimage':
                _7z(path, R.root, 'Iso')   # type 1: an ISO 9660 image with the runtime in its system area
            elif kind in ('snap', 'squashfs'):
                _7z(path, R.root, 'SquashFS')
            elif kind == 'deb':
                _deb_data(fh, R)
                # the package's own files, before its dependencies join them: only its own programs are candidates (a
                # dependency's executables, glib-compile-schemas of libglib2.0, are its data, never the app)
                own = {os.path.relpath(os.path.join(t_, f_), R.root) for t_, _, fs_ in os.walk(R.root) for f_ in fs_}
                if deps and (info.get('depends') or info.get('pre-depends')):
                    try: res['deps'] = deb_deps(info, R, fetch=deb_fetch, where=os.environ.get('DAISY_DEB_INDEX_CACHE'))
                    except SystemExit as ex: res['deps_error'] = str(ex)
            elif kind == 'rpm':
                tags, po = _rpm_payload(fh)
                s = _stream(_Slice(fh, po))
                if s is None: raise SystemExit('elf2mac: zstd payload: needs Python 3.14 (compression.zstd)')
                _uncpio(s, R)
            elif kind == 'tar':
                _untar(_stream(_Slice(fh, 0), path.lower()), R)
            elif kind == 'makeself':
                o = _makeself_offset(fh)
                if o is None: raise SystemExit('elf2mac: makeself: the archive offset is not in the script')
                ms = _makeself_size(fh)
                s = _stream(_Slice(fh, o, ms) if ms else _Slice(fh, o))
                if s is None: raise SystemExit('elf2mac: makeself: zstd archive needs Python 3.14')
                _untar(s, R)
                # a GOG Linux installer: the makeself part is only the installer (mojosetup); the game is a zip appended
                # after it, its files under data/noarch/. They are unpacked into game/, which is what the installer
                # would have installed (start.sh and game/ inside it).
                import zipfile
                if zipfile.is_zipfile(path):
                    with zipfile.ZipFile(path) as z:
                        for zi in z.infolist():
                            if zi.is_dir() or not zi.filename.startswith('data/noarch/'): continue
                            with z.open(zi) as zs: R.file('game/' + zi.filename[len('data/noarch/'):], zs, (zi.external_attr >> 16) & 0o777 or 0o644)
            elif kind == 'elf':
                R.file(os.path.basename(path), fh, 0o755)
            elif kind in ('flatpak', 'flatpakref'):
                ost = _ostree()
                try:
                    unsigned_ok = os.environ.get('DAISY_FLATPAK_UNSIGNED') == '1'
                    if kind == 'flatpak':
                        binfo, nf, nl = ost.bundle_tree(path, R, unsigned_ok)
                        res.update(flatpak_ref=binfo.get('ref', ''), objects=nf + nl, signed=binfo.get('signed'), warnings=binfo.get('warnings'))
                    else:
                        arch = flatpak_arch()
                        repo = ost.Repo(info['url'], None, flatpak_keys(info.get('gpgkey')), unsigned_ok)
                        refs = repo.refs()     # every arch's (a subsummary each, when the repository is indexed)
                        ref = next((r for r in (f'app/{info["flatpak_id"]}/{a}/{info["branch"]}' for a in (arch, 'x86_64', 'aarch64')) if r in refs), None)
                        if not ref: raise ost.Bad(f'app/{info["flatpak_id"]}/<arch>/{info["branch"]} is not in {info["url"]}')
                        ents = ost.walk_commit(repo.store, refs[ref], repo.fetch)
                        nf, nl = ost.write_tree(repo.store, ents, R, None, repo.fetch_file)
                        res.update(flatpak_ref=ref, objects=nf + nl, signed=repo.signed, fresh=repo.fresh)
                except ost.Bad as ex:
                    raise SystemExit(f'elf2mac: {os.path.basename(path)}: {ex}')
            else:
                raise SystemExit(f'elf2mac: {path}: not a Linux program or package')
        R.finish()
        res.update(files=R.files, skipped=R.skipped, collisions=R.collisions)
        if kind in ('flatpak', 'flatpakref'):
            # the app's commit is a deploy folder (metadata, files/, export/): the same as an installed app from here
            app = unpack(R.root, out)
            app['kind'], app['path'] = kind, path
            app['flatpak_ref'], app['objects'] = res.get('flatpak_ref', ''), res.get('objects', 0)
            app['files'], app['skipped'], app['collisions'] = res['files'], res['skipped'], res['collisions']
            app['signed'], app['warnings'] = res.get('signed'), res.get('warnings') or []
            app['fresh'] = res.get('fresh')
            rt = app.get('runtime')
            if kind == 'flatpakref' and rt and not app.get('kit'):
                # the runtime's libraries the app needs, from the runtime's repository (RuntimeRepo names a .flatpakrepo,
                # whose Url is the repository; else the app's own), fetched by name
                url, rkey = info['url'], info.get('gpgkey')
                if info.get('runtime_repo'):
                    url, rkey, err = runtime_repo_source(info['runtime_repo'], url, rkey, os.environ.get('DAISY_FLATPAK_UNSIGNED') == '1')
                    if err: app['runtime_repo_error'] = err
                meta_ = _keyfile(open(os.path.join(os.path.dirname(app['root']), 'metadata'), encoding='utf-8', errors='replace').read())
                try:
                    kit, got, miss, inst = flatpak_runtime_fetch(url, 'runtime/' + rt, app['root'], out.rstrip('/') + '-runtime', None,
                                                                 flatpak_keys(rkey), os.environ.get('DAISY_FLATPAK_UNSIGNED') == '1',
                                                                 (meta_.get('Application') or {}).get('sdk'))
                    app.update(kit=kit, runtime_found=True, runtime_fetched=got, runtime_missing=miss, runtime_instead=inst)
                except (ost.Bad, OSError) as ex:
                    app['runtime_error'] = str(ex)
            return app
    res['name'] = _pkg_name(path, info)
    res.update(rank(res['root'], res['name']))
    if res.get('deps'):
        res['candidates'] = [c for c in res['candidates'] if c['path'] in own]
        res['program'] = res['candidates'][0]['path'] if res['candidates'] else None
    return res


# ---------------------------------------------------------------- choosing the program
PATHDIRS = ('usr/bin', 'usr/games', 'bin', 'usr/local/bin', 'usr/sbin', 'sbin', 'usr/local/games')


def _elf_info(p):
    """(machine, kind) of an ELF file, or None"""
    try:
        with open(p, 'rb') as h:
            hd = h.read(1 << 16)
            if hd[:4] != b'\x7fELF': return None
            try: e = Elf(hd, p)
            except (ValueError, struct.error):
                # the section headers or the dynamic section past the first 64 KB (a 300 KB game, /usr/games/blobwars):
                # the whole file, up to 512 MB
                if os.path.getsize(p) > (512 << 20): return None
                h.seek(0); e = Elf(h.read(), p)
        return EM.get(e.machine, f'em{e.machine}'), e.kind()
    except (OSError, ValueError, struct.error):
        return None


def _exec_tokens(line):
    """the program a .desktop Exec= line runs: field codes and env wrappers taken away"""
    import shlex
    try: toks = shlex.split(line)
    except ValueError: toks = line.split()
    toks = [t for t in toks if not (len(t) == 2 and t[0] == '%')]
    while toks and (toks[0] in ('env', '/usr/bin/env') or ('=' in toks[0] and not toks[0].startswith('/'))): toks.pop(0)
    return toks


def rank(root, name=''):
    """the programs in an unpacked package, best first: [{path, score, why, machine, type}] (paths relative to root)"""
    import re
    root = os.path.realpath(root)
    inside = lambda p: (lambda rp: rp == root or rp.startswith(root + os.sep))(os.path.realpath(p))
    elfs, scripts, desktops, byname = {}, [], [], {}
    for top, dirs, files in os.walk(root):
        for fn in files:
            p = os.path.join(top, fn)
            if not inside(p) or not os.path.isfile(p): continue
            if fn.endswith('.desktop'): desktops.append(p); continue
            try:
                with open(p, 'rb') as h: hd = h.read(4)
            except OSError: continue
            if hd == b'\x7fELF':
                rp = os.path.realpath(p)
                inf = elfs.get(rp) or _elf_info(rp)
                if inf: elfs[rp] = inf; byname.setdefault(fn, set()).add(rp); byname.setdefault(os.path.basename(rp), set()).add(rp)
            elif hd[:2] == b'#!': scripts.append(p)
    credit = {}   # real path -> (score, why)

    def give(rp, pts, why):
        if rp in elfs and pts > credit.get(rp, (0, ''))[0]: credit[rp] = (pts, why)

    def resolve(tok, here):
        """a path a script or Exec= names, as a file inside the package"""
        t0 = tok.strip('"\'')
        # "$HERE/bin/x", "${APPDIR}/x", "$(dirname "$0")/x", "${0%/*}/x": a variable in front means beside the script
        t = re.sub(r'\$\(\s*dirname[^)]*\)|\$\{0%/\*\}|\$\{?[A-Za-z_][A-Za-z0-9_]*\}?|\$0', '', t0)
        ts = t.lstrip('/')
        if not ts or t.endswith('/'): return None
        if '/' not in t:
            tries = [os.path.join(here, ts)] + [os.path.join(root, d, ts) for d in PATHDIRS]
        elif t0.startswith('/'):
            tries = [os.path.join(root, ts), os.path.join(here, ts)]   # an absolute path is the package's own "/"
        else:
            tries = [os.path.join(here, ts), os.path.join(root, ts)]
        for c in tries:
            if os.path.isfile(c) and inside(c): return os.path.realpath(c)
        hit = byname.get(os.path.basename(t))
        return next(iter(hit)) if hit and len(hit) == 1 else None

    def follow(rp, pts, why, depth=0):
        """credit the ELF a file is, or the ELF a script runs (exec lines first, then any line naming one)"""
        if rp in elfs: give(rp, pts, why); return True
        if depth > 2 or not os.path.isfile(rp): return False
        try: txt = open(rp, 'rb').read(1 << 16).decode('utf-8', 'replace')
        except OSError: return False
        lines = [ln.strip() for ln in txt.splitlines() if ln.strip() and not ln.strip().startswith('#')]
        found = False
        for want_exec in (True, False):
            for ln in lines:
                if want_exec != bool(re.match(r'(exec\b|.*\bexec\s)', ln)): continue
                for tok in re.findall(r'"[^"]*"|\'[^\']*\'|\S+', ln):
                    if tok in ('exec', 'then', 'do', 'else') or tok.startswith('-'): continue
                    r = resolve(tok, os.path.dirname(rp))
                    if r and r != os.path.realpath(rp) and follow(r, pts - 50 * depth, why + f' (through {os.path.relpath(rp, root)})', depth + 1):
                        found = True
                if found: return True
        return found

    names = {name.lower()} if name else set()
    java_jar, runtime = [], set()
    # 1 .desktop entries: what the package says starts it
    for d in sorted(desktops):
        try: txt = open(d, encoding='utf-8', errors='replace').read(1 << 16)
        except OSError: continue
        sec, ex, typ, hidden = '', None, 'Application', False
        for ln in txt.splitlines():
            ln = ln.strip()
            if ln.startswith('['): sec = ln; continue
            if sec != '[Desktop Entry]': continue
            k, _, v = ln.partition('=')
            if k == 'Exec': ex = v
            elif k == 'Type': typ = v
            elif k in ('NoDisplay', 'Hidden') and v.lower() == 'true': hidden = True
            elif k == 'Name' and v: names.add(v.lower())
        names.add(os.path.basename(d)[:-8].lower())
        if not ex or typ != 'Application': continue
        toks = _exec_tokens(ex)
        if not toks: continue
        # "java -jar game.jar": the program is the jar, the bundled java beside it is a runtime (it was picked and
        # lifted as the game). Recorded for the caller, which refuses with that reason until the Java route exists.
        if os.path.basename(toks[0]).lower() in ('java', 'javaw') and '-jar' in toks[1:-1]:
            jar = toks[toks.index('-jar') + 1]; java_jar.append(jar)
            jr = resolve(toks[0], os.path.dirname(d))
            if jr: runtime.add(jr)
            continue
        names.add(os.path.basename(toks[0]).lower())
        r = resolve(toks[0], os.path.dirname(d))
        if r: follow(r, 1000 - (300 if hidden else 0), f'the .desktop entry {os.path.relpath(d, root)} starts it (Exec={ex.strip()})')
    # 2 AppRun: an AppImage's own start file (a script, or an ELF launcher that runs the .desktop Exec)
    ar = os.path.join(root, 'AppRun')
    if os.path.isfile(ar) and inside(ar) and os.path.realpath(ar) not in elfs:
        follow(os.path.realpath(ar), 800, 'AppRun starts it')
    # 2b a start script that runs "java ... -jar X.jar" (a game's bundled runtime): the program is the jar
    for sc in scripts:
        try: txt = open(sc, 'rb').read(1 << 16).decode('utf-8', 'replace')
        except OSError: continue
        for m in re.finditer(r'(\S*\bjavaw?)\s[^\n]*?-jar\s+["\']?([^\s"\']+\.jar)', txt):
            jp = resolve(m.group(2), os.path.dirname(sc)); jv = resolve(m.group(1), os.path.dirname(sc))
            if jp: java_jar.append(os.path.relpath(jp, root))
            if jv: runtime.add(jv)
    # 3 start scripts: shell scripts at the top or in a bin folder, named like the package or "start"/"run"/"launch"
    for s in scripts:
        rel = os.path.relpath(s, root); stem = os.path.basename(s).lower().rsplit('.', 1)[0]
        if rel.count('/') > 2 and not any(rel.startswith(d + '/') for d in PATHDIRS): continue
        named = stem in names or any(w in stem for w in ('start', 'run', 'launch', 'play')) or any(n and n in stem for n in names)
        follow(os.path.realpath(s), 600 if named else 400, 'a start script runs it')
    # 4 the ELF files themselves
    out = []
    for rp, (mach, kind) in elfs.items():
        rel = os.path.relpath(rp, root); fn = os.path.basename(rp).lower(); stem = fn.rsplit('.', 1)[0] if '.' in fn[1:] else fn
        if kind in ('shared-library', 'object', 'core') or re.search(r'\.so(\.\d+)*$', fn): continue
        pts, why = credit.get(rp, (0, ''))
        why = [why] if why else []
        if any(n and (stem == n or fn == n or stem.replace('_', '-') == n.replace(' ', '-')) for n in names):
            pts += 300; why.append('named after the package')
        elif any(n and len(n) > 2 and n in fn for n in names):
            pts += 150; why.append('its name holds the package name')
        if any(rel.startswith(d + '/') for d in PATHDIRS) or '/bin/' in '/' + rel: pts += 100; why.append('in a bin folder')
        if re.search(r'(^|/)(lib|lib64|libexec)/', rel): pts -= 200; why.append('in a library folder')
        # a helper word at the start of a word of the name (crash_reporter, chrome-sandbox), never inside one:
        # "contest", "latest" and "updatedgame" were helpers; and never in the program named after the package
        h = next((w for w in HELPER if re.search(r'(^|[^a-z0-9])' + re.escape(w), fn)), None)
        own = any(n and (stem == n or fn == n) for n in names)
        if h and not own and credit.get(rp, (0,))[0] < 800: pts -= 900; why.insert(0, f'"{h}" in its name: a helper, not the program')
        if rp in runtime: pts -= 2000; why.insert(0, 'the Java runtime a .desktop entry runs the program with')
        # the 64-bit build of a pair (game.x86 and game.x86_64 beside each other)
        if mach in ('x86_64', 'arm64'): pts += 200
        if fn == 'apprun': pts -= 500; why.insert(0, "the AppImage's launcher (it runs the .desktop program)")
        if mach not in ('x86_64', 'arm64', 'i386', 'arm', 'riscv64', 'ppc64le', 'mips'): pts -= 2000; why.insert(0, f'{mach}: no route')
        sz = os.path.getsize(rp); pts += min(60, sz.bit_length() * 2)
        why.append(f'{mach} {kind}, {sz / 1048576:.1f} MB')
        out.append(dict(path=rel, score=pts, why=', '.join(why), machine=mach, type=kind))
    out.sort(key=lambda c: (-c['score'], c['path']))
    return dict(candidates=out, program=out[0]['path'] if out else None, java=java_jar,
                desktop=sorted(os.path.relpath(d, root) for d in desktops))


# ================================================================ system calls
# name, x86-64 number, arm64 (generic) number or None, what the Linux layer does, implemented in linux/lx_sys.c
D, T, E, R, N = 'same call', 'converted', 'emulated', 'refused', 'not yet'
SYSCALLS = [
    ('read', 0, 63, D, 1), ('write', 1, 64, D, 1), ('open', 2, None, T, 1), ('close', 3, 57, D, 1),
    ('stat', 4, None, T, 1), ('fstat', 5, 80, T, 1), ('lstat', 6, None, T, 1), ('poll', 7, None, D, 1),
    ('lseek', 8, 62, D, 1), ('mmap', 9, 222, T, 1), ('mprotect', 10, 226, T, 1), ('munmap', 11, 215, T, 1),
    ('brk', 12, 214, E, 1), ('rt_sigaction', 13, 134, E, 1), ('rt_sigprocmask', 14, 135, E, 1), ('rt_sigreturn', 15, 139, E, 1),
    ('ioctl', 16, 29, T, 1), ('pread64', 17, 67, D, 1), ('pwrite64', 18, 68, D, 1), ('readv', 19, 65, D, 1),
    ('writev', 20, 66, D, 1), ('access', 21, None, D, 1), ('pipe', 22, None, D, 1), ('select', 23, None, T, 1),
    ('sched_yield', 24, 124, D, 1), ('mremap', 25, 216, E, 1), ('msync', 26, 227, T, 0), ('madvise', 28, 233, E, 1),
    ('shmget', 29, 194, E, 1), ('shmat', 30, 196, E, 1), ('shmctl', 31, 195, E, 1), ('shmdt', 67, 197, E, 1), ('pselect6', 270, 72, T, 1),
    ('pause', 34, None, D, 1), ('alarm', 37, None, D, 1), ('dup', 32, 23, D, 1), ('dup2', 33, None, D, 1), ('nanosleep', 35, 101, D, 1), ('getpid', 39, 172, D, 1),
    ('socket', 41, 198, T, 1), ('connect', 42, 203, T, 1), ('clone', 56, 220, E, 1), ('fork', 57, None, D, 1),
    ('vfork', 58, None, D, 1), ('execve', 59, 221, E, 1), ('exit', 60, 93, D, 1), ('wait4', 61, 260, T, 1),
    ('kill', 62, 129, T, 1), ('uname', 63, 160, E, 1), ('fcntl', 72, 25, T, 1), ('fsync', 74, 82, D, 1),
    ('getcwd', 79, 17, D, 1), ('chdir', 80, 49, D, 1), ('rename', 82, None, D, 1), ('mkdir', 83, None, D, 1),
    ('rmdir', 84, None, D, 1), ('unlink', 87, None, D, 1), ('readlink', 89, None, E, 1), ('umask', 95, 166, D, 1),
    ('gettimeofday', 96, 169, D, 1), ('getrlimit', 97, 163, T, 1), ('sysinfo', 99, 179, E, 1), ('getuid', 102, 174, D, 1),
    ('getgid', 104, 176, D, 1), ('geteuid', 107, 175, D, 1), ('getegid', 108, 177, D, 1), ('getppid', 110, 173, D, 1),
    ('sigaltstack', 131, 132, E, 1), ('prctl', 157, 167, E, 1), ('arch_prctl', 158, None, E, 1), ('gettid', 186, 178, E, 1),
    ('time', 201, None, D, 1), ('futex', 202, 98, E, 1), ('sched_getaffinity', 204, 123, E, 1),
    ('getdents64', 217, 61, E, 1), ('set_tid_address', 218, 96, E, 1), ('clock_gettime', 228, 113, T, 1),
    ('clock_getres', 229, 114, T, 1), ('clock_nanosleep', 230, 115, T, 1), ('exit_group', 231, 94, D, 1),
    ('tgkill', 234, 131, T, 1), ('openat', 257, 56, T, 1), ('mkdirat', 258, 34, T, 1), ('newfstatat', 262, 79, T, 1),
    ('unlinkat', 263, 35, T, 1), ('renameat', 264, 38, T, 1), ('readlinkat', 267, 78, E, 1), ('faccessat', 269, 48, T, 1),
    ('ppoll', 271, 73, T, 1), ('set_robust_list', 273, 99, E, 1), ('epoll_create1', 291, 20, E, 1),
    ('dup3', 292, 24, T, 1), ('pipe2', 293, 59, T, 1), ('eventfd2', 290, 19, E, 1), ('prlimit64', 302, 261, T, 1),
    ('getrandom', 318, 278, D, 1), ('memfd_create', 319, 279, E, 1), ('statx', 332, 291, T, 1), ('rseq', 334, 293, R, 1),
    ('clone3', 435, 435, E, 1), ('faccessat2', 439, 439, T, 1),
    # sockets, timers, timerfd and sigtimedwait (linux/lx_common.c; the i386 layer shares it)
    ('socketpair', 53, 199, T, 1), ('bind', 49, 200, T, 1), ('listen', 50, 201, D, 1), ('accept', 43, 202, T, 1),
    ('accept4', 288, 242, T, 1), ('getsockname', 51, 204, T, 1), ('getpeername', 52, 205, T, 1), ('sendto', 44, 206, T, 1),
    ('recvfrom', 45, 207, T, 1), ('setsockopt', 54, 208, T, 1), ('getsockopt', 55, 209, T, 1), ('shutdown', 48, 210, D, 1),
    ('sendmsg', 46, 211, T, 1), ('recvmsg', 47, 212, T, 1), ('timer_create', 222, 107, E, 1), ('timer_settime', 223, 110, E, 1),
    ('timer_gettime', 224, 108, E, 1), ('timer_getoverrun', 225, 109, E, 1), ('timer_delete', 226, 111, E, 1),
    ('timerfd_create', 283, 85, E, 1), ('timerfd_settime', 286, 86, E, 1), ('timerfd_gettime', 287, 87, E, 1),
    ('rt_sigtimedwait', 128, 137, E, 1),
    # what GLib, GIO, GTK and the libraries under them ask (mousepad's closure); numbers from Debian 13's
    # linux-libc-dev (x86_64-linux-gnu/asm/unistd_64.h, asm-generic/unistd.h)
    ('statfs', 137, 43, T, 1), ('fstatfs', 138, 44, T, 1), ('ftruncate', 77, 46, D, 1), ('truncate', 76, 45, D, 1),
    ('fchmod', 91, 52, D, 1), ('chmod', 90, None, D, 1), ('fchmodat', 268, 53, T, 1), ('fchown', 93, 55, D, 1),
    ('chown', 92, None, D, 1), ('lchown', 94, None, D, 1), ('fchownat', 260, 54, T, 1), ('fdatasync', 75, 83, T, 1),
    ('sync', 162, 81, D, 1), ('syncfs', 306, 267, T, 1), ('link', 86, None, D, 1), ('linkat', 265, 37, T, 1),
    ('symlink', 88, None, D, 1), ('symlinkat', 266, 36, D, 1), ('utimensat', 280, 88, T, 1), ('renameat2', 316, 276, T, 1),
    ('flock', 73, 32, D, 1), ('fchdir', 81, 50, D, 1), ('sendfile', 40, 71, E, 1), ('fadvise64', 221, 223, E, 1), ('fallocate', 285, 47, R, 1),
    ('setxattr', 188, 5, T, 1), ('lsetxattr', 189, 6, T, 1), ('fsetxattr', 190, 7, T, 1), ('getxattr', 191, 8, T, 1),
    ('lgetxattr', 192, 9, T, 1), ('fgetxattr', 193, 10, T, 1), ('listxattr', 194, 11, T, 1), ('llistxattr', 195, 12, T, 1),
    ('flistxattr', 196, 13, T, 1), ('removexattr', 197, 14, T, 1), ('lremovexattr', 198, 15, T, 1), ('fremovexattr', 199, 16, T, 1),
    ('eventfd', 284, None, E, 1), ('epoll_create', 213, None, E, 1), ('epoll_ctl', 233, 21, E, 1), ('epoll_wait', 232, None, E, 1),
    ('epoll_pwait', 281, 22, E, 1), ('epoll_pwait2', 441, 441, E, 1),
    ('getresuid', 118, 148, E, 1), ('getresgid', 120, 150, E, 1), ('getgroups', 115, 158, D, 1), ('setsid', 112, 157, D, 1),
    ('getpgid', 121, 155, D, 1), ('setpgid', 109, 154, D, 1), ('getsid', 124, 156, D, 1), ('getcpu', 309, 168, E, 1),
    ('getrusage', 98, 165, T, 1), ('times', 100, 153, D, 1), ('getpriority', 140, 141, T, 1), ('setpriority', 141, 140, D, 1),
    ('sched_getscheduler', 145, 120, E, 1), ('sched_getparam', 143, 121, E, 1), ('sched_setscheduler', 144, 119, E, 1),
    ('mlock', 149, 228, E, 1), ('munlock', 150, 229, E, 1), ('getitimer', 36, 102, D, 1), ('setitimer', 38, 103, D, 1),
    # refused on purpose, each caller having another way (linux/lx_sys.c lx_quiet_enosys): ENOSYS without a message
    ('inotify_init', 253, None, R, 1), ('inotify_init1', 294, 26, R, 1), ('inotify_add_watch', 254, 27, R, 1),
    ('inotify_rm_watch', 255, 28, R, 1), ('close_range', 436, 436, R, 1), ('copy_file_range', 326, 285, R, 1),
    ('pidfd_open', 434, 434, R, 1), ('signalfd', 282, None, R, 1), ('signalfd4', 289, 74, R, 1), ('capget', 125, 90, R, 1),
    ('splice', 275, 76, R, 1),
]
# the ppc64 numbers of the same calls (arch/powerpc/kernel/syscalls/syscall.tbl, as Debian 13's linux-libc-dev
# asm/unistd_64.h for powerpc64le lists them); riscv64 uses the generic numbering, the arm64 column above
PPC64_NR = {'read': 3, 'write': 4, 'open': 5, 'close': 6, 'stat': 106, 'fstat': 108, 'lstat': 107, 'poll': 167, 'lseek': 19, 'mmap': 90,
            'mprotect': 125, 'munmap': 91, 'brk': 45, 'rt_sigaction': 173, 'rt_sigprocmask': 174, 'rt_sigreturn': 172, 'ioctl': 54,
            'pread64': 179, 'pwrite64': 180, 'readv': 145, 'writev': 146, 'access': 33, 'pipe': 42, 'select': 82, 'sched_yield': 158,
            'mremap': 163, 'msync': 144, 'madvise': 205, 'shmget': 395, 'shmat': 397, 'shmctl': 396, 'shmdt': 398, 'pselect6': 280,
            'pause': 29, 'alarm': 27, 'dup': 41, 'dup2': 63, 'nanosleep': 162, 'getpid': 20, 'socket': 326, 'connect': 328, 'clone': 120,
            'fork': 2, 'vfork': 189, 'execve': 11, 'exit': 1, 'wait4': 114, 'kill': 37, 'uname': 122, 'fcntl': 55, 'fsync': 118,
            'getcwd': 182, 'chdir': 12, 'rename': 38, 'mkdir': 39, 'rmdir': 40, 'unlink': 10, 'readlink': 85, 'umask': 60,
            'gettimeofday': 78, 'getrlimit': 76, 'sysinfo': 116, 'getuid': 24, 'getgid': 47, 'geteuid': 49, 'getegid': 50,
            'getppid': 64, 'sigaltstack': 185, 'prctl': 171, 'gettid': 207, 'time': 13, 'futex': 221, 'sched_getaffinity': 223,
            'getdents64': 202, 'set_tid_address': 232, 'clock_gettime': 246, 'clock_getres': 247, 'clock_nanosleep': 248,
            'exit_group': 234, 'tgkill': 250, 'openat': 286, 'mkdirat': 287, 'newfstatat': 291, 'unlinkat': 292, 'renameat': 293,
            'readlinkat': 296, 'faccessat': 298, 'ppoll': 281, 'set_robust_list': 300, 'epoll_create1': 315, 'dup3': 316, 'pipe2': 317,
            'eventfd2': 314, 'prlimit64': 325, 'getrandom': 359, 'memfd_create': 360, 'statx': 383, 'rseq': 387, 'clone3': 435,
            'faccessat2': 439, 'socketpair': 333, 'bind': 327, 'listen': 329, 'accept': 330, 'accept4': 344, 'getsockname': 331,
            'getpeername': 332, 'sendto': 335, 'recvfrom': 337, 'setsockopt': 339, 'getsockopt': 340, 'shutdown': 338, 'sendmsg': 341,
            'recvmsg': 342, 'timer_create': 240, 'timer_settime': 241, 'timer_gettime': 242, 'timer_getoverrun': 243,
            'timer_delete': 244, 'timerfd_create': 306, 'timerfd_settime': 311, 'timerfd_gettime': 312, 'rt_sigtimedwait': 176}
# the mips64 n64 numbers, less 5000 (__NR_Linux), as Debian 13's linux-libc-dev asm/unistd_n64.h lists them
MIPS64_NR = {'read': 0, 'write': 1, 'open': 2, 'close': 3, 'stat': 4, 'fstat': 5, 'lstat': 6, 'poll': 7, 'lseek': 8, 'mmap': 9,
             'mprotect': 10, 'munmap': 11, 'brk': 12, 'rt_sigaction': 13, 'rt_sigprocmask': 14, 'rt_sigreturn': 211, 'ioctl': 15,
             'pread64': 16, 'pwrite64': 17, 'readv': 18, 'writev': 19, 'access': 20, 'pipe': 21, 'sched_yield': 23, 'mremap': 24,
             'msync': 25, 'madvise': 27, 'shmget': 28, 'shmat': 29, 'shmctl': 30, 'shmdt': 65, 'pselect6': 260, 'pause': 33,
             'alarm': 37, 'dup': 31, 'dup2': 32, 'nanosleep': 34, 'getpid': 38, 'socket': 40, 'connect': 41, 'clone': 55, 'fork':
             56, 'execve': 57, 'exit': 58, 'wait4': 59, 'kill': 60, 'uname': 61, 'fcntl': 70, 'fsync': 72, 'getcwd': 77, 'chdir':
             78, 'rename': 80, 'mkdir': 81, 'rmdir': 82, 'unlink': 85, 'readlink': 87, 'umask': 93, 'gettimeofday': 94,
             'getrlimit': 95, 'sysinfo': 97, 'getuid': 100, 'getgid': 102, 'geteuid': 105, 'getegid': 106, 'getppid': 108,
             'sigaltstack': 129, 'prctl': 153, 'gettid': 178, 'futex': 194, 'sched_getaffinity': 196, 'getdents64': 308,
             'set_tid_address': 212, 'clock_gettime': 222, 'clock_getres': 223, 'clock_nanosleep': 224, 'exit_group': 205,
             'tgkill': 225, 'openat': 247, 'mkdirat': 248, 'newfstatat': 252, 'unlinkat': 253, 'renameat': 254, 'readlinkat': 257,
             'faccessat': 259, 'ppoll': 261, 'set_robust_list': 268, 'epoll_create1': 285, 'dup3': 286, 'pipe2': 287, 'eventfd2':
             284, 'prlimit64': 297, 'getrandom': 313, 'memfd_create': 314, 'statx': 326, 'rseq': 327, 'clone3': 435, 'faccessat2':
             439, 'socketpair': 52, 'bind': 48, 'listen': 49, 'accept': 42, 'accept4': 293, 'getsockname': 50, 'getpeername': 51,
             'sendto': 43, 'recvfrom': 44, 'setsockopt': 53, 'getsockopt': 54, 'shutdown': 47, 'sendmsg': 45, 'recvmsg': 46,
             'timer_create': 216, 'timer_settime': 217, 'timer_gettime': 218, 'timer_getoverrun': 219, 'timer_delete': 220,
             'timerfd_create': 280, 'timerfd_settime': 282, 'timerfd_gettime': 281, 'rt_sigtimedwait': 126}
# what a program that only prints and exits needs, and what a static glibc asks for before main
CORE = ['read', 'write', 'openat', 'close', 'fstat', 'lseek', 'mmap', 'munmap', 'mprotect', 'brk', 'exit', 'exit_group',
        'arch_prctl', 'set_tid_address', 'set_robust_list', 'rseq', 'prlimit64', 'uname', 'readlinkat', 'getrandom',
        'clock_gettime', 'futex', 'ioctl', 'writev', 'rt_sigaction', 'rt_sigprocmask', 'newfstatat', 'getpid']


def gen_header():
    """linux/lx_sysnr.h: the names (one id each, for lx_sys's switch) and each ABI's numbers onto them"""
    xmax = max(x for _, x, _, _, _ in SYSCALLS) + 1
    xs = ['-1'] * xmax
    for k, (n, x, _, _, _) in enumerate(SYSCALLS): xs[x] = f'LX_{n}'
    amax = max(a for _, _, a, _, _ in SYSCALLS if a is not None) + 1
    ar = ['-1'] * amax
    for n, _, a, _, _ in SYSCALLS:
        if a is not None: ar[a] = f'LX_{n}'
    mmax = max(MIPS64_NR.values()) + 1
    mr = ['-1'] * mmax
    for n, v in MIPS64_NR.items(): mr[v] = f'LX_{n}'
    pmax = max(PPC64_NR.values()) + 1
    pr = ['-1'] * pmax
    for n, v in PPC64_NR.items(): pr[v] = f'LX_{n}'
    rows = lambda v: ''.join(('\n    ' if k % 8 == 0 else ' ') + s + ',' for k, s in enumerate(v))
    return ('/* generated by tools/elf2mac.py gen-header from its SYSCALLS table - do not edit */\n#pragma once\n'
            'enum {' + ''.join(f'\n    LX_{n} = {k},' for k, (n, *_) in enumerate(SYSCALLS)) + f'\n    LX_COUNT = {len(SYSCALLS)}\n}};\n'
            f'#define LX_X64_COUNT {xmax}\n#define LX_A64_COUNT {amax}\n#define LX_PPC_COUNT {pmax}\n#define LX_MIPS_COUNT {mmax}\n'
            'static const char *const lx_names[LX_COUNT] = {' + ''.join(f'\n    "{n}",' for n, *_ in SYSCALLS) + '\n};\n'
            '/* x86-64 system call number -> id (-1: not in the table) */\n'
            f'static const short lx_x64_ids[LX_X64_COUNT] = {{{rows(xs)}\n}};\n'
            '/* arm64 (the generic Linux numbering) -> id */\n'
            f'static const short lx_a64_ids[LX_A64_COUNT] __attribute__((unused)) = {{{rows(ar)}\n}};\n'
            '/* ppc64 -> id */\n'
            f'static const short lx_ppc_ids[LX_PPC_COUNT] __attribute__((unused)) = {{{rows(pr)}\n}};\n'
            '/* mips64 n64, less 5000 -> id */\n'
            f'static const short lx_mips_ids[LX_MIPS_COUNT] __attribute__((unused)) = {{{rows(mr)}\n}};\n')


# The i386 numbers (arch/x86/entry/syscalls/syscall_32.tbl) the i386 layer knows, by name: 1 = answered in
# linux/lx32_sys.c or lx32_sig.c, 0 = named in its "not in the layer yet" message only. linux/lx32_sysnr.h is generated
# from this (gen-header32); the selftest holds the two, and the layer's cases, to each other.
I386_SYSCALLS = [
    ('exit', 1, 1), ('fork', 2, 1), ('read', 3, 1), ('write', 4, 1), ('open', 5, 1), ('close', 6, 1), ('waitpid', 7, 1),
    ('creat', 8, 1), ('link', 9, 1), ('unlink', 10, 1), ('execve', 11, 1), ('chdir', 12, 1), ('time', 13, 1),
    ('chmod', 15, 1), ('lseek', 19, 1), ('getpid', 20, 1), ('getuid', 24, 1), ('alarm', 27, 1), ('pause', 29, 1),
    ('access', 33, 1), ('kill', 37, 1), ('rename', 38, 1), ('mkdir', 39, 1), ('rmdir', 40, 1), ('dup', 41, 1),
    ('pipe', 42, 1), ('times', 43, 1), ('brk', 45, 1), ('getgid', 47, 1), ('signal', 48, 0), ('geteuid', 49, 1),
    ('getegid', 50, 1), ('ioctl', 54, 1), ('fcntl', 55, 1), ('setpgid', 57, 1), ('umask', 60, 1), ('dup2', 63, 1),
    ('getppid', 64, 1), ('getpgrp', 65, 1), ('setsid', 66, 1), ('sigaction', 67, 1), ('sigsuspend', 72, 0),
    ('getrlimit', 76, 1), ('getrusage', 77, 1), ('gettimeofday', 78, 1), ('symlink', 83, 1), ('readlink', 85, 1),
    ('mmap', 90, 1), ('munmap', 91, 1), ('truncate', 92, 1), ('ftruncate', 93, 1), ('fchmod', 94, 1),
    ('socketcall', 102, 1), ('setitimer', 104, 0), ('stat', 106, 0), ('lstat', 107, 0), ('fstat', 108, 0),
    ('wait4', 114, 1), ('sysinfo', 116, 1), ('ipc', 117, 1), ('fsync', 118, 1), ('sigreturn', 119, 1), ('clone', 120, 1),
    ('uname', 122, 1), ('modify_ldt', 123, 0), ('mprotect', 125, 1), ('sigprocmask', 126, 1), ('getpgid', 132, 1),
    ('fchdir', 133, 1), ('personality', 136, 1), ('_llseek', 140, 1), ('getdents', 141, 0), ('_newselect', 142, 1),
    ('flock', 143, 1), ('msync', 144, 1), ('readv', 145, 1), ('writev', 146, 1), ('getsid', 147, 1), ('fdatasync', 148, 1),
    ('mlock', 150, 1), ('munlock', 151, 1), ('sched_getparam', 155, 1), ('sched_getscheduler', 157, 1),
    ('sched_yield', 158, 1), ('sched_get_priority_max', 159, 1), ('sched_get_priority_min', 160, 1), ('nanosleep', 162, 1),
    ('mremap', 163, 1), ('getresuid', 165, 1), ('poll', 168, 1), ('getresgid', 171, 1), ('prctl', 172, 1),
    ('rt_sigreturn', 173, 1), ('rt_sigaction', 174, 1), ('rt_sigprocmask', 175, 1), ('rt_sigpending', 176, 1),
    ('rt_sigtimedwait', 177, 1), ('rt_sigsuspend', 179, 1), ('pread64', 180, 1), ('pwrite64', 181, 1), ('chown', 182, 1),
    ('getcwd', 183, 1), ('sigaltstack', 186, 1), ('sendfile', 187, 0), ('vfork', 190, 1), ('ugetrlimit', 191, 1),
    ('mmap2', 192, 1), ('truncate64', 193, 1), ('ftruncate64', 194, 1), ('stat64', 195, 1), ('lstat64', 196, 1),
    ('fstat64', 197, 1), ('lchown32', 198, 1), ('getuid32', 199, 1), ('getgid32', 200, 1), ('geteuid32', 201, 1),
    ('getegid32', 202, 1), ('getgroups32', 205, 1), ('fchown32', 207, 1), ('getresuid32', 209, 1), ('getresgid32', 211, 1),
    ('chown32', 212, 1), ('madvise', 219, 1), ('getdents64', 220, 1), ('fcntl64', 221, 1), ('gettid', 224, 1),
    ('tkill', 238, 1), ('futex', 240, 1), ('sched_setaffinity', 241, 1), ('sched_getaffinity', 242, 1),
    ('set_thread_area', 243, 1), ('get_thread_area', 244, 1), ('fadvise64', 250, 1), ('exit_group', 252, 1),
    ('epoll_create', 254, 1), ('epoll_ctl', 255, 1), ('epoll_wait', 256, 1), ('epoll_pwait', 319, 1), ('set_tid_address', 258, 1), ('clock_gettime', 265, 1), ('clock_getres', 266, 1),
    ('clock_nanosleep', 267, 1), ('statfs64', 268, 1), ('fstatfs64', 269, 1), ('tgkill', 270, 1), ('utimes', 271, 1),
    ('fadvise64_64', 272, 1), ('waitid', 284, 0), ('inotify_init', 291, 0), ('openat', 295, 1), ('mkdirat', 296, 1),
    ('fchownat', 298, 1), ('fstatat64', 300, 1), ('unlinkat', 301, 1), ('renameat', 302, 1), ('linkat', 303, 1),
    ('symlinkat', 304, 1), ('readlinkat', 305, 1), ('fchmodat', 306, 1), ('faccessat', 307, 1), ('pselect6', 308, 1),
    ('ppoll', 309, 1), ('set_robust_list', 311, 1), ('get_robust_list', 312, 1), ('getcpu', 318, 1), ('utimensat', 320, 1),
    ('eventfd', 323, 1), ('fallocate', 324, 1), ('eventfd2', 328, 1), ('epoll_create1', 329, 1), ('dup3', 330, 1),
    ('pipe2', 331, 1), ('prlimit64', 340, 1), ('renameat2', 353, 1), ('getrandom', 355, 1), ('memfd_create', 356, 1), ('shmget', 395, 1), ('shmctl', 396, 1), ('shmat', 397, 1), ('shmdt', 398, 1),
    ('socket', 359, 1), ('socketpair', 360, 1), ('connect', 362, 1), ('membarrier', 375, 1), ('statx', 383, 1),
    ('arch_prctl', 384, 1), ('rseq', 386, 1), ('clock_gettime64', 403, 1), ('clock_getres_time64', 406, 1),
    ('clock_nanosleep_time64', 407, 1), ('utimensat_time64', 412, 1), ('pselect6_time64', 413, 1), ('ppoll_time64', 414, 1),
    ('rt_sigtimedwait_time64', 421, 1), ('futex_time64', 422, 1), ('clone3', 435, 1), ('close_range', 436, 1),
    ('faccessat2', 439, 1),
    # sockets, timers and timerfd (linux/lx_common.c)
    ('bind', 361, 1), ('listen', 363, 1), ('accept4', 364, 1), ('getsockopt', 365, 1), ('setsockopt', 366, 1),
    ('getsockname', 367, 1), ('getpeername', 368, 1), ('sendto', 369, 1), ('sendmsg', 370, 1), ('recvfrom', 371, 1),
    ('recvmsg', 372, 1), ('shutdown', 373, 1), ('timer_create', 259, 1), ('timer_settime', 260, 1), ('timer_gettime', 261, 1),
    ('timer_getoverrun', 262, 1), ('timer_delete', 263, 1), ('timerfd_create', 322, 1), ('timerfd_settime', 325, 1),
    ('timerfd_gettime', 326, 1), ('timer_gettime64', 408, 1), ('timer_settime64', 409, 1), ('timerfd_gettime64', 410, 1),
    ('timerfd_settime64', 411, 1),
]


def gen_header32():
    """linux/lx32_sysnr.h: the i386 numbers by name, and each number's name for the layer's messages"""
    top = max(n for _, n, _ in I386_SYSCALLS) + 1
    names = ['0'] * top
    for nm, n, _ in I386_SYSCALLS: names[n] = f'"{nm}"'
    return ('/* generated by tools/elf2mac.py gen-header32 from its I386_SYSCALLS table - do not edit */\n#pragma once\n'
            'enum {' + ''.join(f'\n    LX32_{nm} = {n},' for nm, n, _ in I386_SYSCALLS) + f'\n    LX32_NR_COUNT = {top}\n}};\n'
            'static const char *const lx32_names[LX32_NR_COUNT] __attribute__((unused)) = {' +
            ''.join(('\n    ' if k % 8 == 0 else ' ') + v + ',' for k, v in enumerate(names)) + '\n};\n')


# The ARM EABI numbers (arch/arm/tools/syscall.tbl) of the calls the 32-bit layer answers, by name: linux/lr32_rt.c turns
# each into the layer's (i386) number for the same name, so the two tables meet only through names. Four ARM calls
# carry another's meaning (the right-hand name): accept, send and recv are accept4, sendto and recvfrom with zeros, and
# arm_fadvise64_64 is fadvise64_64 with the advice moved; lr32_svc reshapes their arguments (and the 64-bit ones the
# EABI starts at an even register: pread64, pwrite64, truncate64, ftruncate64). Calls the EABI dropped (time, alarm,
# mmap, socketcall, ipc, getrlimit, select) have no number here; set_tls, cacheflush and get_tls (0xf0000 + n) are
# answered in lr32_rt.c.
ARM_SYSCALLS = [
    ('exit', 1), ('fork', 2), ('read', 3), ('write', 4), ('open', 5), ('close', 6), ('creat', 8), ('link', 9),
    ('unlink', 10), ('execve', 11), ('chdir', 12), ('chmod', 15), ('lseek', 19), ('getpid', 20), ('getuid', 24),
    ('pause', 29), ('access', 33), ('kill', 37), ('rename', 38), ('mkdir', 39), ('rmdir', 40), ('dup', 41), ('pipe', 42),
    ('times', 43), ('brk', 45), ('getgid', 47), ('geteuid', 49), ('getegid', 50), ('ioctl', 54), ('fcntl', 55),
    ('setpgid', 57), ('umask', 60), ('dup2', 63), ('getppid', 64), ('getpgrp', 65), ('setsid', 66), ('sigaction', 67),
    ('sigsuspend', 72), ('getrusage', 77), ('gettimeofday', 78), ('symlink', 83), ('readlink', 85), ('munmap', 91),
    ('truncate', 92), ('ftruncate', 93), ('fchmod', 94), ('setitimer', 104), ('stat', 106), ('lstat', 107), ('fstat', 108),
    ('wait4', 114), ('sysinfo', 116), ('fsync', 118), ('sigreturn', 119), ('clone', 120), ('uname', 122),
    ('mprotect', 125), ('sigprocmask', 126), ('getpgid', 132), ('fchdir', 133), ('personality', 136), ('_llseek', 140),
    ('getdents', 141), ('_newselect', 142), ('flock', 143), ('msync', 144), ('readv', 145), ('writev', 146),
    ('getsid', 147), ('fdatasync', 148), ('mlock', 150), ('munlock', 151), ('sched_getparam', 155),
    ('sched_getscheduler', 157), ('sched_yield', 158), ('sched_get_priority_max', 159), ('sched_get_priority_min', 160),
    ('nanosleep', 162), ('mremap', 163), ('getresuid', 165), ('poll', 168), ('getresgid', 171), ('prctl', 172),
    ('rt_sigreturn', 173), ('rt_sigaction', 174), ('rt_sigprocmask', 175), ('rt_sigpending', 176),
    ('rt_sigtimedwait', 177), ('rt_sigsuspend', 179), ('pread64', 180), ('pwrite64', 181), ('chown', 182),
    ('getcwd', 183), ('sigaltstack', 186), ('sendfile', 187), ('vfork', 190), ('ugetrlimit', 191), ('mmap2', 192),
    ('truncate64', 193), ('ftruncate64', 194), ('stat64', 195), ('lstat64', 196), ('fstat64', 197), ('lchown32', 198),
    ('getuid32', 199), ('getgid32', 200), ('geteuid32', 201), ('getegid32', 202), ('getgroups32', 205),
    ('fchown32', 207), ('getresuid32', 209), ('getresgid32', 211), ('chown32', 212), ('getdents64', 217),
    ('madvise', 220), ('fcntl64', 221), ('gettid', 224), ('tkill', 238), ('futex', 240), ('sched_setaffinity', 241),
    ('sched_getaffinity', 242), ('exit_group', 248), ('epoll_create', 250), ('epoll_ctl', 251), ('epoll_wait', 252), ('set_tid_address', 256), ('epoll_pwait', 346),
    ('timer_create', 257), ('timer_settime', 258), ('timer_gettime', 259), ('timer_getoverrun', 260),
    ('timer_delete', 261), ('clock_gettime', 263), ('clock_getres', 264), ('clock_nanosleep', 265), ('statfs64', 266),
    ('fstatfs64', 267), ('tgkill', 268), ('utimes', 269), ('arm_fadvise64_64', 270, 'fadvise64_64'), ('waitid', 280),
    ('socket', 281), ('bind', 282), ('connect', 283), ('listen', 284), ('accept', 285, 'accept4'), ('getsockname', 286),
    ('getpeername', 287), ('socketpair', 288), ('send', 289, 'sendto'), ('sendto', 290), ('recv', 291, 'recvfrom'),
    ('recvfrom', 292), ('shutdown', 293), ('setsockopt', 294), ('getsockopt', 295), ('sendmsg', 296), ('recvmsg', 297),
    ('inotify_init', 316), ('openat', 322), ('mkdirat', 323), ('fchownat', 325), ('fstatat64', 327), ('unlinkat', 328),
    ('renameat', 329), ('linkat', 330), ('symlinkat', 331), ('readlinkat', 332), ('fchmodat', 333), ('faccessat', 334),
    ('pselect6', 335), ('ppoll', 336), ('set_robust_list', 338), ('get_robust_list', 339), ('getcpu', 345),
    ('utimensat', 348), ('timerfd_create', 350), ('eventfd', 351), ('fallocate', 352), ('timerfd_settime', 353),
    ('timerfd_gettime', 354), ('eventfd2', 356), ('epoll_create1', 357), ('dup3', 358), ('pipe2', 359), ('accept4', 366),
    ('shmat', 305), ('shmdt', 306), ('shmget', 307), ('shmctl', 308), ('prlimit64', 369), ('renameat2', 382), ('getrandom', 384), ('memfd_create', 385), ('membarrier', 389),
    ('statx', 397), ('rseq', 398), ('clock_gettime64', 403), ('clock_getres_time64', 406),
    ('clock_nanosleep_time64', 407), ('timer_gettime64', 408), ('timer_settime64', 409), ('timerfd_gettime64', 410),
    ('timerfd_settime64', 411), ('utimensat_time64', 412), ('pselect6_time64', 413), ('ppoll_time64', 414),
    ('rt_sigtimedwait_time64', 421), ('futex_time64', 422), ('clone3', 435), ('close_range', 436), ('faccessat2', 439),
]


# the MIPS o32 numbers (asm/unistd_o32.h, less 4000) of every call the 32-bit layer has, by name, with the layer's
# (i386) name where it differs. lm32_rt.c reshapes the arguments o32 lays out differently: 64-bit arguments start at
# an even register, so pread64, pwrite64, truncate64, ftruncate64, fadvise64 and readahead carry a padding word; a
# fifth and later argument is on the stack (sp + 16); mmap's offset is in bytes (mmap2's in pages); accept, send and
# recv are accept4, sendto and recvfrom with zeros; pipe answers both descriptors in v0 and v1. set_thread_area and
# cacheflush are answered there too.
MIPS_O32_SYSCALLS = [
    ('exit', 1), ('fork', 2), ('read', 3), ('write', 4), ('open', 5), ('close', 6), ('waitpid', 7), ('creat', 8),
    ('link', 9), ('unlink', 10), ('execve', 11), ('chdir', 12), ('time', 13), ('chmod', 15), ('lseek', 19),
    ('getpid', 20), ('getuid', 24), ('alarm', 27), ('pause', 29), ('access', 33), ('kill', 37), ('rename', 38),
    ('mkdir', 39), ('rmdir', 40), ('dup', 41), ('pipe', 42), ('times', 43), ('brk', 45), ('getgid', 47), ('signal',
    48), ('geteuid', 49), ('getegid', 50), ('ioctl', 54), ('fcntl', 55), ('setpgid', 57), ('umask', 60), ('dup2',
    63), ('getppid', 64), ('getpgrp', 65), ('setsid', 66), ('sigaction', 67), ('sigsuspend', 72), ('getrlimit', 76,
    'ugetrlimit'), ('getrusage', 77), ('gettimeofday', 78), ('symlink', 83), ('readlink', 85), ('mmap', 90,
    'mmap2'), ('munmap', 91), ('truncate', 92), ('ftruncate', 93), ('fchmod', 94), ('socketcall', 102),
    ('setitimer', 104), ('stat', 106), ('lstat', 107), ('fstat', 108), ('wait4', 114), ('sysinfo', 116), ('ipc',
    117), ('fsync', 118), ('sigreturn', 119), ('clone', 120), ('uname', 122), ('modify_ldt', 123), ('mprotect',
    125), ('sigprocmask', 126), ('getpgid', 132), ('fchdir', 133), ('personality', 136), ('_llseek', 140),
    ('getdents', 141), ('_newselect', 142), ('flock', 143), ('msync', 144), ('readv', 145), ('writev', 146),
    ('getsid', 151), ('fdatasync', 152), ('mlock', 154), ('munlock', 155), ('sched_getparam', 159),
    ('sched_getscheduler', 161), ('sched_yield', 162), ('sched_get_priority_max', 163), ('sched_get_priority_min',
    164), ('nanosleep', 166), ('mremap', 167), ('accept', 168, 'accept4'), ('bind', 169), ('connect', 170),
    ('getpeername', 171), ('getsockname', 172), ('getsockopt', 173), ('listen', 174), ('recv', 175, 'recvfrom'),
    ('recvfrom', 176), ('recvmsg', 177), ('send', 178, 'sendto'), ('sendmsg', 179), ('sendto', 180), ('setsockopt',
    181), ('shutdown', 182), ('socket', 183), ('socketpair', 184), ('getresuid', 186), ('poll', 188), ('getresgid',
    191), ('prctl', 192), ('rt_sigreturn', 193), ('rt_sigaction', 194), ('rt_sigprocmask', 195), ('rt_sigpending',
    196), ('rt_sigtimedwait', 197), ('rt_sigsuspend', 199), ('pread64', 200), ('pwrite64', 201), ('chown', 202),
    ('getcwd', 203), ('sigaltstack', 206), ('sendfile', 207), ('mmap2', 210), ('truncate64', 211), ('ftruncate64',
    212), ('stat64', 213), ('lstat64', 214), ('fstat64', 215), ('madvise', 218), ('getdents64', 219), ('fcntl64',
    220), ('gettid', 222), ('tkill', 236), ('futex', 238), ('sched_setaffinity', 239), ('sched_getaffinity', 240),
    ('exit_group', 246), ('epoll_create', 248), ('epoll_ctl', 249), ('epoll_wait', 250), ('epoll_pwait', 313), ('set_tid_address', 252), ('fadvise64', 254, 'fadvise64_64'),
    ('statfs64', 255), ('fstatfs64', 256), ('timer_create', 257), ('timer_settime', 258), ('timer_gettime', 259),
    ('timer_getoverrun', 260), ('timer_delete', 261), ('clock_gettime', 263), ('clock_getres', 264),
    ('clock_nanosleep', 265), ('tgkill', 266), ('utimes', 267), ('waitid', 278), ('set_thread_area', 283),
    ('inotify_init', 284), ('openat', 288), ('mkdirat', 289), ('fchownat', 291), ('fstatat64', 293), ('unlinkat',
    294), ('renameat', 295), ('linkat', 296), ('symlinkat', 297), ('readlinkat', 298), ('fchmodat', 299),
    ('faccessat', 300), ('pselect6', 301), ('ppoll', 302), ('set_robust_list', 309), ('get_robust_list', 310),
    ('getcpu', 312), ('utimensat', 316), ('eventfd', 319), ('fallocate', 320), ('timerfd_create', 321),
    ('timerfd_gettime', 322), ('timerfd_settime', 323), ('eventfd2', 325), ('epoll_create1', 326), ('dup3', 327),
    ('pipe2', 328), ('accept4', 334), ('prlimit64', 338), ('renameat2', 351), ('getrandom', 353), ('memfd_create',
    354), ('membarrier', 358), ('statx', 366), ('rseq', 367), ('clock_gettime64', 403), ('clock_getres_time64',
    406), ('clock_nanosleep_time64', 407), ('timer_gettime64', 408), ('timer_settime64', 409), ('timerfd_gettime64',
    410), ('timerfd_settime64', 411), ('utimensat_time64', 412), ('pselect6_time64', 413), ('ppoll_time64', 414),
    ('rt_sigtimedwait_time64', 421), ('futex_time64', 422), ('clone3', 435), ('close_range', 436), ('faccessat2',
    439), ('shmget', 395), ('shmctl', 396), ('shmat', 397), ('shmdt', 398),
]


def gen_header_mips():
    """linux/lm32_sysnr.h: the o32 numbers (less 4000) by name, each one's name, and the layer's (i386) number for it"""
    i386 = {nm: n for nm, n, _ in I386_SYSCALLS}
    top = max(e[1] for e in MIPS_O32_SYSCALLS) + 1
    names, ids = ['0'] * top, ['0'] * top
    for e in MIPS_O32_SYSCALLS:
        names[e[1]] = f'"{e[0]}"'; ids[e[1]] = str(i386[e[2] if len(e) > 2 else e[0]])
    rows = lambda v: ''.join(('\n    ' if k % 12 == 0 else ' ') + x + ',' for k, x in enumerate(v))
    return ('/* generated by tools/elf2mac.py gen-header-mips from its MIPS_O32_SYSCALLS table - do not edit */\n#pragma once\n'
            'enum {' + ''.join(f'\n    LM32_{e[0]} = {e[1]},' for e in MIPS_O32_SYSCALLS) + f'\n    LM32_COUNT = {top}\n}};\n'
            'static const char *const lm32_names[LM32_COUNT] __attribute__((unused)) = {' + rows(names) + '\n};\n'
            '/* the layer\'s own (i386, linux/lx32_sysnr.h) number for each o32 number (less 4000); 0: not in the layer */\n'
            'static const short lm32_ids[LM32_COUNT] __attribute__((unused)) = {' + rows(ids) + '\n};\n')


def gen_header_arm():
    """linux/lr32_sysnr.h: the ARM EABI numbers by name, each one's name, and the layer's (i386) number for it"""
    i386 = {nm: n for nm, n, _ in I386_SYSCALLS}
    top = max(e[1] for e in ARM_SYSCALLS) + 1
    names, ids = ['0'] * top, ['0'] * top
    for e in ARM_SYSCALLS:
        names[e[1]] = f'"{e[0]}"'; ids[e[1]] = str(i386[e[2] if len(e) > 2 else e[0]])
    rows = lambda v: ''.join(('\n    ' if k % 12 == 0 else ' ') + x + ',' for k, x in enumerate(v))
    return ('/* generated by tools/elf2mac.py gen-header-arm from its ARM_SYSCALLS table - do not edit */\n#pragma once\n'
            'enum {' + ''.join(f'\n    LR32_{e[0]} = {e[1]},' for e in ARM_SYSCALLS) + f'\n    LR32_COUNT = {top}\n}};\n'
            'static const char *const lr32_names[LR32_COUNT] __attribute__((unused)) = {' + rows(names) + '\n};\n'
            '/* the layer\'s own (i386, linux/lx32_sysnr.h) number for each ARM number; 0: not in the layer */\n'
            'static const short lr32_ids[LR32_COUNT] __attribute__((unused)) = {' + rows(ids) + '\n};\n')


# ================================================================ the lift (x86-64 ELF -> C for arm64)
LX_BASE = 0x10000000000   # 1 TB: free on Apple silicon (tools/daisy64.py: 0x180000000-0xac0000000 and 64-448 GB are the system's)


class ElfImage:
    """an ELF program laid out the way pe2mac/lift_a64.py's Disc64 reads a PE: img (the image by address), base, size,
    entry (offset from base), secs, dirs. dirs are all empty: an ELF has no PE directories, so the PE-only discovery
    steps (exports, .pdata, PE relocations, SEH and C++ tables) find nothing and are skipped."""

    def __init__(self, path):
        data = open(path, 'rb').read()
        self.elf = e = Elf(data, path); self.path = path
        if e.cls != 64 or e.machine != 62: raise SystemExit(f'{path}: not an x86-64 ELF ({EM.get(e.machine, e.machine)}, {e.cls}-bit)')
        if e.interp: raise SystemExit(f'{path}: dynamically linked ({e.interp}); this slice lifts static programs (docs/LINUX.md D2)')
        loads = [p for p in e.phdrs if p['type'] == PT_LOAD]
        lo = min(p['vaddr'] for p in loads) & ~0xfff
        hi = (max(p['vaddr'] + p['memsz'] for p in loads) + 0xfff) & ~0xfff
        self.base, self.size, self.is64 = lo, hi - lo, True
        self.img = bytearray(self.size)
        for p in loads:
            r = p['vaddr'] - lo; self.img[r:r + p['filesz']] = data[p['offset']:p['offset'] + p['filesz']]
        self.entry = e.entry - lo
        ch = lambda f: (0x20000000 if f & 1 else 0) | (0x40000000 if f & 4 else 0) | (0x80000000 if f & 2 else 0)
        self.secs = [(f'load{k}', p['vaddr'] - lo, p['memsz'], p['filesz'], p['offset'], ch(p['flags'])) for k, p in enumerate(loads)]
        self.dirs = [(0, 0)] * 16
        # the code: executable sections when the file names them (a segment can also hold headers and read-only data),
        # else the executable segments
        xs = [(s['addr'] - lo, s['addr'] - lo + s['size']) for s in e.shdrs if s['flags'] & 4 and s['flags'] & 2 and s['type'] == 1]
        self.code = xs or [(p['vaddr'] - lo, p['vaddr'] - lo + p['memsz']) for p in loads if p['flags'] & 1]
        self.data = [(p['vaddr'] - lo, p['vaddr'] - lo + p['filesz']) for p in loads if not p['flags'] & 1]
        ph = next((p for p in e.phdrs if p['type'] == PT_PHDR), None)
        self.phdr = ph['vaddr'] - lo if ph else (e.phoff + loads[0]['vaddr'] - loads[0]['offset'] - lo if loads[0]['offset'] <= e.phoff else None)


# ================================================================ the build-time dynamic linker (D2)
# DAISY is the dynamic linker, at build time: the program and every library in its DT_NEEDED closure (found in the
# package folder) are laid out in one image, their relocations are applied here with symbols bound by name and
# version, and the result is lifted as one program. What ld.so does at run time and cannot be done here is left to
# the runtime as tables (linux/lx.h lx_link): IRELATIVE resolvers, DT_INIT/DT_INIT_ARRAY in dependency order, and the
# static TLS area (every module's block at a fixed offset from the thread pointer; __tls_get_addr is arithmetic).
DT_HASH, DT_SYMTAB, DT_INIT, DT_FINI, DT_INIT_ARRAY, DT_FINI_ARRAY, DT_INIT_ARRAYSZ, DT_FINI_ARRAYSZ = 4, 6, 12, 13, 25, 26, 27, 28
DT_PREINIT_ARRAY, DT_PREINIT_ARRAYSZ, DT_RELR, DT_RELRSZ = 32, 33, 36, 35
DT_VERSYM, DT_VERDEF, DT_VERDEFNUM = 0x6ffffff0, 0x6ffffffc, 0x6ffffffd
# what ld.so itself defines for the libraries; the runtime answers these (lx_rt.c stubs)
RUNTIME_SYMS = {'__tls_get_addr': 0}
LX_STUB_BASE = 0xfff00000000
LX_STUB_TLSDESC = 4    # linux/lx.h: after TLS_GET_ADDR, INIT_NEXT, IREL_DONE, HOST_RET (the arm64 runtime's)
LIBDIRS = ('lib/x86_64-linux-gnu', 'usr/lib/x86_64-linux-gnu', 'lib64', 'usr/lib64', 'lib', 'usr/lib', 'usr/local/lib')
GLIBC_SET = ('libc.so', 'libm.so', 'libpthread.so', 'libdl.so', 'librt.so', 'ld-linux', 'libstdc++.so', 'libgcc_s.so')
# a glibc set's userland libraries sit in fixed slots (name, MB), the same address in every program, so each one is
# lifted once and its compiled code reused (the lift cache, LIFT_CACHE): lifted code holds its guest addresses. The
# program and the package's own libraries go after the slots.
KIT_SLOTS = (('ld-linux-x86-64.so.2', 4), ('libc.so.6', 8), ('libm.so.6', 4), ('libgcc_s.so.1', 2), ('libstdc++.so.6', 8),
             ('libpthread.so.0', 2), ('libdl.so.2', 2), ('librt.so.1', 2), ('libresolv.so.2', 2), ('libutil.so.1', 2),
             ('libanl.so.1', 2), ('libmvec.so.1', 4), ('libnss_files.so.2', 2), ('libnss_dns.so.2', 2))
PROG_AT = LX_BASE + (64 << 20)
# the same glibc set for arm64 programs (Debian's aarch64 multiarch names), lifted by tools/a64lift
KIT_SLOTS_A64 = (('ld-linux-aarch64.so.1', 4), ('libc.so.6', 8), ('libm.so.6', 4), ('libgcc_s.so.1', 2), ('libstdc++.so.6', 8),
                 ('libpthread.so.0', 2), ('libdl.so.2', 2), ('librt.so.1', 2), ('libresolv.so.2', 2), ('libutil.so.1', 2),
                 ('libanl.so.1', 2), ('libnss_files.so.2', 2), ('libnss_dns.so.2', 2))
# what differs between the two machines the build-time linker serves: relocation numbers (by meaning), library folders,
# the kit's slots, the clang target the headers and bridge stubs are read and built for, and the TLS layout (x86-64:
# variant II, blocks below the thread pointer; arm64: variant I, a 16-byte TCB at the thread pointer and blocks above)
MACH = {
    'x86_64': dict(em=62, target='x86_64-linux-gnu', libdirs=LIBDIRS, slots=KIT_SLOTS, tls='II',
                   rel=dict(NONE=0, ABS64=1, COPY=5, GLOB_DAT=6, JUMP_SLOT=7, RELATIVE=8, DTPMOD=16, DTPOFF=17, TPOFF=18,
                            TLSDESC=36, IRELATIVE=37)),
    'arm64': dict(em=183, target='aarch64-linux-gnu', slots=KIT_SLOTS_A64, tls='I',
                  libdirs=('lib/aarch64-linux-gnu', 'usr/lib/aarch64-linux-gnu', 'lib64', 'usr/lib64', 'lib', 'usr/lib', 'usr/local/lib'),
                  rel=dict(NONE=0, ABS64=257, COPY=1024, GLOB_DAT=1025, JUMP_SLOT=1026, RELATIVE=1027, DTPMOD=1028, DTPOFF=1029,
                           TPOFF=1030, TLSDESC=1031, IRELATIVE=1032)),
}
KIT_SLOTS_RV64 = (('ld-linux-riscv64-lp64d.so.1', 4), ('libc.so.6', 8), ('libm.so.6', 4), ('libgcc_s.so.1', 2),
                  ('libstdc++.so.6', 8), ('libpthread.so.0', 2), ('libdl.so.2', 2), ('librt.so.1', 2), ('libresolv.so.2', 2),
                  ('libutil.so.1', 2), ('libanl.so.1', 2), ('libnss_files.so.2', 2), ('libnss_dns.so.2', 2))
KIT_SLOTS_PPC64 = (('ld64.so.2', 4), ('libc.so.6', 8), ('libm.so.6', 4), ('libgcc_s.so.1', 2), ('libstdc++.so.6', 8),
                   ('libpthread.so.0', 2), ('libdl.so.2', 2), ('librt.so.1', 2), ('libresolv.so.2', 2), ('libutil.so.1', 2),
                   ('libanl.so.1', 2), ('libnss_files.so.2', 2), ('libnss_dns.so.2', 2))
# riscv64 and ppc64le (tools/glift): glibc relocates them itself at run time (ld.so lifted with the rest); the
# relocation numbers are for reading a program's dynamic section, as for the others. TLS variant I on both.
# tcb: where the first TLS block starts past tp's TCB; tpbias: tp's distance past that point (ppc64's 0x7000); dtv:
# DTPREL's bias (the psABIs': riscv64 0x800, ppc64 0x8000)
MACH['riscv64'] = dict(em=243, target='riscv64-linux-gnu', slots=KIT_SLOTS_RV64, tls='I', tcb=0, tpbias=0, dtv=0x800,
                       libdirs=('lib/riscv64-linux-gnu', 'usr/lib/riscv64-linux-gnu', 'lib64', 'usr/lib64', 'lib', 'usr/lib', 'usr/local/lib'),
                       rel=dict(NONE=0, ABS64=2, COPY=4, GLOB_DAT=2, JUMP_SLOT=5, RELATIVE=3, DTPMOD=7, DTPOFF=9, TPOFF=11,
                                TLSDESC=12, IRELATIVE=58))
MACH['ppc64le'] = dict(em=21, target='powerpc64le-linux-gnu', slots=KIT_SLOTS_PPC64, tls='I', tcb=0, tpbias=0x7000, dtv=0x8000,
                       libdirs=('lib/powerpc64le-linux-gnu', 'usr/lib/powerpc64le-linux-gnu', 'lib64', 'usr/lib64', 'lib', 'usr/lib', 'usr/local/lib'),
                       rel=dict(NONE=0, ABS64=38, COPY=19, GLOB_DAT=20, JUMP_SLOT=21, RELATIVE=22, DTPMOD=68, DTPOFF=78, TPOFF=73,
                                TLSDESC=-1, IRELATIVE=248))
KIT_SLOTS_MIPS64 = (('ld.so.1', 4), ('libc.so.6', 8), ('libm.so.6', 4), ('libgcc_s.so.1', 2), ('libstdc++.so.6', 8),
                    ('libpthread.so.0', 2), ('libdl.so.2', 2), ('librt.so.1', 2), ('libresolv.so.2', 2), ('libutil.so.1', 2),
                    ('libanl.so.1', 2), ('libnss_files.so.2', 2), ('libnss_dns.so.2', 2))
# mips64el (n64, tools/glift/mips64.py): only glibc sets (ld.so relocates); TLS as POWER's (tp 0x7000 past the first
# block, DTPREL -0x8000); the relocation numbers are never read (Module.rela)
MACH['mips64el'] = dict(em=8, target='mips64el-linux-gnuabi64', slots=KIT_SLOTS_MIPS64, tls='I', tcb=0, tpbias=0x7000, dtv=0x8000,
                        libdirs=('lib/mips64el-linux-gnuabi64', 'usr/lib/mips64el-linux-gnuabi64', 'lib64', 'usr/lib64', 'lib', 'usr/lib', 'usr/local/lib'),
                        rel=dict(NONE=0, ABS64=-1, COPY=-2, GLOB_DAT=-3, JUMP_SLOT=-4, RELATIVE=-5, DTPMOD=-6, DTPOFF=-7, TPOFF=-8,
                                 TLSDESC=-9, IRELATIVE=-10))
MACH_OF = {v['em']: k for k, v in MACH.items()}
# libraries answered by the Mac's own (docs/LINUX.md 6): the program's calls go to a generated stub library of the same
# soname whose every function is `mov eax, LX_BRIDGE_NR + id; syscall; ret`; linux/lx_bridge.c calls the Mac
# function of that name with the SysV x86-64 arguments moved to the arm64 ones, by the classes read from the C headers
# the package was built against (in the kit). host: the Mac library's file names, looked for beside the program, in
# the FNA kit ($DAISY_FNALIBS/osx), then the usual folders; env: a variable naming the file directly.
LX_BRIDGE_NR = 0x4c580000
# The Mac libraries behind the bridges that are not the system's: SDL2 and MoltenVK, both universal (x86_64 and arm64),
# the same files DAISY.app ships in its Frameworks folder (app/build_app.sh). A build from a checkout (the test suites,
# an Intel build Mac) takes them from here instead: each release archive pinned by SHA-256, and the library inside it
# too, unpacked into DAISY's cache (DAISY_MAC_LIBS), where linux/lx_bridge.c looks after the app's own folders.
#   name: (url, archive SHA-256, kind, member, member SHA-256, file name, licence member)
MAC_LIBS = {
    'sdl2': ('https://github.com/libsdl-org/SDL/releases/download/release-2.32.10/SDL2-2.32.10.dmg',
             '4a7ac31640d70214e848f994be8a12849c0f97918a7e6c2e27a40036166d1a7f', 'dmg', 'SDL2.framework/Versions/A/SDL2',
             'bc96277325b2e1dc75a13cf70f5ddcf63005d29e93f54a8b7adc7f5c3c017b91', 'libSDL2-2.0.0.dylib', 'License.txt'),
    'vulkan': ('https://github.com/KhronosGroup/MoltenVK/releases/download/v1.4.2/MoltenVK-macos.tar',
               'f95765a6229cb7b915990a2890ce12ebe36a730b021545d3d52ae69ce4c4024e', 'tar', 'MoltenVK/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib',
               'aef00b13bcc808adf15b85bef9ae67393d92be7ed5dfe41cad16fa809e4a4c5f', 'libMoltenVK.dylib', 'MoltenVK/LICENSE'),
}
MAC_LIBS_DIR = os.environ.get('DAISY_MAC_LIBS') or os.path.expanduser('~/Library/Caches/DAISY/mac-libs')


def mac_libs(names, where=None, fetch=None):
    """the pinned Mac libraries named (MAC_LIBS keys), fetched and checked on first use: {name: path}. A file already
    there is used only when its SHA-256 is the pinned one"""
    import tarfile, tempfile, urllib.request
    where = where or MAC_LIBS_DIR; os.makedirs(where, exist_ok=True); out = {}
    for n in names:
        if n not in MAC_LIBS: continue
        url, ash, kind, member, msh, fn, lic = MAC_LIBS[n]
        dst = os.path.join(where, fn)
        if os.path.isfile(dst) and hashlib.sha256(open(dst, 'rb').read()).hexdigest() == msh: out[n] = dst; continue
        # inside DAISY.app (the kit at Contents/Resources/kit): the app's own copy in Contents/Frameworks, the same file
        # (checked by SHA-256) - nothing is fetched, no disk image is attached (the app's environment refuses that)
        app = os.path.join(os.path.dirname(os.path.dirname(H)), 'Frameworks', fn)
        if os.path.isfile(app) and hashlib.sha256(open(app, 'rb').read()).hexdigest() == msh: out[n] = app; continue
        if fetch: b = fetch(url)
        else:
            with urllib.request.urlopen(urllib.request.Request(url, headers={'User-Agent': 'DAISY'}), timeout=600) as r: b = r.read(256 << 20)
        if hashlib.sha256(b).hexdigest() != ash: raise SystemExit(f'elf2mac: {url} is not the pinned file (SHA-256 differs)')
        with tempfile.TemporaryDirectory(prefix='daisy-maclib-') as t:
            arc = os.path.join(t, os.path.basename(url)); open(arc, 'wb').write(b)
            if kind == 'tar':
                with tarfile.open(arc) as tf:
                    lib = tf.extractfile(member).read(); lt = tf.extractfile(lic).read()
            else:
                # a disk image: read by 7-Zip (DAISY.app's own 7zz, or one on PATH) without attaching it; else attached
                # read-only, unverified and never shown, at a folder of its own. Either way the library's SHA-256 decides
                lib = lt = None; why = []
                z7 = next((z for z in (os.path.join(os.path.dirname(os.path.dirname(H)), 'Resources', 'bin', '7zz'), shutil.which('7zz'), shutil.which('7z'))
                           if z and os.path.isfile(z)), None)
                if z7:
                    xo = os.path.join(t, 'x')
                    r = subprocess.run([z7, 'x', '-y', f'-o{xo}', arc], capture_output=True, text=True)
                    hits = [os.path.join(a_, f_) for a_, _, fs_ in os.walk(xo) for f_ in fs_]
                    lp = next((h_ for h_ in hits if h_.replace(os.sep, '/').endswith('/' + member)), None)
                    lc = next((h_ for h_ in hits if h_.replace(os.sep, '/').endswith('/' + lic)), None)
                    if lp: lib = open(lp, 'rb').read(); lt = open(lc, 'rb').read() if lc else b''
                    else: why.append(f'7-Zip: {(r.stderr or r.stdout).strip()[-200:] or "no " + member}')
                else: why.append('no 7-Zip')
                if lib is None:
                    mnt = os.path.join(t, 'mnt'); os.makedirs(mnt)
                    r = subprocess.run(['hdiutil', 'attach', '-nobrowse', '-readonly', '-noverify', '-noautoopen', '-mountpoint', mnt, arc], capture_output=True, text=True)
                    if r.returncode == 0:
                        try: lib = open(os.path.join(mnt, member), 'rb').read(); lt = open(os.path.join(mnt, lic), 'rb').read()
                        finally: subprocess.run(['hdiutil', 'detach', mnt, '-force'], capture_output=True)
                    else: why.append(f'hdiutil attach: {r.stderr.strip()[-200:]}')
                if lib is None:
                    raise SystemExit(f'elf2mac: {os.path.basename(url)} could not be read ({"; ".join(why)}): install 7-Zip (brew install sevenzip) '
                                     f'or name the library with DAISY_{n.upper()}')
        if hashlib.sha256(lib).hexdigest() != msh: raise SystemExit(f'elf2mac: {member} in {os.path.basename(url)} is not the pinned library')
        open(dst + '.tmp', 'wb').write(lib); os.chmod(dst + '.tmp', 0o755); os.replace(dst + '.tmp', dst)
        open(os.path.join(where, f'{n}-LICENSE.txt'), 'wb').write(lt)
        print(f'elf2mac: the Mac\'s {fn} ({os.path.basename(url)}) fetched and checked into {where}')
        out[n] = dst
    return out


def mac_libs_soft(names):
    """mac_libs for a conversion: a library that cannot be had here is said, never a stop - the program finds the Mac's
    library at run time where lx_bridge.c looks (beside it, the app's Frameworks, DAISY_SDL2...)"""
    try: return mac_libs(names)
    except SystemExit as ex:
        print(f'{ex} - the converted program looks for it at run time instead'); return {}


BRIDGES = {
    'libSDL2-2.0.so.0': dict(name='sdl2', headers=['usr/include/SDL2'], export=r'SDL_\w+', also=('libGL.so.1', 'libvulkan.so.1')),
    # OpenGL: Apple's OpenGL.framework (the context is the Mac's: SDL_GL_CreateContext makes it); glX/egl functions
    # other than their GetProcAddress have no Mac counterpart and are refused when called
    'libGL.so.1': dict(name='gl', headers=['usr/include/KHR/khrplatform.h', 'usr/include/X11/X.h', 'usr/include/X11/Xlib.h',
                                            'usr/include/X11/Xutil.h', 'usr/include/GL/gl.h', 'usr/include/GL/glext.h',
                                            'usr/include/GL/glx.h', 'usr/include/GL/glxext.h'], export=r'glX?\w+', decl='GLAPI|extern'),
    # glvnd's split of libGL (libOpenGL: the GL entry points; libGLX: the glX ones), which Flatpak runtimes' Mesa and
    # many recent programs link instead of libGL.so.1: the same Mac OpenGL
    'libOpenGL.so.0': dict(name='gl', headers=['usr/include/KHR/khrplatform.h', 'usr/include/GL/gl.h', 'usr/include/GL/glext.h'],
                           export=r'gl\w+', decl='GLAPI|extern'),
    'libGLX.so.0': dict(name='gl', headers=['usr/include/KHR/khrplatform.h', 'usr/include/X11/X.h', 'usr/include/X11/Xlib.h',
                                             'usr/include/X11/Xutil.h', 'usr/include/GL/gl.h', 'usr/include/GL/glx.h',
                                             'usr/include/GL/glxext.h'], export=r'glX\w+', decl='GLAPI|extern'),
    # X11: the layer's own Xlib on AppKit (linux/lx_x11.c, lx_x11mac.m). extra: functions only the layer hands out
    # (XImage's function pointers, which Xlib's macros call), with their argument classes
    'libX11.so.6': dict(name='x11', headers=['usr/include/X11/X.h', 'usr/include/X11/Xlib.h', 'usr/include/X11/Xutil.h',
                                              'usr/include/X11/extensions/XKBstr.h', 'usr/include/X11/XKBlib.h'], export=r'X\w+',
                        extra={'lx_XDestroyImage': 'ip', 'lx_XGetPixel': 'ppii', 'lx_XPutPixel': 'ippip', 'lx_XSubImage': 'ppiiuu', 'lx_XAddPixel': 'ipp'}),
    'libXext.so.6': dict(name='xext', headers=['usr/include/X11/X.h', 'usr/include/X11/Xlib.h', 'usr/include/X11/Xutil.h', 'usr/include/X11/extensions/XShm.h',
                                                'usr/include/X11/extensions/shape.h', 'usr/include/X11/extensions/Xext.h'],
                         export=r'XShm\w+|XShape\w+|XMissingExtension|XSetExtensionErrorHandler'),
    # extensions a program asks about and copes without: every function answers 0 (False, NULL), XIQueryVersion BadRequest
    'libXrender.so.1': dict(name='absent', headers=['usr/include/X11/X.h', 'usr/include/X11/Xlib.h', 'usr/include/X11/Xutil.h',
                                                      'usr/include/X11/extensions/render.h', 'usr/include/X11/extensions/Xrender.h'],
                            export=r'XRender\w+'),
    'libXi.so.6': dict(name='absent', headers=['usr/include/X11/X.h', 'usr/include/X11/Xlib.h', 'usr/include/X11/extensions/XInput.h',
                                                'usr/include/X11/extensions/XInput2.h'], export=r'XI\w+|X\w*Device\w*|XGetExtensionVersion'),
    # XCB: the same windows, events and pixels as the Xlib above, for programs that speak XCB directly
    'libxcb.so.1': dict(name='xcb', headers=['usr/include/xcb/xcb.h', 'usr/include/xcb/xproto.h'], export=r'xcb_\w+'),
    'libXrandr.so.2': dict(name='absent', headers=['usr/include/X11/X.h', 'usr/include/X11/Xlib.h', 'usr/include/X11/extensions/randr.h',
                                                    'usr/include/X11/extensions/Xrandr.h'],
                           export=r'XRR\w+'),
    'libEGL.so.1': dict(name='egl', headers=['usr/include/KHR/khrplatform.h', 'usr/include/EGL'], export=r'egl\w+', decl='EGLAPI|extern'),
    # Vulkan: MoltenVK (or a Vulkan loader) on Metal; with none on the Mac, VkResult functions answer
    # VK_ERROR_INITIALIZATION_FAILED and the GetProcAddr calls NULL, as a Linux box without a driver does
    'libvulkan.so.1': dict(name='vulkan', headers=['usr/include/vulkan/vk_platform.h', 'usr/include/vulkan/vulkan_core.h'],
                           export=r'vk\w+', decl='VKAPI_ATTR|extern'),
    # sound: the layer's own ALSA and PulseAudio (simple API) on AudioQueue (linux/lx_audio.c)
    'libasound.so.2': dict(name='alsa', headers=['usr/include/alsa'], export=r'snd_\w+'),
    'libpulse-simple.so.0': dict(name='pulse', headers=['usr/include/pulse/sample.h', 'usr/include/pulse/def.h', 'usr/include/pulse/simple.h'], export=r'pa_simple_\w+'),
    'libpulse.so.0': dict(name='pulse', headers=['usr/include/pulse/sample.h', 'usr/include/pulse/def.h', 'usr/include/pulse/error.h'], export=r'pa_\w+'),
}


def lib_sources(link, root=None, kit=None):
    """where each library of a link came from, for the build log: the package, the second folder (a Flatpak runtime, or
    the userland kit), a bridge to the Mac's own"""
    out = {}
    rr = os.path.realpath(root or link.root); kk = os.path.realpath(kit) if kit else None
    for m in link.mods[1:]:
        p = os.path.realpath(m.path)
        w = ('bridged to the Mac' if getattr(m, 'bridge', False) else 'absent on the Mac (answers 0)' if getattr(m, 'absent', False)
             else 'the package' if p.startswith(rr + os.sep)
             else 'DAISY\'s pinned Debian kit' if p.startswith(os.path.realpath(KIT_DIR)) or p.startswith(os.path.realpath(KIT_DIR_A64))
             else 'the Flatpak runtime' if kk and p.startswith(kk + os.sep) and os.path.exists(os.path.join(os.path.dirname(rr), 'metadata'))
             else 'the second library folder' if kk and p.startswith(kk + os.sep) else 'elsewhere')
        out.setdefault(w, []).append(m.name)
    return out


def eh_targets(e):
    """landing pads: where the unwinder resumes a function to run a cleanup or a catch. Only the exception tables
    (.eh_frame's FDEs and each one's LSDA call-site table) name them, so descent from calls never reaches them. Returns
    file addresses (before the module is placed)."""
    return eh_scan(e)[0]


def eh_scan(e):
    """(landing pads, functions): eh_targets' pads, and every FDE's [start, end) - each a whole function the compiler
    described, which the 32-bit route decodes linearly (its case blocks included). File addresses."""
    sec = e.section('.eh_frame')
    if not sec or not sec['size']: return [], []
    b, out, fdes = e.b, [], []
    absw = '<Q' if e.cls == 64 else '<I'              # DW_EH_PE_absptr is a pointer of the file's own width

    def uleb(o):
        v = s = 0
        while True:
            x = b[o]; o += 1; v |= (x & 0x7f) << s; s += 7
            if not x & 0x80: return v, o

    def sleb(o):
        v = s = 0
        while True:
            x = b[o]; o += 1; v |= (x & 0x7f) << s; s += 7
            if not x & 0x80: return (v - (1 << s) if x & 0x40 else v), o

    def ptr(o, enc, va):
        """a DW_EH_PE-encoded value at file offset o (va: its address, for pc-relative ones)"""
        if enc == 0xff: return None, o
        f = enc & 0x0f
        if f == 0x01: v, o2 = uleb(o)
        elif f == 0x09: v, o2 = sleb(o)
        else:
            fmt = {0x00: absw, 0x02: '<H', 0x03: '<I', 0x04: '<Q', 0x0a: '<h', 0x0b: '<i', 0x0c: '<q'}.get(f)
            if not fmt: raise ValueError(f'pointer encoding {enc:#x}')
            v = struct.unpack_from(fmt, b, o)[0]; o2 = o + struct.calcsize(fmt)
        if enc & 0x70 == 0x10: v += va
        return v & (2 ** 64 - 1 if e.cls == 64 else 2 ** 32 - 1), o2

    o0, end, va0, cies = sec['offset'], sec['offset'] + sec['size'], sec['addr'], {}
    o = o0
    try:
        while o + 4 <= end:
            ln = struct.unpack_from('<I', b, o)[0]
            if ln == 0: break
            if ln == 0xffffffff: return out, fdes    # 64-bit DWARF: not produced for x86 code
            body, nxt = o + 4, o + 4 + ln
            cid = struct.unpack_from('<I', b, body)[0]
            if cid == 0:                              # CIE: the augmentation says how FDEs encode pointers and LSDA
                p = body + 5
                q = b.index(b'\0', p); aug = b[p:q].decode('latin-1'); p = q + 1
                _, p = uleb(p); _, p = sleb(p); p = p + 1 if b[body + 4] == 1 else uleb(p)[1]
                fde_enc, lsda_enc = 0, 0xff
                if aug.startswith('z'):
                    _, p = uleb(p)
                    for ch in aug[1:]:
                        if ch == 'R': fde_enc = b[p]; p += 1
                        elif ch == 'L': lsda_enc = b[p]; p += 1
                        elif ch == 'P': pe_ = b[p]; _, p = ptr(p + 1, pe_ & 0x7f, va0 + p + 1 - o0)
                cies[o] = (aug, fde_enc, lsda_enc)
            else:                                     # FDE: the function, and its LSDA if the CIE says it has one
                cie = cies.get(body - cid)
                if cie:
                    p = body + 4
                    f0, p = ptr(p, cie[1], va0 + p - o0)
                    n0, _ = ptr(p, cie[1] & 0x0f, 0)
                    if f0 and n0: fdes.append((f0, f0 + n0))
                if cie and 'L' in cie[0]:
                    aug, fde_enc, lsda_enc = cie
                    p = body + 4
                    start, p = ptr(p, fde_enc, va0 + p - o0)
                    _, p = ptr(p, fde_enc & 0x0f, 0)
                    _, p = uleb(p)                    # augmentation data length
                    lsda, _ = ptr(p, lsda_enc, va0 + p - o0)
                    lo = e.off(lsda) if lsda else None
                    if lo is not None:
                        lsda_o = lo
                        lp_enc = b[lo]; lo += 1
                        lpstart = start
                        if lp_enc != 0xff: lpstart, lo = ptr(lo, lp_enc, lsda + lo - lsda_o)
                        tt_enc = b[lo]; lo += 1
                        if tt_enc != 0xff: _, lo = uleb(lo)
                        cs_enc = b[lo]; lo += 1
                        cs_len, lo = uleb(lo)
                        cs_end = lo + cs_len
                        while lo < cs_end:
                            _, lo = ptr(lo, cs_enc, 0); _, lo = ptr(lo, cs_enc, 0)
                            lp, lo = ptr(lo, cs_enc, 0); _, lo = uleb(lo)
                            if lp: out.append(lpstart + lp)
            o = nxt
    except (IndexError, ValueError, struct.error):
        pass                                          # a damaged table: the pads read so far are kept
    return out, fdes


# ---------------------------------------------------------------- bridges to the Mac's own libraries
# argument classes (linux/lx_bridge.c): p 64-bit or pointer, i/u 32-bit signed/unsigned, B/b 8-bit, H/h 16-bit (each
# extended: SysV leaves the upper bits of a narrow argument undefined, Apple's arm64 ABI wants them extended), f float,
# d double, c a callback (a guest function pointer, given to the Mac library as a host trampoline); v void (returns)
C_TYPES = {'Uint8': 'b', 'Sint8': 'B', 'char': 'B', 'signed char': 'B', 'unsigned char': 'b', 'Uint16': 'h', 'Sint16': 'H',
           'short': 'H', 'unsigned short': 'h', 'Uint32': 'u', 'unsigned int': 'u', 'unsigned': 'u', 'Sint32': 'i', 'int': 'i',
           'Uint64': 'p', 'Sint64': 'p', 'size_t': 'p', 'long': 'p', 'unsigned long': 'p', 'long long': 'p',
           'unsigned long long': 'p', 'intptr_t': 'p', 'uintptr_t': 'p', 'ptrdiff_t': 'p', 'float': 'f', 'double': 'd',
           'void': 'v', 'wchar_t': 'i', 'uint8_t': 'b', 'int8_t': 'B', 'uint16_t': 'h', 'int16_t': 'H', 'uint32_t': 'u',
           'int32_t': 'i', 'uint64_t': 'p', 'int64_t': 'p', 'long int': 'p', 'signed long int': 'p', 'unsigned long int': 'p',
           'long long int': 'p', 'signed long long int': 'p', 'unsigned long long int': 'p', 'signed int': 'i', 'short int': 'H',
           'unsigned short int': 'h', 'bool': 'b', '_Bool': 'b',
           'ssize_t': 'p', 'off_t': 'p', 'time_t': 'p', 'pid_t': 'i', 'uid_t': 'u', 'gid_t': 'u', 'mode_t': 'u',
           'Bool': 'i', 'Status': 'i'}   # (Xlib.h #defines these two, and preprocessor lines are not read)


def struct_layouts(paths, names, mach='x86_64'):
    """{struct name: (size, has floating-point member)} from clang's own record layouts, read against the program's
    Linux headers (x86-64 Linux target): how a structure passed by value travels depends on both"""
    import tempfile
    if not names: return {}
    hdr = []; inc = []
    for p in paths:
        d = p if os.path.isdir(p) else os.path.dirname(p)
        inc += ['-I', d]
        k = d.find('/usr/include')
        if k >= 0: inc += ['-I', d[:k] + '/usr/include', '-I', d[:k] + '/usr/include/' + MACH[mach]['target']]
        if os.path.isdir(p):
            main = [f for f in ('SDL.h', os.path.basename(p) + '.h') if os.path.isfile(os.path.join(p, f))]
            hdr += [os.path.join(p, main[0])] if main else [os.path.join(p, f) for f in sorted(os.listdir(p)) if f.endswith('.h')]
        else: hdr.append(p)
    out = {}
    with tempfile.TemporaryDirectory() as t:
        pr = os.path.join(t, 'probe.c')
        body = ''.join(f'#include "{h}"\n' for h in hdr)
        body += ''.join(f'struct __daisy_{n} {{ {n} v; }};\nint __daisy_sz_{n} = sizeof(struct __daisy_{n});\n' for n in sorted(names))
        open(pr, 'w').write(body)
        r = subprocess.run(['clang', '-target', MACH[mach]['target'], '-fsyntax-only', '-ferror-limit=0', '-w', '-D_REENTRANT',
                            '-Xclang', '-fdump-record-layouts-complete'] + inc + [pr], capture_output=True, text=True)
        cur = None; flt = False; leaves = []; offs = []
        FSZ = {'float': 4, 'double': 8, 'long double': 16}
        for ln in r.stdout.splitlines():
            m = re.search(r'\|\s*struct __daisy_(\w+)\s*$', ln)
            if m: cur, flt, leaves, offs = m.group(1), False, [], []; continue
            if cur is None: continue
            f = re.search(r'\|\s+(?:const\s+)?([\w ]+?)(\[(\d+)\])?\s+\w+\s*$', ln)
            if f:
                if f.group(1) in ('float', 'double', 'long double'): flt = True
                leaves += [f.group(1)] * int(f.group(3) or 1)
                # with its byte offset (the complete dump gives every member's offset from the outer record): the
                # SysV classes are per eightbyte, and what is in each one decides it
                o = re.match(r'^\s*(\d+)(:\d+-\d+)?\s*\|', ln)
                if o:
                    t_ = f.group(1); n_ = int(f.group(3) or 1); es = FSZ.get(t_, 0)
                    for k in range(n_): offs.append((int(o.group(1)) + k * es, t_, bool(o.group(2))))
            sz = re.search(r'\[sizeof=(\d+), align=(\d+)', ln) or re.search(r'\[sizeof=(\d+)', ln)
            if sz and ln.strip().startswith('|'):
                al = int(sz.group(2)) if sz.lastindex and sz.lastindex >= 2 else 8
                out[cur] = (int(sz.group(1)), flt, leaves[1:], al, offs[1:]); cur = None   # [0] is the wrapper's member
    return out


def sysv_classes(size, offs):
    """the SysV x86-64 classes of a structure up to 16 bytes, one letter per eightbyte: i (INTEGER: any non-float
    member in it) or s (SSE: only float/double); None when it is passed in memory (a long double member, or a float or
    double that is not at its natural alignment). offs: (offset, type, bitfield) of every member, nested ones flattened
    (struct_layouts); a nested record's own line is skipped (its members follow)"""
    n = (size + 7) // 8
    cls = [None] * n
    for o, t, bf in offs:
        if t.startswith(('struct', 'union')) and not bf: continue
        if t == 'long double': return None
        if t in ('float', 'double'):
            if o % (4 if t == 'float' else 8): return None
            if o // 8 < n and cls[o // 8] != 'i': cls[o // 8] = 's'
        elif o // 8 < n: cls[o // 8] = 'i'
    return ''.join(c or 'i' for c in cls)


def hfa(leaves):
    """AAPCS64's homogeneous floating-point aggregate: 1 to 4 members, all float or all double: 'f' or 'd', else None.
    leaves: the member types in layout order (struct_layouts; a nested record's own line is skipped by its type name)"""
    fl = [t for t in leaves if t in ('float', 'double', 'long double')]
    if not fl or len(fl) != len([t for t in leaves if not t.startswith(('struct', 'union'))]): return None
    if len(set(fl)) != 1 or len(fl) > 4 or fl[0] == 'long double': return None
    return 'f' if fl[0] == 'float' else 'd'


def c_api(paths, export, decl='extern', mach='x86_64'):
    """{name: (signature, why)} for every function the headers declare (paths: header files or folders of them) whose
    name matches export: signature is the return class then one class per argument; why says what the bridge cannot
    carry ('' when it can). Headers are read as data: comments and preprocessor lines dropped (both sides of an #if
    stay, so prototypes behind GL_GLEXT_PROTOTYPES count), typedefs collected (aliases, enums are int, Vulkan handles
    and pointer types are 64-bit, function pointer types are callbacks with their own return class, structures by
    value are refused), then each prototype: `[decl] type name(params) [ATTRIBUTE(...)];` (decl: extern, GLAPI,
    VKAPI_ATTR; ALSA writes none). A printf-like variadic (a format string, then ...) becomes F. (the layer formats it
    with the program's own vsnprintf); scanf-like ones and va_list are refused."""
    text = ''
    for p in paths:
        fs = [os.path.join(p, f) for f in sorted(os.listdir(p)) if f.endswith('.h')] if os.path.isdir(p) else [p]
        for f in fs: text += open(f, encoding='latin-1').read() + '\n'
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S); text = re.sub(r'//[^\n]*', ' ', text)
    text = re.sub(r'\\\n', ' ', text)
    text = re.sub(r'^\s*#[^\n]*', ' ', text, flags=re.M)
    # annotation macros: an all-capitals word followed by its arguments, or one that names a calling convention,
    # linkage or format (SDLCALL, DECLSPEC, GLAPIENTRY, VKAPI_CALL, SDL_PRINTF_FORMAT_STRING); a type spelled in
    # capitals (SDL_GUID, SDL_TLSID) stays
    strip = lambda s: re.sub(r'\b[A-Z][A-Z0-9_]{3,}\s*\([^()]*\)|\b[A-Z0-9_]*(?:CALL|DECLSPEC|APIENTRY|API|ATTR|PTR|FORMAT_STRING|DEPRECATED|INLINE|MALLOC|GCC_\w+)\b|\b_X[A-Z_]+\b', ' ', s)
    cbs = {n: r for r, n in re.findall(r'typedef\s+([^;{}()]*?)\(\s*(?:[A-Z_]+\s*)?\*\s*(\w+)\s*\)\s*\(', text)}
    enums = set(re.findall(r'typedef\s+enum\s*\w*\s*\{[^}]*\}\s*(\w+)\s*;', text))
    handles = set(re.findall(r'VK_DEFINE(?:_NON_DISPATCHABLE)?_HANDLE\s*\(\s*(\w+)\s*\)', text))
    structs = set(re.findall(r'typedef\s+(?:struct|union)\s*\w*\s*\{(?:[^{}]|\{(?:[^{}]|\{[^{}]*\})*\})*\}\s*(\w+)\s*;', text))
    # pointer typedefs written after a structure's body or in a list: } *GC;  } XkbDescRec, *XkbDescPtr;  *XOC, *XFontSet;
    for decl in re.findall(r'\}([^;{}()]*);', text) + re.findall(r'typedef\s+[^;{}()]*;', text):
        for n in re.findall(r'\*\s*(\w+)', decl): handles.add(n)
    alias = {}
    layouts = struct_layouts(paths, {n for n in structs if re.fullmatch(r'\w+', n)}, mach) if structs else {}
    for t, n in re.findall(r'typedef\s+([\w\s]+?\**)\s*(?<=[\s*])(\w+)\s*;', text):
        alias.setdefault(n, t.strip())   # the first: X.h's client branch (XID is unsigned long) comes before the server's

    def cls(t):
        t = strip(t); t = re.sub(r'\b(const|volatile|extern|static|inline|restrict|__restrict)\b', ' ', t)
        if '*' in t or '[' in t: return 'p', ''
        kw = lambda x: ' '.join(re.sub(r'\b(struct|enum|union)\s+', ' ', x).split())   # whole words: GLenum stays GLenum
        t = kw(t)
        for _ in range(8):
            if t == 'long double':
                # arm64: binary128 in a q register; x86-64: x87 80-bit in memory. riscv64 passes binary128 in a pair of
                # integer registers and ppc64le IBM double-double or binary128 by how glibc was built: not carried there
                if mach in ('riscv64', 'ppc64le'): return None, 'long double'
                return 'L', ''
            if mach in ('arm64', 'riscv64', 'ppc64le') and t == 'char': return 'b', ''   # char is unsigned on these
            if t in C_TYPES: return C_TYPES[t], ''
            if t in handles: return 'p', ''
            # xcb's small structures by value: a cookie is one 32-bit sequence number; an iterator {data, rem, index}
            # is 16 bytes, two registers in both ABIs (Q: as a result rax:rdx -> x0:x1, as an argument two words)
            if t.endswith('_cookie_t'): return 'u', ''
            if t.endswith('_iterator_t'): return 'Q', ''
            if t in cbs:
                r, _ = cls(cbs[t]) if cbs[t].strip() != t else ('p', '')
                return ('C' if r in ('f', 'd') else 'c'), ''
            if t in enums: return 'i', ''
            if t in structs:
                # a structure of integers up to 16 bytes travels in one or two integer registers on both sides (x86-64
                # Linux and the Mac); larger ones and ones holding floats are classified differently by the two ABIs
                sz, fl, leaves, al, offs = layouts.get(t, (0, True, [], 8, []))
                if not sz: return None, f'{t} by value (its layout was not read)'
                if mach == 'riscv64':
                    # LP64D (the RISC-V psABI): a structure of one or two floating-point members, all float or all double,
                    # is flattened into fa registers (w/W + count); one of a float and an integer member would ride in an fa
                    # and an a register (not carried); any other up to 16 bytes in one or two a registers; over 16 bytes by
                    # reference (as a result the caller's buffer, its pointer the first argument: X)
                    h = hfa(leaves); es = 4 if h == 'f' else 8
                    n_ = sz // es if h else 0
                    if h and n_ in (1, 2) and sz == n_ * es: return ('w' if h == 'f' else 'W') + str(n_), ''
                    # three or four floats: riscv64 passes their bytes in two a registers, the Mac (an aggregate of
                    # floats) in float registers: E<size>:ii:f<n>; carries the bytes across
                    if h == 'f' and n_ in (3, 4) and sz == n_ * 4: return f'E{sz}:ii:f{n_};', ''
                    if h == 'd' and n_ in (3, 4) and sz == n_ * 8:
                        return None, f'{t} by value (three or four doubles: riscv64 by reference, the Mac in registers)'
                    if sz > 16: return f'X{sz};', ''
                    plain = [x for x in leaves if not x.startswith(('struct', 'union'))]
                    if fl and len(plain) == 2 and sum(x in ('float', 'double') for x in plain) == 1:
                        return None, f'{t} by value (riscv64 passes its float and integer members in an fa and an a register)'
                    return ('p' if sz <= 8 else 'Q'), ''
                if mach == 'ppc64le':
                    # ELFv2: a homogeneous floating-point aggregate rides in consecutive FPRs, one member each (up to 8; the
                    # Mac's ABIs carry 4, so more are refused); any other structure up to 16 bytes in one or two GPRs; over 16
                    # bytes its bytes in GPRs and the parameter save area as an argument (refused) and, as a result, the
                    # caller's buffer, its pointer in r3 (X)
                    h = hfa(leaves); es = 4 if h == 'f' else 8
                    n_ = sz // es if h else 0
                    if h and 1 <= n_ <= 4 and sz == n_ * es: return ('w' if h == 'f' else 'W') + str(n_), ''
                    plain = [x for x in leaves if not x.startswith(('struct', 'union'))]
                    if 4 < len(plain) <= 8 and len(set(plain)) == 1 and plain[0] in ('float', 'double'):
                        return None, f'{t} by value (a floating-point aggregate of {len(plain)} members: POWER passes it in FPRs)'
                    if sz > 16: return f'X{sz};', ''
                    return ('p' if sz <= 8 else 'Q'), ''
                if mach == 'arm64':
                    # AAPCS64 on both sides: a floating-point aggregate of 1-4 members rides in v registers (w/W + count),
                    # a composite over 16 bytes goes by reference (as an argument a pointer to a copy; as a result the
                    # caller's buffer in x8: X), up to 16 bytes of integers in one or two x registers
                    h = hfa(leaves)
                    # the member count is the size over the member's size: counting leaves counted a nested record's own
                    # line (struct {struct {float x, y;} p; float z;} read as 4 members) and each member of a union
                    n_ = sz // (4 if h == 'f' else 8) if h else 0
                    if h and 1 <= n_ <= 4 and sz == n_ * (4 if h == 'f' else 8): return ('w' if h == 'f' else 'W') + str(n_), ''
                    if sz > 16: return f'X{sz};', ''
                    # mixed float and integer members, up to 16 bytes: not an aggregate of floats, so both AAPCS64s pass
                    # its bytes in one or two x registers (and return them in x0:x1)
                    if fl: return ('p' if sz <= 8 else 'Q'), ''
                if mach == 'x86_64' and (fl or sz > 16):
                    # SysV on the Linux side: up to 16 bytes, each eightbyte in a general or an SSE register by what it
                    # holds (E<size>:<classes>:<host aggregate>;); over 16 bytes, or with a long double, in memory
                    # (M<size>,<align>;: by value on the stack as an argument, through a hidden pointer as a result).
                    # The host aggregate (f<n>/d<n>) is how the Mac's arm64 ABI passes it: n floats/doubles in v registers
                    c_ = sysv_classes(sz, offs) if sz <= 16 else None
                    if c_ is None: return f'M{sz},{al};', ''
                    h = hfa(leaves); n_ = sz // (4 if h == 'f' else 8) if h else 0
                    ht = f'{h}{n_}' if h and 1 <= n_ <= 4 and sz == n_ * (4 if h == 'f' else 8) else ''
                    return f'E{sz}:{c_}:{ht};', ''
                if fl: return None, f'{t} by value (floating-point members)'
                if sz <= 8: return 'p', ''
                if sz <= 16: return 'Q', ''
                return None, f'{t} by value ({sz} bytes)'
            if t in alias:
                a = alias[t]
                if '*' in a: return 'p', ''
                t = kw(a); continue
            break
        return None, f'type {t}'

    out = {}
    pat = r'(?:^|[;}])\s*(?:(?:' + decl + r')\s+)?([^;{}()#=]*?)\b(' + export + r')\s*\(([^;{}]*?)\)\s*(?:[A-Z_]+(?:\s*\([^()]*\))?\s*)*;'
    for m in re.finditer(pat, text, re.S | re.M):
        ret, name, params = m.group(1), m.group(2), m.group(3)
        if re.search(r'\b(typedef|return|static)\b', ret) or name in out: continue
        r, why = cls(ret)
        sig, whys = [r or '?'], [why] if why else []
        ps, depth_, cur = [], 0, ''
        for ch in params:                      # commas inside a function pointer's own parameters do not split
            if ch == ',' and not depth_: ps.append(cur.strip()); cur = ''; continue
            depth_ += ch == '('; depth_ -= ch == ')'; cur += ch
        ps = ps + [cur.strip()] if params.strip() not in ('', 'void') else []
        for k, p in enumerate(ps):
            if p == '...':
                # printf-like: the argument before is the format (SDL_PRINTF_FORMAT_STRING, or a char pointer named so)
                if k and sig[-1] == 'p' and 'SCANF' not in params and re.search(r'char\s*\*\s*\w*(fmt|format)\w*\s*$', ps[k - 1]):
                    sig[-1] = 'F'; sig.append('.')
                else: whys.append('variadic')
                continue
            p = strip(p).strip()
            if '(' in p: sig.append('c'); continue               # a function pointer written out in place
            t = p if re.search(r'[\*\]]\s*$', p) or len(p.split()) == 1 or p in C_TYPES else re.sub(r'\s*\w+\s*(\[[^\]]*\])?$', lambda q: '*' if q.group(1) else '', p)
            c, why = cls(t)
            if why: whys.append(why)
            if mach == 'ppc64le' and c and c.startswith('X'):
                whys.append(f'a structure of {c[1:-1]} bytes by value (POWER passes its bytes, the Mac a pointer)')
            sig.append('pp' if c == 'Q' else 'p' if c and c.startswith('X') else c or '?')
        if 'va_list' in params: whys.append('va_list')
        # integers past the eighth go on the Mac's stack, packed at their natural size (lx_bridge.c); floats past v7 not
        nv = sum(int(c[1]) if len(c) == 2 else 1 for c in sig[1:] if c[0] in 'fdLwW')
        if nv > 8: whys.append('more than 8 floating-point arguments')
        if sum(1 for c in sig[1:] if c[0] not in 'fdLwW.') > 16: whys.append('more than 16 integer arguments')
        out[name] = (''.join(sig), '; '.join(dict.fromkeys(whys)))
    return out


# Bridged functions that mean exactly what a C library function means: the call goes to the program's own (lifted)
# libc function, registers and stack as they are, so variadic and va_list forms are carried (they were refused)
LIBC_SAME = {'SDL_sscanf': 'sscanf', 'SDL_vsscanf': 'vsscanf', 'SDL_snprintf': 'snprintf', 'SDL_vsnprintf': 'vsnprintf',
             'SDL_asprintf': 'asprintf', 'SDL_vasprintf': 'vasprintf', 'SDL_strtol': 'strtol', 'SDL_strtoul': 'strtoul',
             'SDL_strtoll': 'strtoll', 'SDL_strtoull': 'strtoull', 'SDL_strtod': 'strtod', 'SDL_atoi': 'atoi', 'SDL_atof': 'atof',
             'SDL_qsort': 'qsort', 'SDL_bsearch': 'bsearch', 'SDL_setenv': 'setenv', 'SDL_getenv': 'getenv'}


# Libraries the Mac has nothing under: Wayland (no compositor; DAISY's display is X11 on AppKit, linux/lx_x11.c) and
# the Linux kernel's GPU interfaces (GBM, DRM: Mesa's, never a program's own business on the Mac). A program that links
# them gets a library of the same name whose every function answers 0 (wl_display_connect: NULL, no display) and whose
# data symbols are zero; GTK, SDL, Qt and the rest then take X11. A program that only speaks Wayland finds no display
# and says so itself.
ABSENT_LIBS = {'libwayland-client.so.0': 'Wayland (no compositor on the Mac: the program is given X11 instead)',
               'libwayland-cursor.so.0': 'Wayland cursors', 'libwayland-egl.so.1': 'Wayland EGL windows',
               'libwayland-server.so.0': 'a Wayland compositor', 'libgbm.so.1': 'GBM (Mesa\'s kernel buffers)',
               'libdrm.so.2': 'DRM (the Linux kernel\'s GPU interface)',
               # X extensions the X11 layer does not offer: a toolkit asks and is told they are not there (GTK 3 and
               # cairo then take Xlib's core requests): XFixes, Xcursor (core cursors instead), Damage, Composite,
               # Xinerama (one screen), xcb's RENDER and MIT-SHM, and X session management
               'libXfixes.so.3': 'XFixes', 'libXcursor.so.1': 'Xcursor (core cursors instead)', 'libXdamage.so.1': 'Damage',
               'libXcomposite.so.1': 'Composite', 'libXinerama.so.1': 'Xinerama (one screen)', 'libxcb-render.so.0': 'xcb RENDER',
               'libxcb-shm.so.0': 'xcb MIT-SHM', 'libX11-xcb.so.1': 'Xlib-xcb', 'libSM.so.6': 'X session management',
               'libICE.so.6': 'X inter-client exchange', 'libXss.so.1': 'the screen saver extension', 'libXtst.so.6': 'XTest',
               # XCB's protocol extensions Qt's xcb platform plugin asks for (docs/LINUX.md 5c): none is offered, so each
               # is a stand-in and the X11 layer's xcb_get_extension_data says "not present"; Qt then takes core requests
               # (the core keyboard map instead of XKB, core input instead of XInput2, one screen, no SHM). The XCB
               # helpers (icccm, image, keysyms, util, render-util, cursor) send core requests only and are lifted
               'libxcb-randr.so.0': 'xcb RandR (one screen)', 'libxcb-shape.so.0': 'xcb SHAPE', 'libxcb-sync.so.1': 'xcb SYNC',
               'libxcb-xfixes.so.0': 'xcb XFixes', 'libxcb-xinerama.so.0': 'xcb Xinerama', 'libxcb-xinput.so.0': 'xcb XInput (core input instead)',
               'libxcb-xkb.so.1': 'xcb XKB (the core keyboard map instead)', 'libxcb-glx.so.0': 'xcb GLX',
               'libxkbcommon-x11.so.0': "xkbcommon's XKB-extension keymaps (Qt builds its keymap from the core map)"}
# what an unversioned import of an absent library is called (its functions and data): the stand-in answers these
ABSENT_PREFIX = {'libXfixes.so.3': ('XFixes',), 'libXcursor.so.1': ('Xcursor',), 'libXdamage.so.1': ('XDamage',),
                 'libXcomposite.so.1': ('XComposite',), 'libXinerama.so.1': ('Xinerama',), 'libxcb-render.so.0': ('xcb_render',),
                 'libxcb-shm.so.0': ('xcb_shm',), 'libX11-xcb.so.1': ('XGetXCBConnection', 'XSetEventQueueOwner'),
                 'libSM.so.6': ('Smc', 'Sms'), 'libICE.so.6': ('Ice', '_Ice'), 'libXss.so.1': ('XScreenSaver',), 'libXtst.so.6': ('XTest',),
                 'libxcb-randr.so.0': ('xcb_randr',), 'libxcb-shape.so.0': ('xcb_shape',), 'libxcb-sync.so.1': ('xcb_sync',),
                 'libxcb-xfixes.so.0': ('xcb_xfixes',), 'libxcb-xinerama.so.0': ('xcb_xinerama',), 'libxcb-xinput.so.0': ('xcb_input',),
                 'libxcb-xkb.so.1': ('xcb_xkb',), 'libxcb-glx.so.0': ('xcb_glx',), 'libxkbcommon-x11.so.0': ('xkb_x11',)}
# names a bridged library's users import that its headers do not declare: Xlib's internals and XSync (which GTK 3 and
# cairo reach for) answer 0 here, as the absent libraries do: functions that return 0, data that is zero
BRIDGE_ZERO = {
    'libX11.so.6': (('_XReply', '_XRead', '_XRead32', '_XReadPad', '_XEatData', '_XEatDataWords', '_XGetRequest', '_XSend',
                     '_XData32', '_XDeqAsyncHandler', '_XGetAsyncReply', '_XSetLastRequestRead', '_XReadEvents',
                     'XESetCloseDisplay', 'XESetEventToWire', 'XESetWireToEvent', 'XSynchronize', '_XFlush', '_XEventsQueued'),
                    ('_XLockMutex_fn', '_XUnlockMutex_fn', '_Xglobal_lock')),
    'libXext.so.6': (('XSyncQueryExtension', 'XSyncInitialize', 'XSyncCreateCounter', 'XSyncDestroyCounter', 'XSyncSetCounter',
                      'XSyncIntToValue', 'XSyncIntsToValue', 'XSyncValueHigh32', 'XSyncValueLow32', 'XextAddDisplay',
                      'XextCreateExtension', 'XextFindDisplay', 'XextRemoveDisplay', 'XextDestroyExtension'), ()),
    'libxcb.so.1': (('xcb_send_request', 'xcb_send_request_with_fds', 'xcb_wait_for_reply', 'xcb_poll_for_reply',
                     'xcb_get_reply_fds', 'xcb_get_maximum_request_length'), ('xcb_big_requests_id',)),
}


_ASM_SYM = re.compile(r'[A-Za-z_][A-Za-z0-9_.$]{0,255}')
_ASM_VER = re.compile(r'[A-Za-z_][A-Za-z0-9_.]{0,127}')


def asm_safe(want, what):
    """want without the names that cannot go into an assembler file or a version script as they are: they come from
    the program's own symbol tables (bytes it chose), and a name holding a newline would be an assembler directive
    (.incbin of any file on this Mac into the library that ships in the app). A dropped name stays an unresolved
    reference, which the loader reports by name"""
    out, drop = {}, []
    for nm, v in want.items():
        ver = v[0] if isinstance(v, tuple) else v
        if _ASM_SYM.fullmatch(nm) and (not ver or _ASM_VER.fullmatch(ver)): out[nm] = v
        else: drop.append(nm)
    if drop: print(f'elf2mac: {what}: {len(drop)} symbol names the program asks for are not plain names and are left out: '
                   + ', '.join(repr(x)[:60] for x in drop[:5]))
    return out



# ---------------------------------------------------------------- stub libraries (bridges, absent stand-ins)
# Written here directly, for every machine: a user's Mac has no ld.lld (DAISY.app ships none) and Apple's clang has no
# riscv64 or ppc64le target. A minimal ELF shared object ld.so loads like any other (SysV hash, dynamic symbols with
# symbol versions, no TOC: each stub touches only its own registers); on x86-64 and arm64 a forwarding stub jumps to
# another library's function through a GOT slot, the only relocation (GLOB_DAT).
def _elf_hash(name):
    h = 0
    for ch in name.encode():
        h = ((h << 4) + ch) & 0xffffffff; g = h & 0xf0000000
        if g: h ^= g >> 24
        h &= ~g & 0xffffffff
    return h


def stub_code(mach, kind, nr=0):
    """the machine words of one stub: kind 'bridge' (a system call the layer answers, LX_BRIDGE_NR + id in nr) or
    'zero' (answers 0)"""
    W = lambda *ws: b''.join(struct.pack('<I', w) for w in ws)
    if mach == 'riscv64':
        if kind == 'zero': return W(0x00000513, 0x00008067)                        # li a0, 0; ret
        # mv t0, a7 (a7 is the eighth integer argument; the bridge reads it from t0); a7 = nr; ecall; ret
        hi = ((nr + 0x800) >> 12) & 0xfffff; lo = (nr - (hi << 12)) & 0xfff
        return W((17 << 15) | (5 << 7) | 0x13, (hi << 12) | (17 << 7) | 0x37, (lo << 20) | (17 << 15) | (17 << 7) | 0x1b,
                 0x00000073, 0x00008067)
    if mach == 'ppc64le':
        if kind == 'zero': return W(0x38600000, 0x4e800020)                        # li r3, 0; blr
        # r0 = nr (lis; ori: r0 is the system call number and no argument); sc; blr
        return W((15 << 26) | ((nr >> 16) & 0xffff), (24 << 26) | (nr & 0xffff), 0x44000002, 0x4e800020)
    if mach == 'x86_64':
        if kind == 'zero': return b'\x31\xc0\xc3'                                  # xor eax, eax; ret
        return b'\xb8' + struct.pack('<I', nr) + b'\x0f\x05\xc3'                    # mov eax, nr; syscall; ret
    if mach == 'arm64':
        if kind == 'zero': return W(0xd2800000, 0xd65f03c0)                        # mov x0, #0; ret
        # x16 = x8 (the indirect result register, which the bridge reads from x16; x16 is the call's own scratch),
        # x8 = nr (movz/movk), svc #0, ret: linux/la_rt.c la_svc hands it to la_bridge
        return W(0xaa0803f0, 0xd2a00000 | (((nr >> 16) & 0xffff) << 5) | 8, 0xf2800000 | ((nr & 0xffff) << 5) | 8, 0xd4000001, 0xd65f03c0)
    raise SystemExit(f'elf2mac: no stub code for {mach}')


def elf_so(mach, soname, funcs, objs, versions=None, catchall='LX_BRIDGE', forwards=()):
    """a shared object, written directly (no assembler or linker on the Mac that builds it): funcs [(name, code)],
    objs [(name, size)] of zero bytes, versions {name: version} (each name in its version node, the rest in catchall),
    forwards [(name, target)] (x86-64 and arm64): a function that jumps to another library's target through a GOT
    slot ld.so fills (GLOB_DAT). Returns its bytes."""
    em, flags = {'riscv64': (243, 5), 'ppc64le': (21, 2), 'x86_64': (62, 0), 'arm64': (183, 0)}[mach]   # RVC + double; ELFv2
    fwd = list(forwards)
    if fwd and mach not in ('x86_64', 'arm64'): raise SystemExit('elf2mac: forwarding stubs are written for x86-64 and arm64 only')
    fsize = 6 if mach == 'x86_64' else 12               # jmp *slot(%rip) | adrp x16; ldr x16, [x16, #lo]; br x16
    funcs = list(funcs) + [(n, b'\0' * fsize) for n, _ in fwd]
    dynstr = bytearray(b'\0'); stroff = {}
    def st(x):
        if x not in stroff: stroff[x] = len(dynstr); dynstr.extend(x.encode() + b'\0')
        return stroff[x]
    st(soname)
    syms = [(n, 'f', c) for n, c in funcs] + [(n, 'o', sz) for n, sz in objs] + [(t_, 'u', 0) for _, t_ in fwd]
    for n, _, _ in syms: st(n)
    vnames = []
    if versions is not None:
        vnames = sorted({v for v in versions.values() if v}) + [catchall]
        for v in vnames: st(v)
    nsym = len(syms) + 1
    al = lambda x, a: (x + a - 1) // a * a
    off = 64 + 3 * 56
    o_hash = al(off, 8); nb = max(1, nsym); off = o_hash + 4 * (2 + nb + nsym)
    o_sym = al(off, 8); off = o_sym + 24 * nsym
    o_str = off; off += len(dynstr)
    o_ver = al(off, 2); off = o_ver + 2 * nsym
    o_vd = al(off, 8); off = o_vd + (28 * (1 + len(vnames)) if vnames else 0)
    o_text = al(off, 16); tpos = {}; t = bytearray()
    for n, kind, c in syms:
        if kind == 'f': t.extend(b'\0' * (al(len(t), 16) - len(t))); tpos[n] = o_text + len(t); t.extend(c)
    text_end = o_text + len(t)
    o_data = al(text_end, 16); DV = 0x10000                    # the RW segment: vaddr = offset + 64 KB (page-congruent)
    dpos, d = {}, 0
    for n, kind, sz in syms:
        if kind == 'o': d = al(d, 16); dpos[n] = o_data + d; d += max(sz, 1)
    gslot = {}
    for n, t_ in fwd: d = al(d, 8); gslot[t_] = o_data + d; d += 8           # the GOT: one slot per target
    o_rela = al(o_data + d, 8); d = o_rela + 24 * len(fwd) - o_data
    for n, t_ in fwd:                                                         # the forwarding code, now the slots are placed
        at, sl = tpos[n] + 0, gslot[t_] + DV
        if mach == 'x86_64': code = b'\xff\x25' + struct.pack('<i', sl - (at + 6))
        else:
            pg = ((sl >> 12) - (at >> 12)) & 0x1fffff
            code = struct.pack('<III', 0x90000010 | ((pg & 3) << 29) | ((pg >> 2) << 5), 0xf9400210 | (((sl & 0xfff) >> 3) << 10), 0xd61f0200)
        t[at - o_text:at - o_text + fsize] = code
    o_dyn = al(o_data + d, 16)
    dyn = [(14, stroff[soname]), (4, o_hash), (5, o_str), (6, o_sym), (10, len(dynstr)), (11, 24)]
    if fwd: dyn += [(7, o_rela + DV), (8, 24 * len(fwd)), (9, 24)]          # DT_RELA, DT_RELASZ, DT_RELAENT
    if vnames: dyn += [(0x6ffffff0, o_ver), (0x6ffffffc, o_vd), (0x6ffffffd, 1 + len(vnames))]
    dyn += [(0, 0)]
    dyn_end = o_dyn + 16 * len(dyn)
    shstr = bytearray(b'\0'); sho = {}
    for n in ('.hash', '.dynsym', '.dynstr', '.gnu.version', '.gnu.version_d', '.text', '.data', '.dynamic', '.shstrtab'):
        sho[n] = len(shstr); shstr.extend(n.encode() + b'\0')
    o_shstr = dyn_end; o_sh = al(o_shstr + len(shstr), 8)
    b = bytearray(o_sh + 64 * 10)
    # header and program headers
    b[0:16] = b'\x7fELF\x02\x01\x01' + bytes(9)
    struct.pack_into('<HHIQQQIHHHHHH', b, 16, 3, em, 1, 0, 64, o_sh, flags, 64, 56, 3, 64, 10, 9)
    struct.pack_into('<IIQQQQQQ', b, 64, 1, 5, 0, 0, 0, text_end, text_end, DV)
    struct.pack_into('<IIQQQQQQ', b, 120, 1, 6, o_data, o_data + DV, o_data + DV, dyn_end - o_data, dyn_end - o_data, DV)
    struct.pack_into('<IIQQQQQQ', b, 176, 2, 6, o_dyn, o_dyn + DV, o_dyn + DV, dyn_end - o_dyn, dyn_end - o_dyn, 8)
    # hash: every symbol in its bucket's chain
    buckets, chains = [0] * nb, [0] * nsym
    for k, (n, _, _) in enumerate(syms, 1):
        h = _elf_hash(n) % nb; chains[k] = buckets[h]; buckets[h] = k
    struct.pack_into(f'<II{nb}I{nsym}I', b, o_hash, nb, nsym, *buckets, *chains)
    vidx = {v: 2 + k for k, v in enumerate(vnames)}
    for k, (n, kind, c) in enumerate(syms, 1):
        if kind == 'f': val, size, info, shn = tpos[n], len(c), (1 << 4) | 2, 6
        elif kind == 'u': val, size, info, shn = 0, 0, (1 << 4) | 2, 0          # an imported function: undefined, global
        else: val, size, info, shn = dpos[n] + DV, c, (1 << 4) | 1, 7
        struct.pack_into('<IBBHQQ', b, o_sym + 24 * k, stroff[n], info, 0, shn, val, size)
        if vnames: struct.pack_into('<H', b, o_ver + 2 * k, 1 if kind == 'u' else vidx.get((versions or {}).get(n) or catchall, vidx[catchall]))
    gd = 6 if mach == 'x86_64' else 1025                                        # R_X86_64_GLOB_DAT, R_AARCH64_GLOB_DAT
    for k, (n, t_) in enumerate(fwd):
        si = 1 + next(i for i, (nn, kk, _) in enumerate(syms) if nn == t_ and kk == 'u')
        struct.pack_into('<QQq', b, o_rela + 24 * k, gslot[t_] + DV, (si << 32) | gd, 0)
    b[o_str:o_str + len(dynstr)] = dynstr
    for k, v in enumerate([soname] + vnames):
        last = k == len(vnames)
        struct.pack_into('<HHHHIII', b, o_vd + 28 * k, 1, 1 if k == 0 else 0, k + 1, 1, _elf_hash(v), 20, 0 if last else 28)
        struct.pack_into('<II', b, o_vd + 28 * k + 20, stroff[v], 0)
    b[o_text:text_end] = t
    for k, (tag, v) in enumerate(dyn):
        struct.pack_into('<qQ', b, o_dyn + 16 * k, tag, v)
    b[o_shstr:o_shstr + len(shstr)] = shstr
    sh = [(0, 0, 0, 0, 0, 0, 0, 0, 0, 0),
          (sho['.hash'], 5, 2, o_hash, o_hash, 4 * (2 + nb + nsym), 2, 0, 8, 4),
          (sho['.dynsym'], 11, 2, o_sym, o_sym, 24 * nsym, 3, 1, 8, 24),
          (sho['.dynstr'], 3, 2, o_str, o_str, len(dynstr), 0, 0, 1, 0),
          (sho['.gnu.version'], 0x6fffffff if vnames else 0, 2, o_ver, o_ver, 2 * nsym if vnames else 0, 2, 0, 2, 2),   # none without versions
          (sho['.gnu.version_d'], 0x6ffffffd if vnames else 0, 2, o_vd, o_vd, 28 * (1 + len(vnames)) if vnames else 0, 3, 1 + len(vnames) if vnames else 0, 8, 0),
          (sho['.text'], 1, 6, o_text, o_text, len(t), 0, 0, 16, 0),
          (sho['.data'], 1, 3, o_data + DV, o_data, d, 0, 0, 16, 0),
          (sho['.dynamic'], 6, 3, o_dyn + DV, o_dyn, 16 * len(dyn), 3, 0, 8, 16),
          (sho['.shstrtab'], 3, 0, 0, o_shstr, len(shstr), 0, 0, 1, 0)]
    for k, e_ in enumerate(sh): struct.pack_into('<IIQQQQIIQQ', b, o_sh + 64 * k, *e_)
    return bytes(b)

def make_absent(soname, want, work, mach='x86_64'):
    """a library named soname whose functions answer 0 and whose data is zero: want is {symbol: (version, type, size)}
    of what the program's modules ask of it (their undefined symbols that name it)"""
    want = asm_safe(want, f'absent {soname}')
    # written directly (elf_so): no assembler or linker is needed on the Mac that converts. Data (a Wayland interface
    # description) is zero bytes of its size; an import through the GOT records no size, so at least 64 (a struct
    # wl_interface is 40 on 64-bit)
    os.makedirs(work, exist_ok=True); so = os.path.join(work, soname)
    z = stub_code(mach, 'zero')
    open(so, 'wb').write(elf_so(mach, soname, [(n, z) for n, (_, typ, _) in sorted(want.items()) if typ != 1],
                                [(n, max(sz, 64)) for n, (_, typ, sz) in sorted(want.items()) if typ == 1],
                                {n: v for n, (v, _, _) in want.items()} if any(v for v, _, _ in want.values()) else None, 'LX_ABSENT'))
    return so


# bridged names the Mac's library cannot be handed (a va_list, a scanf) but that mean exactly the C library's function:
# SDL's own formatting and scanning follow C's. The program's glibc answers them (x86-64 and arm64 stubs)
GUEST_LIBC = {'SDL_vsnprintf': 'vsnprintf', 'SDL_vsscanf': 'vsscanf', 'SDL_sscanf': 'sscanf', 'SDL_vasprintf': 'vasprintf'}


def make_bridge(soname, spec, kit, ids, work, versions=None, mach='x86_64'):
    """the stub library for a bridged soname: one exported function per name in the headers, each a system call the
    layer answers (LX_BRIDGE_NR + id). ids: the running list of (name, signature, why, library) it appends to."""
    if versions: versions = asm_safe(versions, f'bridge {soname}')      # the version names are the program's
    paths = [os.path.join(r, h) for h in spec['headers'] for r in kit if os.path.exists(os.path.join(r, h))]
    if not paths: raise SystemExit(f'elf2mac: {soname} is answered by the Mac\'s {spec["name"]}, which needs its headers ({", ".join(spec["headers"])}) in the kit')
    api = c_api(paths, spec['export'], spec.get('decl', 'extern'), mach)
    api.update({n: (sig, '') for n, sig in spec.get('extra', {}).items()})
    if not api: raise SystemExit(f'elf2mac: {soname}: no functions read from {", ".join(paths)}')
    # written directly (elf_so): no assembler or linker is needed on the Mac that converts
    fs, fw = [], []
    for nm in sorted(api):
        if api[nm][1] and nm in GUEST_LIBC and mach in ('x86_64', 'arm64'):
            # a function the bridge cannot carry (va_list, scanf) whose meaning is the C library's: the program's own
            # glibc answers it (the stub jumps there through a GOT slot ld.so fills)
            fw.append((nm, GUEST_LIBC[nm])); continue
        k = len(ids); ids.append((nm, api[nm][0], api[nm][1], spec['name']))
        fs.append((nm, stub_code(mach, 'bridge', LX_BRIDGE_NR + k)))
    zf, zd = BRIDGE_ZERO.get(soname, ((), ()))
    fs += [(n, stub_code(mach, 'zero')) for n in zf if n not in api]          # BRIDGE_ZERO: declared nowhere, answer 0
    zobj = [(n, 64) for n in zd if n not in api]
    os.makedirs(work, exist_ok=True); so = os.path.join(work, soname)
    # the symbol versions the program's references ask for (ALSA_0.9, PULSE_0, ...): each name in its node, a node for
    # every version asked for, the rest in the last one, so ld.so finds every version it checks for
    vv = {nm: v for nm, v in versions.items() if nm in api} if versions else None
    if versions: vv.update({f'__lx_version_{k}': v for k, v in enumerate(sorted(set(versions.values()) - set(vv.values())))})
    open(so, 'wb').write(elf_so(mach, soname, fs, zobj, (vv if versions else None), 'LX_BRIDGE', fw))
    return so, len(api), sum(1 for v in api.values() if v[1])


class Module:
    """one ELF in the link: where it lands (bias = final address - its own vaddr) and its symbols with versions"""

    def __init__(self, path, data):
        self.path, self.e = path, Elf(data, path)
        e = self.e
        if (e.cls, e.machine) not in ((64, 62), (64, 183), (32, 3), (32, 40), (64, 243), (64, 21), (64, 8), (32, 8)):
            raise SystemExit(f'{path}: not x86-64, arm64, riscv64, ppc64le, i386 or 32-bit ARM ({EM.get(e.machine, e.machine)}, {e.cls}-bit)')
        # the 64-bit machines' relocation numbers by meaning (MACH); an i386 module's are read by rel32 and Link32
        self.mach = MACH_OF.get(e.machine, 'i386'); self.R = MACH[self.mach]['rel'] if self.mach in MACH else {}
        loads = [p for p in e.phdrs if p['type'] == PT_LOAD]
        self.lo = min(p['vaddr'] for p in loads) & ~0xfff
        self.hi = (max(p['vaddr'] + p['memsz'] for p in loads) + 0xfff) & ~0xfff
        self.loads = loads
        self.tls = next((p for p in e.phdrs if p['type'] == PT_TLS), None)
        self.name = e.soname or os.path.basename(path)
        self.bias = None; self.tlsmod = 0; self.tpoff = 0
        self.syms = list(e.symbols('.dynsym'))
        n = len(self.syms)
        vs = e.dyn.get(DT_VERSYM, [None])[0]
        o = e.off(vs) if vs is not None else None
        self.versym = [struct.unpack_from('<H', e.b, o + 2 * k)[0] for k in range(n)] if o is not None else [1] * n
        self.vdef = {}                      # version index -> name (.gnu.version_d)
        vd = e.dyn.get(DT_VERDEF, [None])[0]; o = e.off(vd) if vd is not None else None
        for _ in range(e.dyn.get(DT_VERDEFNUM, [0])[0] if o is not None else 0):
            _, fl, ndx, cnt, _, aux, nxt = struct.unpack_from('<HHHHIII', e.b, o)
            if cnt: self.vdef[ndx] = e.dstr(struct.unpack_from('<I', e.b, o + aux)[0])
            if not nxt: break
            o += nxt
        self.vneed = {}                     # version index -> (library, name) (.gnu.version_r)
        vn = e.dyn.get(DT_VERNEED, [None])[0]; o = e.off(vn) if vn is not None else None
        for _ in range(e.dyn.get(DT_VERNEEDNUM, [0])[0] if o is not None else 0):
            _, cnt, fil, aux, nxt = struct.unpack_from('<HHIII', e.b, o)
            a = o + aux
            for _ in range(cnt):
                _, _, other, nm, an = struct.unpack_from('<IHHII', e.b, a)
                self.vneed[other] = (e.dstr(fil), e.dstr(nm)); a += an
                if not an: break
            if not nxt: break
            o += nxt

    def defs(self, name):
        """(value, size, type, version, hidden) of every definition of name here"""
        for k, (nm, val, sz, typ, bind, shn) in enumerate(self.syms):
            if nm == name and shn and bind in (1, 2, 10):
                vi = self.versym[k]
                # index 1 is the file's base version (its own name): the same as no version for binding
                yield val, sz, typ, self.vdef.get(vi & 0x7fff) if vi & 0x7fff > 1 else None, bool(vi & 0x8000)

    def rela(self):
        """(offset, type, symbol index, addend) of every dynamic relocation, RELR included"""
        e, out = self.e, []
        if e.cls == 32: return self.rel32()
        # MIPS64: REL relocations with three packed types and an implicit local GOT; only glibc's ld.so (lifted) applies
        # them, so nothing here reads them (a mips64el program with libraries and no glibc is refused by build_a64)
        if e.machine == 8: return out
        for tag, sz in ((DT_RELA, DT_RELASZ), (DT_JMPREL, DT_PLTRELSZ)):
            if tag in e.dyn and sz in e.dyn:
                o = e.off(e.dyn[tag][0])
                for k in range(e.dyn[sz][0] // 24 if o is not None else 0):
                    off, info, add = struct.unpack_from('<QQq', e.b, o + 24 * k)
                    out.append((off, info & 0xffffffff, info >> 32, add))
        if DT_RELR in e.dyn and DT_RELRSZ in e.dyn:
            # packed relative relocations: an address, then bitmaps of the 63 words after it
            o, where = e.off(e.dyn[DT_RELR][0]), 0
            for k in range(e.dyn[DT_RELRSZ][0] // 8):
                w = struct.unpack_from('<Q', e.b, o + 8 * k)[0]
                if not w & 1: out.append((w, self.R['RELATIVE'], 0, None)); where = w + 8
                else:
                    for b in range(63):
                        if w >> (b + 1) & 1: out.append((where + 8 * b, self.R['RELATIVE'], 0, None))
                    where += 63 * 8
        return out

    def rel32(self):
        """an i386 module's relocations: REL (Elf32_Rel, 8 bytes: offset, info = symbol << 8 | type), the addend in
        place (None here, as RELR's), then RELR with 32-bit words"""
        e, out = self.e, []
        for tag, sz in ((DT_REL, DT_RELSZ), (DT_JMPREL, DT_PLTRELSZ)):
            if tag in e.dyn and sz in e.dyn:
                o = e.off(e.dyn[tag][0])
                for k in range(e.dyn[sz][0] // 8 if o is not None else 0):
                    off, info = struct.unpack_from('<II', e.b, o + 8 * k)
                    out.append((off, info & 0xff, info >> 8, None))
        if DT_RELR in e.dyn and DT_RELRSZ in e.dyn:
            o, where = e.off(e.dyn[DT_RELR][0]), 0
            for k in range(e.dyn[DT_RELRSZ][0] // 4):
                w = struct.unpack_from('<I', e.b, o + 4 * k)[0]
                if not w & 1: out.append((w, R_386_RELATIVE, 0, None)); where = w + 4
                else:
                    for b in range(31):
                        if w >> (b + 1) & 1: out.append((where + 4 * b, R_386_RELATIVE, 0, None))
                    where += 31 * 4
        return out

    def arr(self, tag, sz, img, base):
        """a pointer array (init, fini) as final addresses, read from the relocated image"""
        if tag not in self.e.dyn or sz not in self.e.dyn: return []
        a = self.e.dyn[tag][0] + self.bias - base
        if self.e.cls == 32:
            return [v for v in struct.unpack_from(f'<{self.e.dyn[sz][0] // 4}I', img, a) if v not in (0, 2 ** 32 - 1)]
        return [v for v in struct.unpack_from(f'<{self.e.dyn[sz][0] // 8}Q', img, a) if v not in (0, 2 ** 64 - 1)]


class Link:
    """the program and its libraries as one image, laid out the way ElfImage lays out one ELF (Disc64's view)"""

    def __init__(self, exe, root=None, kit=None, dlopen=(), work=None, bridges=True):
        data = open(exe, 'rb').read()
        self.exe = Module(exe, data); self.elf = self.exe.e; self.path = exe
        self.mach = self.exe.mach; self.M = MACH[self.mach]
        if self.elf.type != 3: raise SystemExit(f'{exe}: a dynamic program linked at a fixed address (not PIE): not in this step')
        # the package's folder (its "/"), then the userland kit (Debian's libc6, libstdc++6, ... unpacked), searched in
        # that order: a package that ships its own copy of a library keeps it
        self.root = os.path.realpath(root or os.path.dirname(exe))
        self.roots = [self.root] + ([os.path.realpath(kit)] if kit else [])
        self.problems, self.missing = {}, []
        self.mods = [self.exe]; byname = {}
        self.bridge_ids, self.bridged, self.absent = [], [], []
        self.work = work or tempfile.mkdtemp(prefix='elf2mac-')
        self._index()
        k = 0

        def add(n, by, dl=False):
            if (bridges and n in BRIDGES or n in ABSENT_LIBS) and self.mach == 'mips64el':
                raise SystemExit(f'elf2mac: {n}: the mips64el route has no Mac bridge or stand-in yet (docs/LINUX.md 1c)')
            if bridges and n in BRIDGES:
                # answered by the Mac's own library: a stub of the same soname, never the package's file (its code
                # would need X11, ALSA, PulseAudio, a GPU driver: the things the Mac has its own of)
                want = {}
                for m in self.mods:                  # what each loaded module asks of this soname, by version
                    for k, (nm, val, sz, typ, bind, shn) in enumerate(m.syms):
                        vi = m.versym[k] & 0x7fff
                        if not shn and vi in m.vneed and m.vneed[vi][0] == n: want[nm] = m.vneed[vi][1]
                p, nfun, nref = make_bridge(n, BRIDGES[n], self.roots, self.bridge_ids, os.path.join(self.work, 'bridge'), want, self.mach)
                self.bridged.append((n, BRIDGES[n]['name'], nfun, nref))
            elif n in ABSENT_LIBS:
                want = {}
                for m in self.mods:
                    for k, (nm, val, sz, typ, bind, shn) in enumerate(m.syms):
                        vi = m.versym[k] & 0x7fff
                        if not shn and nm and vi in m.vneed and m.vneed[vi][0] == n: want[nm] = (m.vneed[vi][1], typ, sz)
                        elif not shn and nm and vi <= 1 and n in m.e.needed and nm.startswith(ABSENT_PREFIX.get(n, ('wl_', 'gbm_', 'drm'))):
                            want.setdefault(nm, (None, typ, sz))
                p = make_absent(n, want, os.path.join(self.work, 'absent'), self.mach)
                self.absent.append((n, ABSENT_LIBS[n], len(want)))
            else:
                p = self._find(n, by)
            if not p: return None
            lib = Module(p, open(p, 'rb').read())
            if lib.mach != self.mach: raise SystemExit(f'elf2mac: {p} is {lib.mach}, the program is {self.mach}')
            lib.dlopened = dl; lib.bridge = n in BRIDGES and bridges; lib.bridge_name = n; lib.absent = n in ABSENT_LIBS
            byname[n] = lib; byname[lib.name] = lib; self.mods.append(lib)
            return lib

        def closure():
            nonlocal k
            while k < len(self.mods):            # breadth first: the global scope's order, as ld.so searches it
                m = self.mods[k]; k += 1
                m.deps = []
                for n in m.e.needed:
                    if n in byname: m.deps.append(byname[n]); continue
                    lib = add(n, m)
                    if not lib: self.missing.append((n, m.name)); continue
                    m.deps.append(lib)
        closure()
        # libraries the program may dlopen: named on the command line, or found in the program's and its own
        # libraries' strings and the package's settings files, and present in the package. ld.so's dlopen then finds
        # them through the layer like the others (each is placed, shipped and lifted with every export as a seed,
        # since dlsym can return any of them)
        self.dlopened = []
        for n, why in [(n, 'asked for') for n in dlopen] + self._dlopen_names():
            if n in byname: continue
            lib = add(os.path.basename(n), self.exe, True)
            if lib: self.dlopened.append((lib.name, why)); closure()
            elif why == 'asked for': self.missing.append((n, '--dlopen'))
        # what a bridged library hands out by name at run time (SDL_GL_GetProcAddress, SDL's Vulkan loader): their stubs
        # are placed with the program even when nothing loads them (a stub needs no relocation), so a pointer to one
        # is callable
        for n in [x for m in list(self.mods) if getattr(m, 'bridge', False) for x in BRIDGES[m.bridge_name].get('also', ())]:
            if n in byname or not bridges: continue
            try: add(n, self.exe)
            except SystemExit as ex: self.problems.setdefault('bridge not added', []).append(f'{n}: {ex}')
        if self.missing:
            kit = [n for n, _ in self.missing if n.startswith(GLIBC_SET)]
            # a Flatpak app's files/ (its metadata beside it): what is not glibc's is its runtime's to give
            fm = os.path.join(os.path.dirname(self.root), 'metadata')
            rt = (_keyfile(open(fm, encoding='utf-8', errors='replace').read()).get('Application') or {}).get('runtime') if os.path.isfile(fm) else None
            other = [n for n, _ in self.missing if not n.startswith(GLIBC_SET)]
            raise SystemExit('elf2mac: libraries not found in the package: ' + ', '.join(f'{n} (for {w})' for n, w in self.missing)
                             + ('; ' + ', '.join(kit) + ' come from the Linux userland kit (docs/LINUX.md D2 step 3)' if kit else '')
                             + (f'; {", ".join(other)} come from the Flatpak runtime {rt}: give DAISY the installation folder that holds '
                                f'runtime/{rt}' if rt and other else ''))
        # a glibc set (docs/LINUX.md 2a): ld.so is in the closure (libc.so.6 needs it), so it is placed and lifted
        # like the others and does its own work at run time: the image keeps the files' bytes, and the relocations
        # are read only to find code. libc's private interface to ld.so (_rtld_global and the rest) is then glibc's
        # own, for whatever version the package ships.
        self.ldso = next((m for m in self.mods if m.name.startswith(('ld-linux', 'ld64.so')) or m.name == 'ld.so.1'), None)
        if self.ldso is self.exe: raise SystemExit(f'{exe}: this is ld.so itself, not a program')
        # layout: the program at LX_BASE, each library after it on a 2 MB boundary (16 KB Mac pages inside). A glibc
        # set's kit libraries go to their fixed slots and the program after them (KIT_SLOTS, the lift cache)
        at, slots, sa = (PROG_AT if self.ldso else LX_BASE), {}, LX_BASE
        for nm, mb in self.M['slots']: slots[nm] = (sa, mb << 20); sa += mb << 20
        for m in self.mods:
            m.slot = None
            if self.ldso and m.name in slots and m is not self.exe and m.hi - m.lo <= slots[m.name][1] and not getattr(m, 'bridge', False):
                m.slot = slots[m.name][0]; m.bias = m.slot - m.lo; continue
            m.bias = at - m.lo; at = (at + (m.hi - m.lo) + 0x1fffff) & ~0x1fffff
        self.base, self.size, self.is64 = LX_BASE, at - LX_BASE, True
        self.img = bytearray(self.size)
        for m in self.mods:
            for p in m.loads:
                r = p['vaddr'] + m.bias - self.base
                self.img[r:r + p['filesz']] = m.e.b[p['offset']:p['offset'] + p['filesz']]
        # static TLS. Variant II (x86-64): the program's block right below tp (its local-exec offsets assume that),
        # then each library's below the one before. Variant I (arm64): tp points at a 16-byte TCB, the program's block
        # starts at tp + 16 rounded up to its alignment (its local-exec offsets assume that), each library's after it.
        # In load order; module numbers count from 1 (DTPMOD64). tls_size: the area's bytes on its side of tp
        # riscv64: tp is the first block's start (no TCB above it); ppc64: tp is 0x7000 past the TCB's end, where the
        # first block starts (MACH tcb, tpbias)
        off, self.tls = (0 if self.M['tls'] == 'II' else self.M.get('tcb', 16)), []
        for m in self.mods:
            if not m.tls or self.ldso: continue     # glibc: ld.so lays out TLS itself
            al = max(m.tls['align'], 1)
            if self.M['tls'] == 'II':
                off = (off + m.tls['memsz'] + al - 1) // al * al
                m.tpoff = -off
            else:
                off = (off + al - 1) // al * al
                m.tpoff = off - self.M.get('tpbias', 0); off += m.tls['memsz']
            self.tls.append(m); m.tlsmod = len(self.tls)
        self.tls_size = off
        self.irel, self.seeds = [], set()
        self._relocate()
        self.entry = self.elf.entry + self.exe.bias - self.base
        self.code, self.data, self.secs = [], [], []
        for m in self.mods:
            xs = [(s['addr'] + m.bias - self.base, s['addr'] + m.bias - self.base + s['size']) for s in m.e.shdrs
                  if s['flags'] & 4 and s['flags'] & 2 and s['type'] == 1]
            self.code += xs or [(p['vaddr'] + m.bias - self.base, p['vaddr'] + m.bias - self.base + p['memsz']) for p in m.loads if p['flags'] & 1]
            self.data += [(p['vaddr'] + m.bias - self.base, p['vaddr'] + m.bias - self.base + p['filesz']) for p in m.loads if not p['flags'] & 1]
            ch = lambda f: (0x20000000 if f & 1 else 0) | (0x40000000 if f & 4 else 0) | (0x80000000 if f & 2 else 0)
            self.secs += [(f'{m.name}:{k}', p['vaddr'] + m.bias - self.base, p['memsz'], p['filesz'], p['offset'], ch(p['flags']))
                          for k, p in enumerate(m.loads)]
        self.dirs = [(0, 0)] * 16
        ph = next((p for p in self.elf.phdrs if p['type'] == PT_PHDR), None)
        self.phdr = ph['vaddr'] + self.exe.bias - self.base if ph else None
        # start-up order: the program's preinit array, then each library's DT_INIT and init array, every library
        # after the ones it needs (ld.so's order); the program's own init array is its libc's to run
        order, seen = [], set()
        def visit(m):
            if id(m) in seen: return
            seen.add(id(m))
            for dd in m.deps: visit(dd)
            order.append(m)
        visit(self.exe)
        self.inits = self.exe.arr(DT_PREINIT_ARRAY, DT_PREINIT_ARRAYSZ, self.img, self.base) if not self.ldso else []
        for m in order:
            if m is self.exe or self.ldso: continue    # glibc: ld.so's _dl_init runs them
            if DT_INIT in m.e.dyn: self.inits.append(m.e.dyn[DT_INIT][0] + m.bias)
            self.inits += m.arr(DT_INIT_ARRAY, DT_INIT_ARRAYSZ, self.img, self.base)
        self.init_order = [m.name for m in order if m is not self.exe]
        for m in self.mods:
            # every function a module defines is a seed: a kit library is lifted once for every program that will use
            # it (so it must hold all it exports, not what this program reaches), a dlopened one answers dlsym, and ld.so
            # looks some of libc's up by name (__libc_early_init, the malloc family)
            for nm, val, sz, typ, bind, shn in list(m.e.symbols('.symtab')) + m.syms:
                if typ in (2, 10) and val and shn: self.seeds.add(val + m.bias - self.base)
            self.seeds.update(t + m.bias - self.base for t in eh_targets(m.e))
            for t, s_ in ((DT_INIT_ARRAY, DT_INIT_ARRAYSZ), (DT_FINI_ARRAY, DT_FINI_ARRAYSZ), (DT_PREINIT_ARRAY, DT_PREINIT_ARRAYSZ)):
                self.seeds.update(v - self.base for v in m.arr(t, s_, self.img, self.base))
            for t in (DT_INIT, DT_FINI):
                if t in m.e.dyn: self.seeds.add(m.e.dyn[t][0] + m.bias - self.base)
        self.seeds.add(self.entry)
        # where the process starts: ld.so's entry for a glibc set (the kernel's auxv names the program to it)
        self.start = self.ldso.e.entry + self.ldso.bias - self.base if self.ldso else self.entry
        self.seeds.add(self.start)
        self.seeds = {s for s in self.seeds if any(a <= s < b for a, b in self.code)}

    def _index(self):
        self.files = {}
        for r in self.roots:
            for top, _, files in os.walk(r):
                for fn in files:
                    if '.so' in fn: self.files.setdefault(fn, []).append(os.path.join(top, fn))

    def _dlopen_names(self):
        """(name, why) of library names the program could dlopen: lib*.so* strings in the program and the package's
        own libraries, and in the package's settings files (.desktop, .conf, .ini, .cfg, .json, .xml), that name a file
        in the package or the kit"""
        pat = re.compile(rb'(?<![\w.+-])(lib[\w+-][\w.+-]*?\.so(?:\.[0-9]+)*)(?![\w.+-])')
        out, seen = [], set()
        texts = [(m.e.b, m.name) for m in self.mods if not m.name.startswith(GLIBC_SET) and not getattr(m, 'bridge', False)]
        for top, _, files in os.walk(self.root):
            for fn in files:
                p = os.path.join(top, fn)
                if fn.endswith(('.desktop', '.conf', '.ini', '.cfg', '.json', '.xml', '.cache')) and os.path.isfile(p) and os.path.getsize(p) < (1 << 20):
                    texts.append((open(p, 'rb').read(), os.path.relpath(p, self.root)))
        for b, where in texts:
            for n in pat.findall(b):
                n = n.decode()
                if n in seen or not (self.files.get(n) or n in BRIDGES): continue
                seen.add(n); out.append((n, f'named in {where}'))
        # a program's own plug-ins: the shared objects in a folder named after it under a library folder
        # (usr/lib/<triplet>/mousepad/plugins/libmousepad-plugin-*.so). It lists that folder and opens each by its path
        # (GModule), so no name of them is in its bytes; without them in the link, ld.so's dlopen found nothing
        # ("Failed to load plugin"). Only the program's own folder: other libraries' module folders (GTK's print
        # backends, GIO's modules) bring closures of their own and are named, not guessed
        prog = os.path.basename(self.path)
        for top, _, files in os.walk(self.root):
            rel = os.path.relpath(top, self.root).replace(os.sep, '/') + '/'
            if not re.match(rf'(usr/)?lib(64)?/([^/]+/)?{re.escape(prog)}/', rel): continue
            for fn in sorted(files):
                if re.search(r'\.so(\.[0-9]+)*$', fn) and fn not in seen and os.path.isfile(os.path.join(top, fn)):
                    seen.add(fn); out.append((fn, f'a plug-in in {rel.rstrip("/")} (the program lists that folder)'))
        # GTK 3's print dialog loads the print back-ends it finds in its printbackends folder: the "file" one (Print to
        # File: PDF, PostScript, SVG through cairo, no other library) is linked, so printing has somewhere to go; the
        # CUPS one (libcups, a print server) is left out - GTK skips a back-end that does not load and lists no
        # printers from it, which is what a Mac without CUPS's Linux client gets
        if any(m.name.startswith('libgtk-3.so') for m in self.mods):
            for top, _, files in os.walk(self.root):
                if os.path.basename(top) == 'printbackends' and '/gtk-3.0/' in top + '/' and 'libprintbackend-file.so' in files \
                        and 'libprintbackend-file.so' not in seen:
                    seen.add('libprintbackend-file.so'); out.append(('libprintbackend-file.so', 'GTK 3\'s Print to File back-end'))
        # Qt finds its plug-ins by listing its plug-in folders, not by name: a program on QtGui gets the xcb platform
        # plug-in and the image-format and icon-engine plug-ins the package has (docs/LINUX.md 5c)
        if any(m.name.startswith(('libQt5Gui.so', 'libQt6Gui.so')) for m in self.mods):
            for top, _, files in os.walk(self.root):
                kind = os.path.basename(top)
                if not re.search(r'/qt[56]/plugins/[^/]+$', top) or kind not in ('platforms', 'imageformats', 'iconengines'): continue
                for fn in sorted(files):
                    if fn.endswith('.so') and (kind != 'platforms' or fn == 'libqxcb.so') and fn not in seen:
                        seen.add(fn); out.append((fn, f'a Qt {kind} plug-in'))
        return out

    def _find(self, name, by):
        """a DT_NEEDED name -> a file in the package: run paths ($ORIGIN), beside the program, the library folders"""
        dirs = []
        for rp in by.e.runpath:
            for d in (rp or '').split(':'):
                if d: dirs.append(d.replace('$ORIGIN', os.path.dirname(by.path)).replace('${ORIGIN}', os.path.dirname(by.path)))
        dirs += [os.path.dirname(by.path), os.path.dirname(self.path)] + [os.path.join(r, d) for r in self.roots for d in self.M['libdirs']]
        for d in dirs:
            if not d.startswith('/'): d = os.path.join(self.root, d)
            p = os.path.join(d, name)
            if os.path.isfile(p) and any(os.path.realpath(p).startswith(r) for r in self.roots): return p
        hits = [p for p in self.files.get(name, []) if os.path.isfile(p)]
        return hits[0] if hits else None

    def lookup(self, name, need=None, skip=None):
        """(module, value, size, type) of the definition the global scope gives a reference: the first module in
        load order with a matching version (a reference without a version takes the default one)"""
        for m in self.mods:
            if m is skip: continue
            for val, sz, typ, ver, hidden in m.defs(name):
                if need and ver != need: continue
                if not need and hidden: continue
                return m, val, sz, typ
        return None

    def _relocate(self):
        # a glibc set is placed, not relocated (ld.so does that at run time): the same pass then only finds code - a
        # RELATIVE target, an IRELATIVE resolver, whatever a symbol reference binds to
        only_seeds = self.ldso is not None
        T = self.M['rel']; x86 = self.mach == 'x86_64'
        def put(a, v):
            if not only_seeds: struct.pack_into('<Q', self.img, a - self.base, v & (2 ** 64 - 1))
        for m in self.mods:
            for off, t, si, add in m.rela():
                P = off + m.bias
                if t == T['RELATIVE']:                             # (add None: RELR, the addend is in place)
                    if add is None: add = struct.unpack_from('<Q', self.img, P - self.base)[0]
                    put(P, m.bias + add); self.seeds.add(m.bias + add - self.base); continue
                if t == T['IRELATIVE']:
                    if not only_seeds: self.irel.append((P, m.bias + add))
                    self.seeds.add(m.bias + add - self.base); continue
                if t == T['NONE']: continue
                if t == T['JUMP_SLOT'] and only_seeds:
                    # lazy binding: until its first call a PLT slot holds an address in the PLT (x86-64: its own entry's
                    # second instruction; arm64: PLT0), which ld.so moves by the bias; that is where the first call goes
                    self.seeds.add(struct.unpack_from('<Q', self.img, P - self.base)[0] + m.bias - self.base)
                S, dm, sz, typ = 0, m, 0, 0
                if si:
                    nm, val, ssz, styp, bind, shn = m.syms[si]
                    vi = m.versym[si] & 0x7fff
                    need = None if vi <= 1 else m.vdef.get(vi) if shn else (m.vneed.get(vi) or (None, None))[1]
                    if nm in RUNTIME_SYMS and not shn and not only_seeds:   # with ld.so lifted, ld.so defines them
                        S = LX_STUB_BASE + 16 * RUNTIME_SYMS[nm]; dm = None
                    else:
                        hit = self.lookup(nm, need, skip=m if t == T['COPY'] else None)
                        if hit is None and shn and styp != 6: hit = (m, val, ssz, styp)   # its own (protected/local)
                        if hit is None:
                            if bind == 2: S = 0                      # an undefined weak symbol stays 0
                            else: self.problems.setdefault('unresolved', []).append(f'{nm}{"@" + need if need else ""} (in {m.name})'); continue
                        else:
                            dm, val, sz, typ = hit
                            S = val + dm.bias if typ != 6 else val    # STT_TLS values are offsets in the TLS block
                elif t in (T['TPOFF'], T['DTPMOD'], T['DTPOFF'], T['TLSDESC']):
                    dm, typ = m, 6                                   # no symbol: the module's own block, addend is the offset
                if only_seeds:
                    if dm is not None and typ != 6 and S: self.seeds.add(S - self.base)
                    continue
                word = (T['ABS64'], T['GLOB_DAT'], T['JUMP_SLOT'])
                if typ == 10 and t in word:                          # an ifunc: the resolver runs at start-up
                    self.irel.append((P, S)); self.seeds.add(S - self.base); continue
                if t in word:
                    # x86-64's GLOB_DAT and JUMP_SLOT take no addend; arm64's take it (it is 0 in practice)
                    a_ = add if (t == T['ABS64'] or not x86) else 0
                    put(P, S + a_)
                    if dm is not None and typ != 6: self.seeds.add(S + a_ - self.base)
                elif t == T['COPY']:                                 # the program owns the data, initialised from the library
                    if dm is not None: self.img[P - self.base:P - self.base + sz] = self.img[S - self.base:S - self.base + sz]
                elif t == T['DTPMOD']: put(P, dm.tlsmod if dm else 0)
                elif t == T['DTPOFF']: put(P, S + add - self.M.get('dtv', 0))
                elif t == T['TPOFF']: put(P, (dm.tpoff if dm else 0) + S + add)
                elif t == T['TLSDESC'] and self.mach == 'arm64':
                    # a TLS descriptor {resolver, argument}: every block is static here, so the resolver is the runtime's
                    # "return the argument" (linux/la_rt.c LX_STUB_TLSDESC) and the argument is the offset from tp
                    put(P, LX_STUB_BASE + 16 * LX_STUB_TLSDESC); put(P + 8, (dm.tpoff if dm else 0) + S + add)
                elif x86 and t in (2, 10, 11):                       # PC32, 32, 32S (text relocations)
                    v = S + add - (P if t == 2 else 0)
                    struct.pack_into('<i' if t != 10 else '<I', self.img, P - self.base, v if t != 10 else v & 0xffffffff)
                else:
                    self.problems.setdefault(f'relocation type {t}', []).append(f'{m.name}+{off:#x}')

    def c_tables(self):
        """the lx_link tables for lx_image.c"""
        q = lambda v: f'{v & (2 ** 64 - 1):#x}ull'
        out = ['static const uint64_t lx_inits[] = {' + ', '.join(q(v) for v in self.inits) + (' 0' if not self.inits else '') + '};',
               'static const uint64_t lx_irels[][2] = {' + ', '.join(f'{{{q(p)}, {q(r)}}}' for p, r in self.irel) + ('{0, 0}' if not self.irel else '') + '};',
               'static const lx_tlsmod lx_tlsmods[] = {' + ', '.join(
                   f'{{{q(m.tls["vaddr"] + m.bias)}, {m.tls["filesz"]}ull, {m.tls["memsz"]}ull, {max(m.tls["align"], 1)}ull, {m.tpoff}ll}}'
                   for m in self.tls) + ('{0, 0, 0, 1, 0}' if not self.tls else '') + '};',
               # every module's placed range; a glibc set's libraries also carry their file (embedded: image.s), which
               # the layer gives ld.so when it opens one (linux/lx_sys.c)
               ''.join(f'extern const uint8_t lx_file_{k}[];\n' for k, m in enumerate(self.mods) if self.shipped(m)) +
               'static const lx_mod lx_mods[] = {' + ', '.join(
                   f'{{{json.dumps(m.name)}, {json.dumps(os.path.basename(m.path))}, {f"lx_file_{k}" if self.shipped(m) else "0"}, '
                   f'{len(m.e.b) if self.shipped(m) else 0}ull, {q(m.lo + m.bias)}, {q(m.hi + m.bias)}}}' for k, m in enumerate(self.mods)) + '};',
               # the bridged functions by id (LX_BRIDGE_NR + id): name, argument classes, why one cannot be carried
               # and each one's stub address, which the GetProcAddress calls hand out
               'static const lx_bridge_fn lx_bridge_fns[] = {' + ', '.join(
                   f'{{{json.dumps(n)}, {json.dumps(sig)}, {json.dumps(why)}, {json.dumps(lib)}, {q(self.stub_at().get(n, 0))}, {q(self.guest_fn(LIBC_SAME[n]) if n in LIBC_SAME else 0)}}}'
                   for n, sig, why, lib in self.bridge_ids)
               + ('{0, 0, 0, 0, 0, 0}' if not self.bridge_ids else '') + '};',
               f'static const lx_link lx_link_desc = {{{len(self.inits)}, lx_inits, {len(self.irel)}, lx_irels, {len(self.tls)}, lx_tlsmods, {self.tls_size}ull, '
               f'{q(self.ldso.bias) if self.ldso else 0}, {q(self.start + self.base)}, {len(self.mods)}, lx_mods, {len(self.bridge_ids)}, lx_bridge_fns, {q(self.guest_fn("vsnprintf"))}, {q(self.guest_fn("_dl_allocate_tls"))}, {q(self.guest_fn("malloc"))}}};']
        return '\n'.join(out) + '\n'

    def stub_at(self):
        """name -> guest address of every bridged stub function"""
        if not hasattr(self, '_stubs'):
            self._stubs = {nm: val + m.bias for m in self.mods if getattr(m, 'bridge', False)
                           for nm, val, sz, typ, bind, shn in m.syms if shn and typ == 2}
        return self._stubs

    def guest_fn(self, name):
        """the guest address the global scope gives name (0: none): libc's vsnprintf formats a bridged printf-like
        call; ld.so's _dl_allocate_tls makes TLS for a thread a Mac library created"""
        hit = self.lookup(name) if self.ldso else None
        return hit[1] + hit[0].bias if hit else 0

    def units(self):
        """(prefix, modules, cacheable): each kit library in its slot is lifted on its own (the same code for every
        program: cacheable); the program and the package's libraries are one unit"""
        out = [('lxa', [m for m in self.mods if m.slot is None], False)]
        for m in self.mods:
            if m.slot is not None: out.append((f'lk_{hashlib.sha256(m.e.b).hexdigest()[:16]}', [m], True))
        return out

    def shipped(self, m):
        """a library ld.so opens and maps at run time (a glibc set's; the program and ld.so are the kernel's to map)"""
        return self.ldso is not None and m is not self.exe and m is not self.ldso


def lift_classes():
    """DiscElf and LinuxLifter, built on the shared lifter (imported here: it needs capstone)"""
    sys.path.insert(0, H)
    from collections import defaultdict
    import capstone
    from capstone import x86_const as X
    from pe2mac import lift_a64 as L

    class DiscElf(L.Disc64):
        """code discovery for an ELF: the same recursive descent and jump-table reading as a 64-bit PE, seeded from
        the ELF's entry point, its function symbols, and every pointer into code its relocations or data hold"""

        def __init__(self, path, base, only=None):
            linked = isinstance(path, Link)
            self.pe = path if linked else ElfImage(path); self.elf = self.pe.elf
            self.cs = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64); self.cs.detail = True
            self.insns, self.entries, self.problems = {}, set(), defaultdict(list)
            self.import_targets = ()
            self.code = self.pe.code
            self.seeds = set()
            if linked:
                # the program and its libraries, already laid out and relocated at LX_BASE by Link
                self.seeds = set(path.seeds)
                if only:
                    # one unit of the link (a kit library lifted on its own, or the program with its package's
                    # libraries): its code and seeds only. Calls between units go through GOTs and PLTs, so through
                    # a64_go, never straight from one unit's code into another's
                    inside = lambda a: any(lo <= a < hi for lo, hi in only)
                    self.code = [(a, b) for a, b in self.code if inside(a)]
                    self.seeds = {x for x in self.seeds if inside(x)}
            else:
                self.relocate(base)

        def relocate(self, base):
            pe, e = self.pe, self.elf
            old = pe.base; delta = base - old
            if e.type == 3:
                # position-independent: the relocations say exactly what moves. RELA is written, not added
                # (value = base + addend), so a static-pie glibc that applies them again itself gets the same values
                rela = []
                for tag, sz in ((DT_RELA, DT_RELASZ), (DT_JMPREL, DT_PLTRELSZ)):
                    if tag in e.dyn and sz in e.dyn:
                        o = e.off(e.dyn[tag][0])
                        if o is not None: rela += [struct.unpack_from('<QQq', e.b, o + 24 * k) for k in range(e.dyn[sz][0] // 24)]
                dynsym = {k: s for k, s in enumerate(e.symbols('.dynsym'))}
                for off, info, add in rela:
                    t, r = info & 0xffffffff, off - old
                    if t == 8:                                   # R_X86_64_RELATIVE
                        struct.pack_into('<Q', pe.img, r, (add + delta) & (2 ** 64 - 1))
                        if self.in_code(add - old): self.seeds.add(add - old)
                    elif t == 37:                                # R_X86_64_IRELATIVE: the program calls the resolver itself
                        if self.in_code(add - old): self.seeds.add(add - old)
                    elif t in (1, 6) and (info >> 32) in dynsym and dynsym[info >> 32][5]:   # R_X86_64_64 / GLOB_DAT, defined
                        v = dynsym[info >> 32][1] + (add if t == 1 else 0) + delta
                        struct.pack_into('<Q', pe.img, r, v & (2 ** 64 - 1))
                    elif t:
                        self.problems[f'relocation type {t}'].append(r)
                # DT_RELR (packed RELATIVE, glibc 2.36+ with -z pack-relative-relocs): each address holds its link-time
                # value in place. Read for the code it points at (seeds); the words are NOT moved here: the program's
                # own start-up adds its load bias to them (glibc's _dl_relocate_static_pie, musl's _dlstart), and RELR,
                # unlike RELA (written, so applying it twice is harmless), is added - done here too it would be twice.
                # An even entry is an address, an odd one a bitmap of the 63 words after the last address (bit k + 1)
                if DT_RELR in e.dyn and DT_RELRSZ in e.dyn:
                    o, where = e.off(e.dyn[DT_RELR][0]), 0
                    def relr(at):
                        v_ = struct.unpack_from('<Q', pe.img, at - old)[0]
                        if self.in_code(v_ - old): self.seeds.add(v_ - old)
                    for k in range(e.dyn[DT_RELRSZ][0] // 8 if o is not None else 0):
                        w = struct.unpack_from('<Q', e.b, o + 8 * k)[0]
                        if not w & 1: relr(w); where = w + 8
                        else:
                            for bit in range(63):
                                if w >> (bit + 1) & 1: relr(where + 8 * bit)
                            where += 63 * 8
            else:
                # fixed-address (ET_EXEC): no relocations survive linking, so pointers are found the way
                # Disc64.rebase finds them in a MinGW program without relocations: every aligned quadword in the data
                # that holds an address inside the image moves, except the tail of a string; the code's absolute
                # operands move in LinuxLifter (32-bit immediates) and Lifter.ea/rd (via self.moved)
                lo, hi, k = old, old + pe.size, 0
                for a0, a1 in pe.data:
                    for a in range(a0 & ~7, min(a1, pe.size) - 7, 8):
                        v = struct.unpack_from('<Q', pe.img, a)[0]
                        if not lo <= v < hi: continue
                        if a and 0x20 <= pe.img[a - 1] < 0x7f:
                            bs = v.to_bytes(8, 'little').rstrip(b'\0')
                            if bs and all(0x20 <= c < 0x7f for c in bs): continue
                        struct.pack_into('<Q', pe.img, a, v + delta); k += 1
                        if self.in_code(v - old): self.seeds.add(v - old)
                self.moved_pointers = k
                self.moved = (old + 0x1000, hi, delta, pe.data + pe.code)
            # function symbols, when the program kept them: leaf functions reached only through a table are found too
            for nm, val, sz, typ, bind, shn in e.symbols('.symtab'):
                if typ == 2 and val and shn and self.in_code(val - old): self.seeds.add(val - old)
            pe.base = base

        def discover(self):
            for s in sorted(self.seeds):
                self.entries.add(s); self.decode(s)
            super().discover()
            self.entries = {e for e in self.entries if e in self.insns}   # (the program's entry, from another unit)
            self.stats['seeds'] = len(self.seeds)

        def jump_tables(self):
            """Disc64's two table shapes, plus gcc's computed goto (glibc's vfprintf: `goto *(&&base + table[i])`):
                 lea rT, [rip + T]; movsxd rX, dword ptr [rT + rI*4]; lea rB, [rip + B]; add rX, rB; jmp rX
            the entries are relative to a label B, not to the table. An ELF has no unwind table to bound the walk, so
            the index's width does (movzx from a byte: 256), and the walk stops at the first entry that leaves the code
            or lands more than 64 KB from the jump (the tables sit back to back; the next one has the same meaning)."""
            out = super().jump_tables()
            ins, base = self.insns, self.pe.base
            order = sorted(ins)
            for k, r in enumerate(order):
                i = ins[r]
                if L.flow_mn(i.mnemonic) != 'jmp' or i.operands[0].type != X.X86_OP_REG: continue
                jr, add, B, load, T = i.operands[0].reg, None, None, None, None
                for j in range(k - 1, max(-1, k - 12), -1):
                    b = ins[order[j]]; o = b.operands
                    if b.mnemonic in ('ret', 'call') or L.flow_mn(b.mnemonic) == 'jmp': break
                    if add is None:
                        if b.mnemonic == 'add' and o[0].type == X.X86_OP_REG and o[0].reg == jr and o[1].type == X.X86_OP_REG: add = o[1].reg
                    elif B is None:
                        if b.mnemonic == 'lea' and o[0].reg == add and o[1].type == X.X86_OP_MEM and o[1].mem.base == X.X86_REG_RIP:
                            B = b.address + b.size + o[1].mem.disp - base
                    elif load is None:
                        if b.mnemonic == 'movsxd' and o[0].reg == jr and o[1].type == X.X86_OP_MEM and o[1].mem.scale == 4 and not o[1].mem.disp:
                            load = o[1].mem.base
                    elif b.mnemonic == 'lea' and o[0].reg == load and o[1].type == X.X86_OP_MEM and o[1].mem.base == X.X86_REG_RIP:
                        T = b.address + b.size + o[1].mem.disp - base; break
                if T is None or T == B: continue
                for e in range(256):
                    if not 0 <= T + 4 * e <= len(self.pe.img) - 4: break
                    t = (B + struct.unpack_from('<i', self.pe.img, T + 4 * e)[0]) & 0xffffffff
                    if not self.in_code(t) or abs(t - r) > 0x10000: break
                    out.add(t); self.cases.add(t)
            out |= self.hoisted_tables()
            out |= self.stride_targets()
            return out

        def hoisted_tables(self):
            """the gcc/clang table whose base was loaded once, before a loop, far from the jump (libpango's item
            properties: lea r8, [rip + T] at the function's top, then `movsxd rax, [r8 + rax*4]; add rax, r8; jmp rax`
            inside the loop, past other cases and an early ret). Disc64 finds the lea in the function an unwind table
            bounds; an ELF has none, and the entries it knows (case targets among them) are no function starts, so a
            case was never made a block and the switch jumped to code that was not lifted. Here the walk goes back
            instruction by instruction (at most 600) to the lea of that register; any other write to it on the way
            stops it (that lea would not be the base). The cases are bounded by the compare that guards the index, else
            by the code and 64 KB around the jump."""
            out, ins, base = set(), self.insns, self.pe.base
            order = sorted(ins); at = {r: k for k, r in enumerate(order)}
            fam = lambda i, rg: re.sub(r'^[re]|[xlhdwb]$|[dwb]$', '', i.reg_name(rg)) if rg else ''
            for k, r in enumerate(order):
                i = ins[r]
                if L.flow_mn(i.mnemonic) != 'jmp' or i.operands[0].type != X.X86_OP_REG: continue
                jr = i.operands[0].reg; rb = load = bound = None
                for j in range(k - 1, max(-1, k - 12), -1):
                    b = ins[order[j]]; o = b.operands
                    if b.mnemonic in ('ret', 'call') or L.flow_mn(b.mnemonic) == 'jmp': break
                    if rb is None:
                        if b.mnemonic == 'add' and len(o) == 2 and o[0].type == X.X86_OP_REG and o[0].reg == jr and o[1].type == X.X86_OP_REG: rb = o[1].reg
                    elif load is None:
                        if b.mnemonic == 'movsxd' and o[0].reg == jr and o[1].type == X.X86_OP_MEM and o[1].mem.scale == 4 \
                                and not o[1].mem.disp and o[1].mem.base == rb: load = j
                    elif b.mnemonic == 'cmp' and len(o) == 2 and o[1].type == X.X86_OP_IMM and 0 <= o[1].imm < 4096: bound = o[1].imm + 1; break
                if load is None: continue
                T = None
                for j in range(load - 1, max(-1, load - 600), -1):
                    b = ins[order[j]]; o = b.operands
                    if b.mnemonic == 'lea' and o and o[0].type == X.X86_OP_REG and o[0].reg == rb and o[1].type == X.X86_OP_MEM \
                            and o[1].mem.base == X.X86_REG_RIP:
                        T = b.address + b.size + o[1].mem.disp - base; break
                    if o and o[0].type == X.X86_OP_REG and fam(b, o[0].reg) == fam(b, rb) and b.mnemonic not in ('cmp', 'test', 'push', 'bt'): break
                    if b.mnemonic in ('call',) and fam(b, rb) in ('a', 'c', 'd', 'si', 'di', '8', '9', '10', '11'): break   # a call clobbers it
                if T is None: continue
                for e in range(bound or 256):
                    if not 0 <= T + 4 * e <= len(self.pe.img) - 4: break
                    t = (T + struct.unpack_from('<i', self.pe.img, T + 4 * e)[0]) & 0xffffffff
                    if not self.in_code(t) or abs(t - r) > 0x10000: break
                    out.add(t); self.cases.add(t)
            return out

        def stride_targets(self):
            """glibc's SSSE3 memmove/memcpy jump to one of 16 copy loops laid out at a fixed stride, one per source
            misalignment, with no table at all:
                 lea r9, [rip + X]; and ecx, 0xf; shl ecx, 6; add rcx, r9; jmp rcx             (X + 64 * k)
                 shl ecx, 5; lea r8d, [rcx + rcx*2]; lea rdx, [rip + X]; add rdx, r8; jmp rdx   (X + 96 * k)
            The index is the low 4 bits of an address difference, so 16 targets (fewer when an `and` says so)."""
            out, ins, base = set(), self.insns, self.pe.base
            order = sorted(ins)
            fam = lambda i, rg: re.sub(r'^[re]|[xlhdwb]$|[dwb]$', '', i.reg_name(rg)) if rg else ''   # rcx, ecx, cl -> c
            for k, r in enumerate(order):
                i = ins[r]
                if L.flow_mn(i.mnemonic) != 'jmp' or i.operands[0].type != X.X86_OP_REG: continue
                back = [ins[order[j]] for j in range(k - 1, max(-1, k - 8), -1)]
                if not back or back[0].mnemonic != 'add' or back[0].operands[1].type != X.X86_OP_REG: continue
                a0, a1 = back[0].operands[0].reg, back[0].operands[1].reg
                if a0 != i.operands[0].reg: continue
                B = idx = None; stride = mult = 0; n = 16
                for j, b in enumerate(back[1:]):
                    if b.mnemonic in ('ret', 'call') or L.flow_mn(b.mnemonic) == 'jmp': back = back[:j + 1]; break
                for b in back[1:]:                    # the base first: the shift can come before or after its lea
                    o = b.operands
                    if b.mnemonic == 'lea' and o[0].type == X.X86_OP_REG and o[1].type == X.X86_OP_MEM \
                            and o[1].mem.base == X.X86_REG_RIP and o[0].reg in (a0, a1):
                        B = b.address + b.size + o[1].mem.disp - base; idx = a1 if o[0].reg == a0 else a0; break
                for b in back[1:] if B is not None else ():
                    o = b.operands
                    if not o or o[0].type != X.X86_OP_REG: continue
                    if fam(b, o[0].reg) == fam(i, idx):
                        if b.mnemonic == 'lea' and o[1].type == X.X86_OP_MEM and o[1].mem.base == o[1].mem.index and o[1].mem.scale == 2 \
                                and not o[1].mem.disp:
                            mult = 3; idx = o[1].mem.base
                        elif b.mnemonic == 'shl' and o[1].type == X.X86_OP_IMM and not stride: stride = 1 << o[1].imm
                        elif b.mnemonic == 'and' and o[1].type == X.X86_OP_IMM and 0 < o[1].imm < 16: n = o[1].imm + 1
                if B is None or not stride: continue
                stride *= mult or 1
                for e in range(n):
                    t = B + stride * e
                    if not self.in_code(t): break
                    out.add(t); self.cases.add(t)
            return out

    class _Mem:
        def __init__(self, m, **kw): self._m, self._kw = m, kw
        def __getattr__(self, k): return self._kw[k] if k in self._kw else getattr(self._m, k)

    class _Op:
        def __init__(self, op, mem): self._op, self.mem = op, mem
        def __getattr__(self, k): return getattr(self._op, k)

    class LinuxLifter(L.Lifter):
        """the 64-bit lifter with the Linux ABI's two differences from Windows': `syscall` is a call into the Linux
        layer (linux/lx_sys.c), and the thread pointer is fs: (Windows' is gs:). Plus, for a fixed-address program, a
        32-bit immediate that names an address in the image moves with it."""

        def __init__(self, rw):
            super().__init__(rw, 64)
            # precise mode (the shared lifter's default) stores the registers and the instruction's address in cpu_t
            # before each access that can fault: a SIGSEGV handler then gets the exact mcontext (linux/lx_sig.c)

        def leaders(self):
            L_ = super().leaders()
            for rva, i in self.rw.insns.items():
                if L.flow_mn(i.mnemonic) == 'syscall':
                    L_.add(rva)                       # a SA_RESTART handler re-runs the syscall instruction itself
                    if rva + i.size in self.rw.insns:
                        L_.add(rva + i.size)          # a clone child, and a signal frame's return, start after it
            return L_

        RESUME_AFTER = ('div', 'idiv', 'int3', 'ud2')

        def block(self, start):
            """the shared lifter's block, plus a resume table: rt_sigreturn may send the program back to any
            instruction that can fault (retry the access) or the one after it (skip it), and to a division. On
            entry with LX_RESUME(c) set, the block jumps to that instruction's label with every register loaded from
            cpu_t (the frame's values); a normal entry pays one load and a branch not taken."""
            txt = super().block(start)
            ins, pts, r, prev = self.rw.insns, [], start, False
            while True:
                i = ins[r]; nxt = r + i.size; m = L.flow_mn(i.mnemonic)
                if r != start and (prev or self.faults(i) or m in ('div', 'idiv')): pts.append(i.address)
                prev = self.faults(i) or m in self.RESUME_AFTER
                if self.flow(i) or nxt in self.blocks or nxt not in ins: break
                r = nxt
            cases = []
            for a in pts:
                anchor = f'    /* {a:08x} '
                if txt.count(anchor) != 1: continue   # past an instruction that ended the block early
                txt = txt.replace(anchor, f'    a64r_{a:x}: __attribute__((unused));\n' + anchor)
                cases.append(f'case {a:#x}ull: goto a64r_{a:x};')
            lines = txt.split('\n')
            assert lines[0].startswith('void ') and lines[1].lstrip().startswith(self.LOAD[:20]), lines[:2]
            lines.insert(2, '    if (__builtin_expect(LX_RESUME(c) != 0, 0)) { uint64_t a64ra = LX_RESUME(c); LX_RESUME(c) = 0; '
                            f'switch (a64ra) {{ {" ".join(cases)} default: a64_trap(c, a64ra, 4); }} }}')
            return '\n'.join(lines)

        def ea(self, op, lea=False, insn=None):
            m = op.mem
            mv = getattr(self.rw, 'moved', None)
            if m.segment == X.X86_REG_FS:
                op = _Op(op, _Mem(m, segment=X.X86_REG_GS))       # the lifter's thread-pointer segment is c->fsbase
            elif mv and not m.base and not m.index and mv[0] - 0x1000 <= m.disp < mv[1]:
                op = _Op(op, _Mem(m, disp=m.disp + mv[2]))        # an absolute address in a fixed-address program
            return super().ea(op, lea, insn)

        def insn(self, rva, i):
            m = L.flow_mn(i.mnemonic)
            if L.opcode_byte(i) == 0x62:
                # EVEX (AVX-512): glibc's ifunc resolvers name these variants, so descent reaches them, but a64_cpuid
                # offers no AVX-512 and they are never chosen; one the shared lifter would half-translate (zmm has no
                # register slot) becomes a stop instead
                raise L.Unlifted(f'{i.mnemonic}: EVEX')
            if i.mnemonic in ('rdsspq', 'rdsspd', 'incsspq', 'incsspd'):
                # CET shadow-stack hints (libgcc's unwinder reads the shadow-stack pointer): on a CPU without CET they
                # are NOPs that leave the register as it was (0, set just before), which says "no shadow stack"
                self.cur = i
                return [], False
            if m == 'syscall':
                # nonzero: a signal frame was built or rt_sigreturn restored the registers; c->eip says where to go
                return [self.SYNC, f'if (lx_syscall(c, {self.gaddr(rva + i.size)})) {{ MUSTTAIL return a64_go(c); }}', self.RELOAD], False
            mv = getattr(self.rw, 'moved', None)
            if mv and i.mnemonic in ('mov', 'push') and i.operands[-1].type == X.X86_OP_IMM:
                o = i.operands; v = o[-1].imm & 0xffffffff
                if mv[0] - 0x1000 <= v < mv[1] and any(a0 <= v - (mv[0] - 0x1000) < a1 for a0, a1 in mv[3]):
                    # `mov edi, offset msg`: a 32-bit address can no longer hold it, so the full register gets it
                    # (a 32-bit write zero-extends on x86-64: the program saw the same value in the whole register)
                    if i.mnemonic == 'mov' and o[0].type == X.X86_OP_REG and o[0].size == 4:
                        self.cur = i
                        return [f'{self.names[self.rname(o[0])][0]} = {L.hx64(v + mv[2])};'], False
                    if i.mnemonic == 'push':
                        self.cur = i
                        return self.push(L.hx64(v + mv[2])), False
            return super().insn(rva, i)

        def emit(self, prefix, outdir, shard_blocks=4000):
            files = super().emit(prefix, outdir, shard_blocks)
            with open(os.path.join(outdir, f'{prefix}.h'), 'a') as f:
                f.write('#include "lx_cpu.h"\n')
            return files

    return DiscElf, LinuxLifter


LIFT_CACHE = os.environ.get('DAISY_LIFT_CACHE') or os.path.expanduser('~/Library/Caches/DAISY/linux-lift')
CFLAGS_LIFT = ['-O2', '-fno-strict-aliasing']


def lift_fingerprint():
    """what lifted code depends on besides the library's own bytes: the lifter, the headers the C includes, the code
    that finds and seeds it here, the compiler and its flags. A change to any of them is a different cache key."""
    import inspect
    h = hashlib.sha256()
    for p in [os.path.join(H, 'pe2mac', 'lift_a64.py'), os.path.join(H, 'linux', 'lx_cpu.h')] + \
             sorted(os.path.join(H, 'runtime', 'arm64', f) for f in os.listdir(os.path.join(H, 'runtime', 'arm64')) if f.endswith('.h')):
        h.update(open(p, 'rb').read())
    for f in (lift_classes, eh_targets, Elf, Module, Link):
        h.update(inspect.getsource(f).encode())
    h.update(subprocess.run(['clang', '--version'], capture_output=True, text=True).stdout.encode())
    h.update(' '.join(CFLAGS_LIFT).encode())
    return h.hexdigest()


# ---------------------------------------------------------------- the userland kit a package does not carry (D2 1a)
# A Linux program links glibc, libgcc and libstdc++ from the system it runs on; a download rarely carries them. These
# are Debian 13's (trixie) runtime packages, pinned by SHA-256 (and SHA-1, snapshot.debian.org's permanent address for
# a file), fetched once into the user's cache and unpacked there. Licences: glibc LGPL-2.1+, libgcc and libstdc++ GPL-3
# with the GCC Runtime Library Exception; the sources are Debian's packages of the same versions (docs/LINUX.md 2a).
USERLAND_X64 = (
    ('libc6_2.41-12+deb13u5_amd64.deb', 'pool/main/g/glibc/', 'b59b0625cd1a791375d40dab23a4d5d3d0641e3d0a773501becdc3725b7f99cf', '2814165ecd61dee3d64ca4dedfbe47fc9da5e3d1'),
    ('libgcc-s1_14.2.0-19_amd64.deb', 'pool/main/g/gcc-14/', '3c71917b490d1a17aed43196a2787a256ecf060526cdb20216a74bedc061b150', 'bdc0b54ff7f971ecd56ae54aea604d2ab0e47aaf'),
    ('libstdc++6_14.2.0-19_amd64.deb', 'pool/main/g/gcc-14/', 'ab1fa05837aa7a92aae748fd07a18a35f7d18bb4a71c4724fe2bbf0e32089de0', '88eff3277c2e74be3878264096b958aab6ed33dd'),
)
# the same packages for arm64 programs: the same versions from the same Debian 13 archive, SHA-256 as the arm64
# Packages index lists them (checked against the files), SHA-1 for snapshot.debian.org
USERLAND_A64 = (
    ('libc6_2.41-12+deb13u5_arm64.deb', 'pool/main/g/glibc/', '0966fc3da1a26cc57647c68b5736f791b6e7eb498173a7993f63b6c89b4ed4f5', '0211eeeed5b5ca90c8c47ed06e22e557a82795d2'),
    ('libgcc-s1_14.2.0-19_arm64.deb', 'pool/main/g/gcc-14/', '1108bc87879833d6d9a145f22a4a15cddb34e065b4b5f4b97bee586adbac2851', '8f3629cf95590aa5492ea87bbfd3ae785c99ebf3'),
    ('libstdc++6_14.2.0-19_arm64.deb', 'pool/main/g/gcc-14/', '6669b0c52a2e7c6af9adfdabce3ff6e286065cdfbc7b85280862b5f799daebee', '4582e5523e677deab65d98eae40f56372f6dc456'),
)
# riscv64 and ppc64el: the same versions from the same Debian 13 archive, pinned the same way (SHA-256 as each
# machine's Packages index lists them, checked against the files; SHA-1 for snapshot.debian.org)
USERLAND_RV64 = (
    ('libc6_2.41-12+deb13u5_riscv64.deb', 'pool/main/g/glibc/', '107a6b5d327f81122549b1c5bfa9cfdea2532c4fddd9e0211a915bdfdf22d7f5', '55d9f581b0510fd601b0771854e7ac4fdf58dd80'),
    ('libgcc-s1_14.2.0-19_riscv64.deb', 'pool/main/g/gcc-14/', '16d3f9f534028615413d23f649e5d246baef48fe7db739ad564ef8b9a6e5587c', '4b19506525a0361f268e1399a50bf435191d16f6'),
    ('libstdc++6_14.2.0-19_riscv64.deb', 'pool/main/g/gcc-14/', 'f285313f34e0d8f65463c669fac8eb29760a3f3fd6459005dd3110cdd2b10fd7', '4018fa0ed0068da47f2c9427a0062f7948b497f9'),
)
USERLAND_PPC64 = (
    ('libc6_2.41-12+deb13u5_ppc64el.deb', 'pool/main/g/glibc/', '10f859561e413cd750d2027f7f2e6603ed507d4166494358027b372461c76d15', 'e048924685a8bdadeedf967c59ee7c8b9fe91475'),
    ('libgcc-s1_14.2.0-19_ppc64el.deb', 'pool/main/g/gcc-14/', '9fef01c88bc508ff05ff9ce5d0cc05de36798591e060b07749c3835616ed5696', '52bb552f44c5793b9294c82b817a69acec28e12a'),
    ('libstdc++6_14.2.0-19_ppc64el.deb', 'pool/main/g/gcc-14/', 'ee601ab87b7c7ac01f3d7be0fe2423f0ddc3a51b46d3331b4e9dff4110e6a8b9', '7a36d24fee10bbf726f8ad831d9275199cf7b57a'),
)
# mips64el left Debian with 13: its kit is Debian 12's (bookworm), pinned the same way
USERLAND_MIPS64 = (
    ('libc6_2.36-9+deb12u14_mips64el.deb', 'pool/main/g/glibc/', '316a6904b4775e6e0e82545c92ae7b955896ab5412125f873f27467d52e91046', '82d413c57eb76967a00ce5aa9106f990c758d0ee'),
    ('libgcc-s1_12.2.0-14+deb12u1_mips64el.deb', 'pool/main/g/gcc-12/', 'b7eae32a2617f29a602052f143fce4e0769011acf3dbe2f0945d500e8fd12923', 'b868f4ea0ed217953d57c055143280e8aea68c0a'),
    ('libstdc++6_12.2.0-14+deb12u1_mips64el.deb', 'pool/main/g/gcc-12/', '4150ac3ed907e39e57970ac1e96af062e09b66cf71f5ad79e8fd31b98c051f01', 'bbf1f3bc108f95b1d14af36cf4ea0ccec0449131'),
)
# the headers the Mac-library bridges read their C API from (BRIDGES 'headers': SDL2, GL/GLX/EGL/KHR, X11 and its
# extensions, xcb, ALSA, PulseAudio, Vulkan) with libc6-dev and linux-libc-dev beneath them, Debian 13's, pinned the same
# way: a converted .deb that needs SDL2 builds on a Mac that has none of them
BRIDGE_DEV_AMD64 = (
    ('libsdl2-dev_2.32.4+dfsg-1_amd64.deb', 'pool/main/libs/libsdl2/', '277dc6373473df2079ed44ac8661575b97b39fa263bfa424b0324c1501d21413', '805c6679b3c50bb6eb424737e8b86fd20a93cc13'),
    ('libgl-dev_1.7.0-1+b2_amd64.deb', 'pool/main/libg/libglvnd/', '2c5044a44bc7cd7a196d554ca6ff78ae0358fbb98b7d2cce49176bdc6a816fe4', 'f4c9e3789ae9d45358c8fdf972aaa1130ae88971'),
    ('libegl-dev_1.7.0-1+b2_amd64.deb', 'pool/main/libg/libglvnd/', '97fcfff08a5de0a510066d55260a30fbd3ccbd87da6c2f317e6efe17566b9f5a', '0c6e1fa6156fe6514654042d8511022c31f16367'),
    ('libglx-dev_1.7.0-1+b2_amd64.deb', 'pool/main/libg/libglvnd/', '93d456321c07009491b942783db8c57065b616db713ef5f6a0c629ca078c4ea0', 'c3851975e95136e5d10ec9626d96a9dd283cf901'),
    ('mesa-common-dev_25.0.7-2+deb13u1_amd64.deb', 'pool/main/m/mesa/', 'c4093979dd1538882de4e6a5d4a042f26e72bcc06b6a0b364a1af3aa195aca88', '984a6674fc45edeeebcbe2566ce8765c76e8a55d'),
    ('x11proto-dev_2024.1-1_all.deb', 'pool/main/x/xorgproto/', '6a6764500eb8171d3cd6d793c09902974f8ea87bd20c68d9eac5f1eeaf3fc407', '88cfc604a8675a9b06a8f6aa6dcea9e0ea7e3c8b'),
    ('libx11-dev_1.8.12-1_amd64.deb', 'pool/main/libx/libx11/', '530de60c9c6dadd997ae7d74eca2a41b25e849373a5ad5dcdb619aa05713d6e0', '30684de0b6369426e4e30bc9ec2c7e29078c9ab3'),
    ('libxext-dev_1.3.4-1+b3_amd64.deb', 'pool/main/libx/libxext/', 'e6bd898976d762a6955ec465870e7f12a3b149f4c5b231b0687e293ed5726532', 'ac2fa3941988d9224f232bcf920d47eedc565061'),
    ('libxi-dev_1.8.2-1_amd64.deb', 'pool/main/libx/libxi/', 'be3ca6202327858845aa0a8d70374b08dae5c89250ad8997256e02b2833501d3', '915b804b160702a62bf37247f444451eb5f75123'),
    ('libxrandr-dev_1.5.4-1+b3_amd64.deb', 'pool/main/libx/libxrandr/', 'e408e4f8c77135725e9055d445635587225839a929d348c04b85adfa84bdefb1', '72a4df11bf416e9a6e02ef30b52c1a15bac1db63'),
    ('libxrender-dev_0.9.12-1_amd64.deb', 'pool/main/libx/libxrender/', '55121741c44e03cbeb03dabb5721ded1341c987f055d7cae991de7431c9edfa6', '2adfb70ff30434aa822b177572b90a75f3e4ee3b'),
    ('libxcb1-dev_1.17.0-2+b1_amd64.deb', 'pool/main/libx/libxcb/', '669949f8d5dff76616630d839b9047b76af553c62c376458094bd759f8fdb903', 'e4df51bbd5a1641844c9f553d4b13cd0a61f9816'),
    ('libasound2-dev_1.2.14-1+deb13u1_amd64.deb', 'pool/main/a/alsa-lib/', 'dfa8e8a133ef8704093d03464d86a3e86d26232baf1e3827aa030cb68c437e1c', '653de832457beb74a9f861619a26da5aca50e631'),
    ('libpulse-dev_17.0+dfsg1-2+b1_amd64.deb', 'pool/main/p/pulseaudio/', 'bcbd91aae55d1794f8fe8b1e766ec810173a6415b2165642bf756858e20ab7c4', '7163f6d2d0645b354ae88c209183cc70525eee99'),
    ('libvulkan-dev_1.4.309.0-1_amd64.deb', 'pool/main/v/vulkan-loader/', '8d329d465e16168afff58b1bd0dd6db46aac2cc3f56054a481b25a04e90b345a', '09c04436334bfe0e0223fecfc9b9d45c3899fa92'),
    ('libc6-dev_2.41-12+deb13u5_amd64.deb', 'pool/main/g/glibc/', '858f4d477cc39324f3c6582cdebcf38928fb385bb17b40518c77a7dccd296428', '7297d6a985e527f1a5d1283f74a99f5c3e59ed5a'),
    ('linux-libc-dev_6.12.107-1_all.deb', 'pool/main/l/linux/', 'dc68dd53c7356598d005866da0d19d7bd33af2a62971aced624cdf04492902b4', 'b10cb849084121247812039a0d80ff406c0f2235'),
)
BRIDGE_DEV_ARM64 = (
    ('libsdl2-dev_2.32.4+dfsg-1_arm64.deb', 'pool/main/libs/libsdl2/', '7def114ccf8fcbb67a2a326e7090ec0aa50074269e4e2108a23cf3328a3abc47', 'ad3f4cdf7eec548b2012929e3b6bde17be8c86e5'),
    ('libgl-dev_1.7.0-1+b2_arm64.deb', 'pool/main/libg/libglvnd/', '0597b9a8eb74e0f7b63772f659e3b539cb95d1483f00d9c97682ef81db42345a', '379efa87ba24961e8e36e3eb67d8c915b8ca0d3d'),
    ('libegl-dev_1.7.0-1+b2_arm64.deb', 'pool/main/libg/libglvnd/', '888639a18354093c289ed1de95e75f927fb6979a3433b733eb2e9d9a8347b02e', 'a584b45fe09f753f1225af33029c6afbd66ab891'),
    ('libglx-dev_1.7.0-1+b2_arm64.deb', 'pool/main/libg/libglvnd/', '2dd366ac2da670dba3dfc7ed9569ff8821c06c1eb71ab2456159dae2e7868466', '5b5bfe77a1dc7f9ac051a0c30a55dcadece58be1'),
    ('mesa-common-dev_25.0.7-2+deb13u1_arm64.deb', 'pool/main/m/mesa/', '50a82b32f71ac2d4b5b1fad95b613b94673e1e871d7facb669eea39c726dd832', '0d927aa5fd7fec3083235e39b87b9ec240ab58f1'),
    ('x11proto-dev_2024.1-1_all.deb', 'pool/main/x/xorgproto/', '6a6764500eb8171d3cd6d793c09902974f8ea87bd20c68d9eac5f1eeaf3fc407', '88cfc604a8675a9b06a8f6aa6dcea9e0ea7e3c8b'),
    ('libx11-dev_1.8.12-1_arm64.deb', 'pool/main/libx/libx11/', '147ce590c806ed92d26fa8eaf74f2021043afcb2a828bfc72c4bca2d15df4131', 'c195120609dcf725e18d19b3e32679257e4e8a99'),
    ('libxext-dev_1.3.4-1+b3_arm64.deb', 'pool/main/libx/libxext/', '8e4334abc63d18cb9074aa4571c8fa4aa43fced729fa9c2137179864bb4dd0f9', '32a50cce8e24a1db3104806358c26bbb7c72141d'),
    ('libxi-dev_1.8.2-1_arm64.deb', 'pool/main/libx/libxi/', '1dc1fa7078d6bf8874c64d33a4f568e2acd413e0eb2a15d54b3d134675f6619e', '70044bb581ee0ff41965cb81cc2fbb51cdc641a8'),
    ('libxrandr-dev_1.5.4-1+b3_arm64.deb', 'pool/main/libx/libxrandr/', 'd664c2210c38fd821cd4115e66411db6e02e0e42e684c04b274025f3a7150c54', '6dc789a20a8aa74456b6414606ad42835159219c'),
    ('libxrender-dev_0.9.12-1_arm64.deb', 'pool/main/libx/libxrender/', 'dc1434f847bb727248d6ef219acd814c0b3fe0f846bf7db08320c18e34d09adb', '47038a49d227c75840b10325bcaa3a9ca4b6560d'),
    ('libxcb1-dev_1.17.0-2+b1_arm64.deb', 'pool/main/libx/libxcb/', '0a9a765046310884153ccf124c9dde25766274d6ce3edb1cb908a156d9613488', '014dd84e23eadd6b02a80b3b2572a3f0c60996f8'),
    ('libasound2-dev_1.2.14-1+deb13u1_arm64.deb', 'pool/main/a/alsa-lib/', 'fd28b8f24feac0a6f1d3e3181ea097741d3f291f95c193bffa179a28dca3b612', 'c46712b3db3fa5a8214eb841ac1b2eafe829210c'),
    ('libpulse-dev_17.0+dfsg1-2+b1_arm64.deb', 'pool/main/p/pulseaudio/', '6c6f69b2e021e82fb51bf8000d1ac8799a2511e81f39a93d8f6b43fb90ec4d0f', 'f5ddfd7b3aed6faf0d8eba2b18534e5a4a084d46'),
    ('libvulkan-dev_1.4.309.0-1_arm64.deb', 'pool/main/v/vulkan-loader/', '3244f0422d3c5cf14f5d13bc48a0cae7786d94ea0ceff22414c094388666e70d', '7591d27cc48711fc9a6f6f62b994dfb2821c9293'),
    ('libc6-dev_2.41-12+deb13u5_arm64.deb', 'pool/main/g/glibc/', 'ff13ef61799ef4a9526a9e9568a8b91311f25f4211ea2ab1dd63028c000b0451', 'dbb2e6e6523840424b304bd23d65c2560d73ad64'),
    ('linux-libc-dev_6.12.107-1_all.deb', 'pool/main/l/linux/', 'dc68dd53c7356598d005866da0d19d7bd33af2a62971aced624cdf04492902b4', 'b10cb849084121247812039a0d80ff406c0f2235'),
)
USERLAND = {'x86_64': USERLAND_X64 + BRIDGE_DEV_AMD64, 'arm64': USERLAND_A64 + BRIDGE_DEV_ARM64, 'riscv64': USERLAND_RV64, 'ppc64le': USERLAND_PPC64, 'mips64el': USERLAND_MIPS64}
# the headers, start files and libgcc a test program for arm64 Linux is compiled against (tests/linux-a64/glibc, the
# proof): pinned the same way, never part of a converted program
A64_DEV = (
    ('libc6-dev_2.41-12+deb13u5_arm64.deb', 'pool/main/g/glibc/', 'ff13ef61799ef4a9526a9e9568a8b91311f25f4211ea2ab1dd63028c000b0451', 'dbb2e6e6523840424b304bd23d65c2560d73ad64'),
    ('libgcc-14-dev_14.2.0-19_arm64.deb', 'pool/main/g/gcc-14/', '64b8ebc7182a69aa9525df6eab5e7eb849b947e350d821549f8a8a3e9b19e5ba', '281cc6541ccd92caca0dfc9c5532620d3adf4af9'),
    ('linux-libc-dev_6.12.117-1_all.deb', 'pool/main/l/linux/', '8b4848725a2705e5b1612f2135c44300716690ba762368ab87df127e9a5ed416', '70a24f2faafa6d008249156b7ec085e6a5740c49'),
)
# the proofs' headers, start files and static libc for riscv64 and ppc64el (tests/linux-rv64, tests/linux-ppc64)
RV64_DEV = (
    ('libc6-dev_2.41-12+deb13u5_riscv64.deb', 'pool/main/g/glibc/', '2dc323eca5898a6792e6e41779f50d317f0e919da1856c5d9b306142b53fe3e7', 'f28dc028eaa33c1f630e522d4d8e7655b25f8014'),
    ('libgcc-14-dev_14.2.0-19_riscv64.deb', 'pool/main/g/gcc-14/', 'd7811e6b1984251d786b2ca938ae7f21fdf9d0d8364f0bd85b1d87bf17e82db5', '1ea57ca90106073dbdba073604199bbb8a426be2'),
) + A64_DEV[2:]
PPC64_DEV = (
    ('libc6-dev_2.41-12+deb13u5_ppc64el.deb', 'pool/main/g/glibc/', '7dd33f1557fe7f88b2a8bdd03cdec44935b640835e0c97cf293f890704b1f50d', '9447f1a83c9f535232f30bdd90215de6da68a9df'),
    ('libgcc-14-dev_14.2.0-19_ppc64el.deb', 'pool/main/g/gcc-14/', '8e47abc40fe731fa380d3226fbdfda100274035d7295cf94fd86ea729e4edaea', '8a53e02f59256e0e0b917ebcef9c05480c523f01'),
) + A64_DEV[2:]
MIPS64_DEV = (
    ('libc6-dev_2.36-9+deb12u14_mips64el.deb', 'pool/main/g/glibc/', 'f0d0ea27a4e5eef72010df0330ca3299b70b702a685c8ad197f2fc421f33f425', 'cb0ee4fdd3f502cdb39fb31fc28f9af16541fdc5'),
    ('libgcc-12-dev_12.2.0-14+deb12u1_mips64el.deb', 'pool/main/g/gcc-12/', '94aba9432214387ab343a723ad12835cc9d4bb851da80c077df8c3d41353c791', '6939635a0f0aed3e5d57f6c6e5e720f1ef2fa0ef'),
) + A64_DEV[2:]
A64_SYSROOT = os.environ.get('DAISY_A64_SYSROOT') or os.path.expanduser('~/Library/Caches/DAISY/linux-kit/debian13-arm64-dev')


def a64_sysroot(where=None, fetch=None):
    """an aarch64 Linux sysroot for building test programs: the arm64 userland kit plus A64_DEV, with Debian's merged
    /lib -> usr/lib"""
    where = userland_kit(where or A64_SYSROOT, fetch, 'arm64', USERLAND_A64 + A64_DEV)
    if not os.path.lexists(os.path.join(where, 'lib')): os.symlink('usr/lib', os.path.join(where, 'lib'))
    return where
def glift_sysroot(mach, where=None, fetch=None):
    """a riscv64 or ppc64le Linux sysroot for building the glibc proof's programs: the userland kit plus the machine's
    development packages, with Debian's merged /lib -> usr/lib (and /lib64 -> usr/lib64, where ppc64el keeps ld64.so.2)"""
    dev = {'riscv64': RV64_DEV, 'ppc64le': PPC64_DEV, 'mips64el': MIPS64_DEV, 'mipsel': MIPSEL_DEV + A64_DEV[2:]}[mach]
    where = userland_kit(where or os.path.expanduser(f'~/Library/Caches/DAISY/linux-kit/debian13-{mach}-dev'), fetch, mach, USERLAND[mach] + dev)
    for ln, to in (('lib', 'usr/lib'), ('lib64', 'usr/lib64')):
        if not os.path.lexists(os.path.join(where, ln)): os.symlink(to, os.path.join(where, ln))
    return where
KIT_DIR = os.environ.get('DAISY_LINUX_KIT') or os.path.expanduser('~/Library/Caches/DAISY/linux-kit/debian13')
KIT_DIR_A64 = os.environ.get('DAISY_LINUX_KIT_A64') or os.path.expanduser('~/Library/Caches/DAISY/linux-kit/debian13-arm64')
KIT_DIRS = {'arm64': KIT_DIR_A64,
            'riscv64': os.environ.get('DAISY_LINUX_KIT_RV64') or os.path.expanduser('~/Library/Caches/DAISY/linux-kit/debian13-riscv64'),
            'ppc64le': os.environ.get('DAISY_LINUX_KIT_PPC64') or os.path.expanduser('~/Library/Caches/DAISY/linux-kit/debian13-ppc64el'),
            'mips64el': os.environ.get('DAISY_LINUX_KIT_MIPS64') or os.path.expanduser('~/Library/Caches/DAISY/linux-kit/debian12-mips64el')}


def userland_kit(where=None, fetch=None, mach='x86_64', pkgs=None):
    """the unpacked userland kit (a Linux "/" holding the USERLAND packages of that machine, or USERLAND32's for an
    i386 program), fetched and checked on first use; fetch(url) -> bytes is for the selftest; pkgs: another pinned list
    (USERLAND32, or the arm64 proof's headers)"""
    import urllib.request
    pkgs = pkgs or USERLAND[mach]
    where = where or (KIT_DIR32 if pkgs is USERLAND32 else KIT_DIRS.get(mach, KIT_DIR)); done = os.path.join(where, '.daisy-kit')
    want = '\n'.join(f for f, _, _, _ in pkgs)
    if os.path.exists(done) and open(done).read() == want: return where
    def get(url):
        with urllib.request.urlopen(urllib.request.Request(url, headers={'User-Agent': 'DAISY'}), timeout=120) as r: return r.read()
    fetch = fetch or get
    os.makedirs(where, exist_ok=True)
    for f, pool, sha256, sha1 in pkgs:
        data, tried = None, []
        for url in (f'https://deb.debian.org/debian/{pool}{f}', f'https://snapshot.debian.org/file/{sha1}'):
            try: b = fetch(url)
            except Exception as e: tried.append(f'{url}: {e}'); continue
            if hashlib.sha256(b).hexdigest() == sha256: data = b; break
            tried.append(f'{url}: not the pinned file (SHA-256 differs)')
        if data is None: raise SystemExit(f'elf2mac: the Linux userland kit could not be fetched: {f} ({"; ".join(tried)})')
        t = tempfile.mkdtemp(prefix='daisy-kit.')
        try:
            deb = os.path.join(t, f); open(deb, 'wb').write(data)
            r = unpack(deb, os.path.join(t, 'root'))
            shutil.copytree(r['root'], where, symlinks=True, dirs_exist_ok=True)
        finally: shutil.rmtree(t, ignore_errors=True)
        print(f'elf2mac: userland kit: {f} fetched and checked')
    open(done, 'w').write(want); return where


# ---------------------------------------------------------------- Linux plug-ins (linux/plug/lxplug.c)
def plugscan(path):
    """the Linux VST 2 plug-ins below path: x86-64 ELF shared objects that export VSTPluginMain"""
    files = [path] if os.path.isfile(path) else [os.path.join(t, f) for t, _, fs in os.walk(path) for f in sorted(fs)]
    out = []
    for p in files:
        if os.path.islink(p) or not os.path.isfile(p) or os.path.getsize(p) > (512 << 20): continue
        try:
            with open(p, 'rb') as h: hd = h.read(20)
            if hd[:4] != b'\x7fELF' or hd[4] != 2 or struct.unpack_from('<HH', hd, 16) != (3, 62): continue
            if b'VSTPluginMain\x00' in open(p, 'rb').read(): out.append(p)
        except OSError: continue
    return out


def plugslot(helper, so_name, out):
    """a copy of the prebuilt Linux plug-in helper with the plug-in's file name in its slot"""
    b = bytearray(open(helper, 'rb').read()); mark = b'DAISY-LXPLUG-SLOT\x00'; k = b.find(mark)
    nm = so_name.encode()
    if k < 0 or b.find(mark, k + 1) >= 0: raise SystemExit(f'elf2mac: {helper} has no single plug-in slot')
    if len(nm) >= 256 or b'/' in nm: raise SystemExit(f'elf2mac: plug-in file name {so_name!r} does not fit the slot')
    if any(b[k + len(mark):k + 256]): raise SystemExit(f'elf2mac: {helper}: the slot is not 256 bytes of data')
    b[k:k + 256] = nm + bytes(256 - len(nm)); open(out, 'wb').write(b); os.chmod(out, 0o755)


def build(elf, out, name=None, arch='arm64', root=None, kit=None, dlopen=(), cache=True):
    """an x86-64 Linux program -> a native Mac program at <out>/<name>: static as it is, dynamic linked at build time
    with the libraries its DT_NEEDED names, found in root (the unpacked package; default: the program's folder) and
    then kit (the Linux userland kit); a glibc set's kit libraries come from the lift cache when they were lifted before"""
    # The lifted program is C (lift_a64.py) over portable runtime headers: compiled for this Mac's processor. On an
    # Intel Mac the same C is compiled for x86-64 (the Linux system calls and libraries are still rewritten onto the
    # Mac's, nothing runs the Linux code as it was)
    with open(elf, 'rb') as h: hd0 = h.read(20)
    if hd0[:4] == b'\x7fELF' and len(hd0) >= 20 and hd0[5] == 2:
        raise SystemExit(f'elf2mac: {elf}: ' + big_endian_elf(open(elf, 'rb').read(64), elf)['route'])
    if hd0[:4] == b'\x7fELF' and len(hd0) >= 20 and hd0[4] == 2 and struct.unpack_from('<H', hd0, 18)[0] in LIFT_ISA:
        return build_a64(elf, out, name, arch, root, kit, dlopen, cache)   # arm64, riscv64, ppc64le: lifted per slice
    if arch not in ('arm64', 'x86_64'):
        raise SystemExit(f'elf2mac: --arch {arch}: arm64 or x86_64')
    with open(elf, 'rb') as h: h0 = h.read(20)
    if h0[:4] == b'\x7fELF' and h0[4] == 1 and struct.unpack_from('<H', h0, 18)[0] == 3:
        return build32(elf, out, name, arch, root, kit, dlopen, cache)   # i386: the 32-bit lifter (docs/LINUX.md 8b)
    if h0[:4] == b'\x7fELF' and h0[4] == 1 and struct.unpack_from('<H', h0, 18)[0] == 40:
        return build_arm(elf, out, name, arch, root, kit, dlopen, cache)   # 32-bit ARM: la32 (docs/LINUX.md 8d)
    if h0[:4] == b'\x7fELF' and h0[4] == 1 and struct.unpack_from('<H', h0, 18)[0] == 8:
        return build_mipsel(elf, out, name, arch, root, kit, dlopen, cache)   # o32 MIPS: glift in window mode (1c)
    name = name or os.path.basename(elf)
    out = os.path.abspath(out); src = os.path.join(out, 'src'); shutil.rmtree(src, ignore_errors=True); os.makedirs(src)
    DiscElf, LinuxLifter = lift_classes()
    with open(elf, 'rb') as h: hd = h.read(1 << 20)
    dyn = any(p['type'] == PT_INTERP for p in Elf(hd, elf, end_only=True).phdrs)
    try: link = Link(elf, root, kit, dlopen, work=os.path.join(src, 'work')) if dyn else None
    except SystemExit as ex:
        # glibc and the GCC runtime the package does not carry, or the headers a bridge reads (SDL2's): the pinned
        # userland kit, then the same link again
        if kit or not ('come from the Linux userland kit' in str(ex) or 'headers' in str(ex) and 'in the kit' in str(ex)): raise
        kit = userland_kit(); print(f'elf2mac: glibc from the userland kit ({kit})')
        link = Link(elf, root, kit, dlopen, work=os.path.join(src, 'work'))
    if link:
        print(f'linked: {", ".join(f"{m.name} at {m.bias + m.lo:#x}" for m in link.mods)}; init order {link.init_order}; '
              f'{len(link.inits)} start-up functions, {len(link.irel)} IRELATIVE, TLS {link.tls_size} bytes in {len(link.tls)} modules')
        for n, why in link.dlopened: print(f'  dlopen: {n} ({why})')
        for w, ns in lib_sources(link, link.root, link.roots[1] if len(link.roots) > 1 else None).items(): print(f'  from {w}: {", ".join(ns)}')
        for n, why_a, nsym in link.absent: print(f'  absent: {n}: {why_a}; its {nsym} functions answer 0')
        for n, what, nfun, nref in link.bridged: print(f'  bridged: {n} -> the Mac\'s {what} ({nfun} functions, {nref} refused by name: variadic, structures by value)')
        # the Mac libraries behind them that DAISY.app carries in its Frameworks: from the pinned cache for a build
        # outside the app (lx_bridge.c looks there too)
        if not os.environ.get('DAISY_NO_MAC_LIBS'): mac_libs_soft({what for _, what, _, _ in link.bridged})
        for k, v in sorted(link.problems.items()):
            print(f'  PROBLEM {k}: {len(v)}: ' + ', '.join(map(str, v[:12])))
    inc = ['-I', os.path.join(H, 'runtime', 'arm64'), '-I', os.path.join(H, 'linux')]
    # no build-machine paths in the program (debug info and __FILE__ name the folders relative to these)
    pm = [f'-ffile-prefix-map={out}=.', f'-ffile-prefix-map={H}=daisy']
    cc = ['clang', '-arch', arch, '-mmacosx-version-min=14.4', '-c', '-Wno-everything'] + pm + inc

    def compile_(f, opt, extra=()):
        o = f[:-2] + '.o'
        r = subprocess.run(cc + list(extra) + opt + [f, '-o', o], capture_output=True, text=True)
        if r.returncode: raise SystemExit(f'elf2mac: compile {os.path.basename(f)}:\n{r.stderr[-2000:]}')
        return o

    fp = lift_fingerprint() if link and cache else None
    lifted, prefixes, pe, reused, t_lift = [], [], None, [], time.time()
    for prefix, mods, cacheable in (link.units() if link else [('lxa', None, False)]):
        prefixes.append(prefix)
        udir = os.path.join(src, prefix); os.makedirs(udir)
        cdir = None
        if cacheable and fp:
            m = mods[0]
            # the key covers what discovery starts from (the link's seeds inside this module: its own symbols and the
            # relocation targets every module gives it), as build_a64's and the mipsel route's cover what it found: a
            # unit lifted without an entry another program's link gives it is never served for that program
            lo_, hi_ = m.lo + m.bias - LX_BASE, m.hi + m.bias - LX_BASE
            disc = hashlib.sha256(' '.join(map(str, sorted(x for x in link.seeds if lo_ <= x < hi_))).encode()).hexdigest()
            cdir = os.path.join(LIFT_CACHE, hashlib.sha256(f'{fp} {arch} {disc} {hashlib.sha256(m.e.b).hexdigest()} {m.slot:#x}'.encode()).hexdigest()[:32])
        elif link and fp and mods:
            # the program's own unit (it and the package's libraries, placed for this program): cached too, so a
            # conversion again after a change to the Linux layer alone (linux/*.c, the X11 layer: compiled apart from
            # the lifted code) reuses it whole - minutes instead of the lift. Its key: every module's bytes and place,
            # discovery's starting points inside them, and the image those spans hold after the link's relocations
            # (what discovery reads pointers from)
            h = hashlib.sha256(f'{fp} {arch} program-unit'.encode())
            for m in mods:
                lo_, hi_ = m.lo + m.bias - LX_BASE, m.hi + m.bias - LX_BASE
                h.update(f' {m.name} {m.bias:#x} {hashlib.sha256(m.e.b).hexdigest()} '.encode())
                h.update(' '.join(map(str, sorted(x for x in link.seeds if lo_ <= x < hi_))).encode())
                h.update(hashlib.sha256(bytes(link.img[lo_:hi_])).digest())
            cdir = os.path.join(LIFT_CACHE, h.hexdigest()[:32])
        if cdir:
            meta = os.path.join(cdir, 'unit.json')
            if os.path.isfile(meta):
                info = json.load(open(meta))
                lifted += [os.path.join(cdir, f) for f in info['objects']]
                what_ = mods[0].name if len(mods) == 1 else f'unit {prefix} ({len(mods)} modules: {mods[0].name} and its package\'s libraries)'
                print(f'{what_}: lifted code from the cache ({info["instructions"]} instructions in {info["blocks"]} blocks, '
                      f'{len(info["objects"])} objects reused, not lifted again)')
                reused.append(prefix); continue
        t0 = time.time()
        only = [(m.lo + m.bias - LX_BASE, m.hi + m.bias - LX_BASE) for m in mods] if link else None
        rw = DiscElf(link or elf, LX_BASE, only=only); rw.discover()
        pe = rw.pe
        lf = LinuxLifter(rw)
        files = lf.emit(prefix, udir)
        bad = sum(len(v) for v in lf.unimpl.values())
        what = ', '.join(m.name for m in mods) if link else os.path.basename(elf)
        print(f'{what}: {rw.elf.kind() if not link else "unit " + prefix}, base {LX_BASE:#x}, {lf.stats["instructions"]} instructions in {lf.stats["blocks"]} blocks'
              + (f', moved {rw.moved_pointers} pointers' if hasattr(rw, 'moved_pointers') else '')
              + (f', {bad} not lifted: ' + ', '.join(f'{k} x{len(v)}' for k, v in sorted(lf.unimpl.items(), key=lambda kv: -len(kv[1]))[:8]) if bad else ''))
        for k, v in sorted(rw.problems.items()):
            if link and (k == 'unresolved' or k.startswith('relocation')): continue   # the link's, printed once above
            print(f'  PROBLEM {k}: {len(v)}')
        objs = [compile_(f, CFLAGS_LIFT, ['-I', udir]) for f in files]
        print(f'  {prefix}: lifted and compiled in {time.time() - t0:.0f} s')
        if cdir:
            # stored whole or not at all: a half-written entry would be taken for a good one by the next build
            tmp = cdir + f'.tmp{os.getpid()}'; shutil.rmtree(tmp, ignore_errors=True); os.makedirs(tmp)
            for o in objs: shutil.copyfile(o, os.path.join(tmp, os.path.basename(o)))
            json.dump(dict(module=mods[0].name, objects=[os.path.basename(o) for o in objs], instructions=lf.stats['instructions'],
                           blocks=lf.stats['blocks']), open(os.path.join(tmp, 'unit.json'), 'w'))
            shutil.rmtree(cdir, ignore_errors=True); os.makedirs(os.path.dirname(cdir), exist_ok=True); os.replace(tmp, cdir)
        lifted += objs
    if link: print(f'lift: {len(reused)} of {len(prefixes)} units reused from the cache, {len(prefixes) - len(reused)} lifted, in {time.time() - t_lift:.0f} s'
                   + (' (only the Linux layer is compiled and linked again)' if reused and len(reused) == len(prefixes) else ''))
    if pe is None: pe = link
    img = link.img if link else pe.img
    # the image as chunks (each module's own span; the slots between them stay unmapped zero pages at run time)
    chunks = [(m.lo + m.bias - LX_BASE, m.hi - m.lo) for m in link.mods] if link else [(0, pe.size)]
    with open(os.path.join(src, 'image.s'), 'w') as f:
        for k, (o, n) in enumerate(chunks):
            open(os.path.join(src, f'image{k}.bin'), 'wb').write(bytes(img[o:o + n]))
            f.write(f'.section __DATA,__lximg\n.p2align 14\n.globl _lx_chunk_{k}\n_lx_chunk_{k}:\n.incbin "image{k}.bin"\n')
        for k, m in enumerate(link.mods if link else ()):
            if not link.shipped(m): continue
            shutil.copyfile(m.path, os.path.join(src, f'file{k}.so'))
            f.write(f'.section __TEXT,__lxfiles\n.p2align 4\n.globl _lx_file_{k}\n_lx_file_{k}:\n.incbin "file{k}.so"\n')
    e = link.elf if link else pe.elf
    entry = (link.entry if link else pe.entry) + LX_BASE
    phdr = link.phdr if link else pe.phdr
    nm = json.dumps(name)
    size = link.size if link else pe.size
    with open(os.path.join(src, 'lx_image.c'), 'w') as f:
        f.write('/* generated by tools/elf2mac.py - do not edit */\n#include "lx.h"\n' + (link.c_tables() if link else '') +
                ''.join(f'extern const uint8_t lx_chunk_{k}[];\n' for k in range(len(chunks))) +
                'static const lx_chunk lx_chunks[] = {' + ', '.join(f'{{{o:#x}ull, {n:#x}ull, lx_chunk_{k}}}' for k, (o, n) in enumerate(chunks)) + '};\n' +
                ''.join(f'extern const a64_mod64 {p}_mod;\n' for p in prefixes) +
                'static const a64_mod64 *const lx_maps[] = {' + ', '.join(f'&{p}_mod' for p in prefixes) + '};\n' +
                f'const lx_image lx_img_desc = {{{LX_BASE:#x}ull, {size:#x}ull, {entry:#x}ull, '
                f'{(phdr + LX_BASE) if phdr is not None else 0:#x}ull, {e.phnum}, {e.phentsize}, {nm}, ' + ('&lx_link_desc' if link else '0') +
                f', {len(chunks)}, lx_chunks, {len(prefixes)}, lx_maps}};\n')
    for nm_ in ('lx_lift_begin', 'lx_lift_end'):
        with open(os.path.join(src, nm_ + '.c'), 'w') as f:
            f.write(f'__attribute__((used, noinline)) void {nm_}(void) {{ __asm__ volatile(""); }}\n')
    # link order is address order in __text: the markers bracket the lifted code
    objs = [compile_(os.path.join(src, 'lx_lift_begin.c'), ['-O1'])] + lifted + [compile_(os.path.join(src, 'lx_lift_end.c'), ['-O1'])]
    rt = os.path.join(src, 'rt'); os.makedirs(rt)
    for n in ('lx_rt.c', 'lx_sys.c', 'lx_sig.c', 'lx_bridge.c', 'lx_audio.c', 'lx_common.c'):
        shutil.copyfile(os.path.join(H, 'linux', n), os.path.join(rt, n))
        objs.append(compile_(os.path.join(rt, n), ['-O1']))
    # the X11 layer: its Xlib half is compiled with the kit's own X11 and GL headers (the structures programs read
    # through Xlib's macros are those), copied apart so the kit's C library headers stay out of a Mac compile
    xinc = os.path.join(src, 'x11inc')
    for r in (link.roots[1:] + link.roots[:1] if link else []):
        for sub in ('X11', 'GL', 'KHR', 'xcb'):
            p_ = os.path.join(r, 'usr', 'include', sub)
            if os.path.isdir(p_) and not os.path.isdir(os.path.join(xinc, sub)): shutil.copytree(p_, os.path.join(xinc, sub), symlinks=False)
    for n in ('lx_x11.c', 'lx_x11mac.m'):
        shutil.copyfile(os.path.join(H, 'linux', n), os.path.join(rt, n))
        objs.append(compile_(os.path.join(rt, n), ['-O1', '-fno-objc-arc'] + (['-I', xinc] if n.endswith('.c') and os.path.isdir(xinc) else [])))
    objs.append(compile_(os.path.join(src, 'lx_image.c'), ['-O1']))
    o = os.path.join(src, 'image.o')
    r = subprocess.run(['clang', '-arch', arch, '-mmacosx-version-min=14.4', '-c', 'image.s', '-o', o], cwd=src, capture_output=True, text=True)
    if r.returncode: raise SystemExit('elf2mac: image: ' + r.stderr[-1000:])
    objs.append(o)
    exe = os.path.join(out, name)
    fw = []   # AudioToolbox: lx_audio.c; Cocoa, QuartzCore, CoreText, OpenGL: the X11 layer
    for f_ in ('AudioToolbox', 'Cocoa', 'QuartzCore', 'CoreText', 'OpenGL'): fw += ['-framework', f_]
    r = subprocess.run(['clang', '-arch', arch, '-mmacosx-version-min=14.4', '-o', exe] + objs + fw, capture_output=True, text=True)
    if r.returncode: raise SystemExit('elf2mac: link: ' + r.stderr[-2000:])
    subprocess.run(['codesign', '-s', '-', '-f', exe], capture_output=True)
    print('built', exe)
    return exe


# ================================================================ the i386 route (docs/LINUX.md 8b)
# A 32-bit x86 Linux program is lifted with the 32-bit lifter (pe2mac/lift_a64.py, bits 32: the one the 32-bit Windows
# and Mac routes use) to C compiled for this Mac. Its memory is a 4 GB window (guest address x is pe2_mem + x), so every
# module sits at a 32-bit address and a fixed-address program at its own: nothing in it moves. The Linux i386 ABI is the
# runtime's (linux/lx32_*.c): int 0x80 system calls with i386 numbers and structure layouts, %gs as the thread pointer
# (set_thread_area), i386 signal frames.
I386_PIE_AT = 0x56555000     # where Linux puts an i386 PIE; a static-pie goes there too
I386_LIB_AT = 0x60000000     # the package's own libraries, one after another on 1 MB boundaries
I386_KIT_AT = 0xe0000000     # the userland kit's libraries in fixed slots (the lift cache: KIT_SLOTS32)
I386_TOP = 0xf0000000        # nothing of the image may reach here: the runtime keeps the stack and its stubs above
LIBDIRS32 = ('lib/i386-linux-gnu', 'usr/lib/i386-linux-gnu', 'lib32', 'usr/lib32', 'lib', 'usr/lib', 'usr/local/lib')
GLIBC_SET32 = ('libc.so', 'libm.so', 'libpthread.so', 'libdl.so', 'librt.so', 'ld-linux.so.2', 'libstdc++.so', 'libgcc_s.so')
# (name, MB): sizes measured on Debian 13's i386 libraries with room to grow (libc 2.24 MB, libstdc++ 2.41 MB)
KIT_SLOTS32 = (('ld-linux.so.2', 1), ('libc.so.6', 4), ('libm.so.6', 2), ('libgcc_s.so.1', 1), ('libstdc++.so.6', 4),
               ('libpthread.so.0', 1), ('libdl.so.2', 1), ('librt.so.1', 1), ('libresolv.so.2', 1), ('libutil.so.1', 1),
               ('libanl.so.1', 1), ('libnss_files.so.2', 1), ('libnss_dns.so.2', 1))
# the i386 userland kit: the same Debian 13 versions as USERLAND, i386 builds, pinned the same way (SHA-256, SHA-1)
USERLAND32 = (
    ('libc6_2.41-12+deb13u5_i386.deb', 'pool/main/g/glibc/', '8b29b5d68814a9dd4cbc37e2ddbae7cef608e54083a369e6545d7fcca76e813b', '756a0f0348f4de812deed96e1cc2581d3d67a961'),
    ('libgcc-s1_14.2.0-19_i386.deb', 'pool/main/g/gcc-14/', 'a4c71fd856d2a48a7505a087b4186e3cca23f94603c05e3fb7c799b27e72f761', '8519c5d8e7703579cf537f6608fd5127f6eab842'),
    ('libstdc++6_14.2.0-19_i386.deb', 'pool/main/g/gcc-14/', 'b6020260b92a97ac33ae58a73b16f3ab31fed7632e9b861f7cd5fc393facd6ed', '8778142c2ab11271ad9c9de696cdc93f4489aff5'),
)
KIT_DIR32 = os.environ.get('DAISY_LINUX_KIT32') or os.path.expanduser('~/Library/Caches/DAISY/linux-kit/debian13-i386')
# what the Mac's own libraries answer for an x86-64 program (BRIDGES) cannot be answered for an i386 one yet: those
# libraries hand back host pointers (a window, a surface's pixels) that a 32-bit program cannot hold, so every such
# object needs a copy or a handle inside the 4 GB window first
BRIDGE32_WHY = ('the Mac\'s own {lib} answers it only for 64-bit programs: a 32-bit program cannot hold the pointers '
                'it returns (docs/LINUX.md 8b, bridges for i386)')


def _span(e):
    loads = [p for p in e.phdrs if p['type'] == PT_LOAD]
    if not loads: raise SystemExit(f'{e.path}: no loadable segments')
    return loads, min(p['vaddr'] for p in loads) & ~0xfff, (max(p['vaddr'] + p['memsz'] for p in loads) + 0xfff) & ~0xfff


def _mod_bytes(e, loads, lo, hi):
    """a module's span as it sits in memory before anything runs: file bytes where segments have them, zeroes elsewhere"""
    b = bytearray(hi - lo)
    for p in loads:
        r = p['vaddr'] - lo; b[r:r + p['filesz']] = e.b[p['offset']:p['offset'] + p['filesz']]
    return b


def _code_ranges(e, loads, bias):
    xs = [(s['addr'] + bias, s['addr'] + bias + s['size']) for s in e.shdrs if s['flags'] & 4 and s['flags'] & 2 and s['type'] == 1]
    return xs or [(p['vaddr'] + bias, p['vaddr'] + bias + p['memsz']) for p in loads if p['flags'] & 1]


def _got32(e):
    """the GOT address i386 PIC code is relative to (_GLOBAL_OFFSET_TABLE_: what ebx holds after the pc thunk and
    `add ebx, _GLOBAL_OFFSET_TABLE_ - .`), link-time: DT_PLTGOT, the symbol, .got.plt, .got - or None (Disc32 then
    reads it from the code)"""
    if DT_PLTGOT in e.dyn: return e.dyn[DT_PLTGOT][0]
    hit = next((v for n, v, _, _, _, shn in e.symbols('.symtab') if n == '_GLOBAL_OFFSET_TABLE_' and shn), None)
    if hit: return hit
    sec = e.section('.got.plt') or e.section('.got')
    return sec['addr'] if sec else None


def _seeds32(e, b, lo, bias, code, lookup=None):
    """(entries, functions) of one i386 module, guest addresses: function symbols, FDEs (each a whole function, swept
    linearly), landing pads, init/fini arrays and DT_INIT/DT_FINI, relocation targets (REL: the addend is the word in
    place, so a target is that word + bias), the lazy PLT entries a JMP_SLOT names before its first call, and with
    lookup (a linked set) what a symbol reference binds to. b: the module's bytes from lo (its link-time base)."""
    inside = lambda a: any(x <= a < y for x, y in code)
    word = lambda va: struct.unpack_from('<I', b, va - lo)[0] if 0 <= va - lo <= len(b) - 4 else None
    seeds, funcs = set(), []
    for nm, val, sz, typ, bind, shn in list(e.symbols('.symtab')) + list(e.symbols('.dynsym')):
        if typ in (2, 10) and val and shn:
            seeds.add(val + bias)
            if sz: funcs.append((val + bias, val + bias + sz))
    pads, fdes = eh_scan(e)
    seeds.update(p + bias for p in pads)
    for f0, f1 in fdes:
        seeds.add(f0 + bias); funcs.append((f0 + bias, f1 + bias))
    for t, s_ in ((DT_INIT_ARRAY, DT_INIT_ARRAYSZ), (DT_FINI_ARRAY, DT_FINI_ARRAYSZ), (DT_PREINIT_ARRAY, DT_PREINIT_ARRAYSZ)):
        if t in e.dyn and s_ in e.dyn:
            for k in range(e.dyn[s_][0] // 4):
                v = word(e.dyn[t][0] + 4 * k)
                if v not in (None, 0, 0xffffffff): seeds.add(v + (bias if e.type == 3 else 0))
    for t in (DT_INIT, DT_FINI):
        if t in e.dyn: seeds.add(e.dyn[t][0] + bias)
    if e.entry: seeds.add(e.entry + bias)
    m = Module.__new__(Module); m.e = e
    for off, t, si, _ in Module.rel32(m):
        if t in (R_386_RELATIVE, R_386_IRELATIVE, R_386_JMP_SLOT):
            v = word(off)
            if v is not None: seeds.add(v + bias)
        elif t in (R_386_32, R_386_GLOB_DAT) and si and lookup:
            hit = lookup(si)
            if hit: seeds.add(hit)
    return {s for s in seeds if inside(s)}, [(a, z) for a, z in funcs if inside(a)]


class ElfImage32:
    """a static i386 program (fixed-address or static-pie) in the 32-bit window: fixed-address at its own addresses,
    static-pie at I386_PIE_AT with its relocations left to its own start-up code (glibc's _dl_relocate_static_pie adds
    the load address to each REL word in place; adding it here too would add it twice). Guest addresses are window
    offsets, so base is 0 and an rva is a guest address."""

    def __init__(self, path):
        data = open(path, 'rb').read()
        self.elf = e = Elf(data, path); self.path = path
        if (e.cls, e.machine) != (32, 3): raise SystemExit(f'{path}: not an i386 ELF ({EM.get(e.machine, e.machine)}, {e.cls}-bit)')
        if e.interp: raise SystemExit(f'{path}: dynamically linked ({e.interp}): Link32')
        if e.type not in (2, 3): raise SystemExit(f'{path}: not a program ({e.kind()})')
        loads, lo, hi = _span(e)
        self.bias = 0 if e.type == 2 else I386_PIE_AT - lo
        if hi + self.bias > I386_TOP or lo + self.bias < 0x10000:
            raise SystemExit(f'{path}: its segments ({lo + self.bias:#x}-{hi + self.bias:#x}) are outside the 32-bit window the runtime gives a program')
        self.base, self.is64 = 0, False
        self.chunks = [(lo + self.bias, _mod_bytes(e, loads, lo, hi))]
        self.code = _code_ranges(e, loads, self.bias)
        self.seeds, self.funcs = _seeds32(e, self.chunks[0][1], lo, self.bias, self.code)
        g = _got32(e)
        self.got = [(lo + self.bias, hi + self.bias, g + self.bias if g is not None else None)]
        self.entry = self.start = e.entry + self.bias
        ph = next((p for p in e.phdrs if p['type'] == PT_PHDR), None)
        self.phdr = ph['vaddr'] + self.bias if ph else (e.phoff + loads[0]['vaddr'] - loads[0]['offset'] + self.bias
                                                         if loads[0]['offset'] <= e.phoff else 0)
        self.end = hi + self.bias
        self.mods, self.ldso = [], None


class Link32(Link):
    """an i386 program and its libraries in the 32-bit window, as a glibc set (docs/LINUX.md 2a): ld.so is lifted with
    them and links them at run time through the layer's open/read/mmap, so nothing is relocated here; the relocations
    are read only to find code. The program sits at its own address (fixed-address) or at I386_PIE_AT, the package's
    libraries from I386_LIB_AT, the kit's in their slots from I386_KIT_AT. LinkArm is the same for a 32-bit ARM
    program: the class attributes below are what differs."""
    EM, ARCH, LIBDIRS, SLOTS, GLIBC_SET = 3, 'i386', LIBDIRS32, KIT_SLOTS32, GLIBC_SET32
    PIE_AT, LIB_AT, KIT_AT, TOP = I386_PIE_AT, I386_LIB_AT, I386_KIT_AT, I386_TOP

    def seeds_of(self, m, b, code, lookup):
        return _seeds32(m.e, b, m.lo, m.bias, code, lookup)

    def __init__(self, exe, root=None, kit=None, dlopen=(), work=None):
        data = open(exe, 'rb').read()
        self.exe = Module(exe, data); self.elf = e = self.exe.e; self.path = exe
        if (e.cls, e.machine) != (32, self.EM): raise SystemExit(f'{exe}: not an {self.ARCH} ELF')
        self.root = os.path.realpath(root or os.path.dirname(exe))
        self.roots = [self.root] + ([os.path.realpath(kit)] if kit else [])
        self.problems, self.missing, self.unbridged = {}, [], []
        self.mods = [self.exe]; byname = {}
        self.bridge_ids, self.bridged, self.dlopened = [], [], []
        self.work = work or tempfile.mkdtemp(prefix='elf2mac-')
        self._index()
        k = 0

        def add(n, by, dl=False):
            if n in BRIDGES and not self._find(n, by):
                self.unbridged.append(n); return None
            p = self._find(n, by)
            if not p: return None
            lib = Module(p, open(p, 'rb').read()); lib.dlopened = dl; lib.bridge = False
            if (lib.e.cls, lib.e.machine) != (32, self.EM): raise SystemExit(f'{p}: not an {self.ARCH} library, needed by {by.name}')
            byname[n] = lib; byname[lib.name] = lib; self.mods.append(lib)
            return lib

        def closure():
            nonlocal k
            while k < len(self.mods):
                m = self.mods[k]; k += 1
                m.deps = []
                for n in m.e.needed:
                    if n in byname: m.deps.append(byname[n]); continue
                    lib = add(n, m)
                    if not lib: self.missing.append((n, m.name)); continue
                    m.deps.append(lib)
        closure()
        for n, why in [(n, 'asked for') for n in dlopen] + self._dlopen_names():
            if n in byname: continue
            lib = add(os.path.basename(n), self.exe, True)
            if lib: self.dlopened.append((lib.name, why)); closure()
            elif why == 'asked for': self.missing.append((n, '--dlopen'))
        if self.missing:
            unb = [n for n, _ in self.missing if n in self.unbridged]
            if unb: raise SystemExit('elf2mac: ' + '; '.join(BRIDGE32_WHY.format(lib=n) for n in unb))
            kit_ = [n for n, _ in self.missing if n.startswith(self.GLIBC_SET)]
            raise SystemExit('elf2mac: libraries not found in the package: ' + ', '.join(f'{n} (for {w})' for n, w in self.missing)
                             + ('; ' + ', '.join(kit_) + ' come from the Linux userland kit (docs/LINUX.md D2 step 3)' if kit_ else ''))
        self.ldso = next((m for m in self.mods if m.name.startswith(('ld-linux', 'ld64.so')) or m.name == 'ld.so.1'), None)
        if self.ldso is self.exe: raise SystemExit(f'{exe}: this is ld.so itself, not a program')
        if self.ldso is None:
            raise SystemExit(f'{exe}: an {self.ARCH} program whose libraries do not include glibc\'s ld.so: only a glibc set is '
                             'linked for 32-bit programs (docs/LINUX.md 8b)')
        # layout
        slots, sa = {}, self.KIT_AT
        for nm, mb in self.SLOTS: slots[nm] = (sa, mb << 20); sa += mb << 20
        at, used = self.LIB_AT, []
        for m in self.mods:
            m.slot = None
            if m is self.exe:
                m.bias = 0 if e.type == 2 else self.PIE_AT - m.lo
            elif m.name in slots and m.hi - m.lo <= slots[m.name][1]:
                m.slot = slots[m.name][0]; m.bias = m.slot - m.lo
            else:
                m.bias = at - m.lo; at = (at + (m.hi - m.lo) + 0xfffff) & ~0xfffff
            a, z = m.lo + m.bias, m.hi + m.bias
            if a < 0x10000 or z > self.TOP: raise SystemExit(f'{m.path}: placed at {a:#x}-{z:#x}, outside the 32-bit window the runtime gives a program')
            clash = next((n for n, x, y in used if x < z and a < y), None)
            if clash: raise SystemExit(f'{m.name} ({a:#x}-{z:#x}) overlaps {clash}: the package\'s libraries run into the program or the kit slots')
            used.append((m.name, a, z))
        self.base, self.is64 = 0, False
        self.chunks = [(m.lo + m.bias, _mod_bytes(m.e, m.loads, m.lo, m.hi)) for m in self.mods]
        self.code, self.seeds, self.funcs, self.got = [], set(), [], []
        self.loose, self.maps, self.ptrs = set(), [], set()   # ARM: exidx starts (no mode), mapping symbols, data words into code
        for m, (_, b) in zip(self.mods, self.chunks):
            mc = _code_ranges(m.e, m.loads, m.bias)
            def lookup(si, m=m):
                nm, val, ssz, styp, bind, shn = m.syms[si]
                vi = m.versym[si] & 0x7fff
                need = None if vi <= 1 else m.vdef.get(vi) if shn else (m.vneed.get(vi) or (None, None))[1]
                hit = self.lookup(nm, need)
                if hit is None and shn and styp != 6: hit = (m, val, ssz, styp)
                return hit[1] + hit[0].bias if hit and hit[3] != 6 else None
            got_ = self.seeds_of(m, b, mc, lookup)
            s_, f_ = got_[:2]
            if len(got_) > 2: self.loose |= got_[2]; self.maps += got_[3]
            if len(got_) > 4: self.ptrs |= got_[4]
            self.code += mc; self.seeds |= s_; self.funcs += f_
            g = _got32(m.e)
            self.got.append((m.lo + m.bias, m.hi + m.bias, g + m.bias if g is not None else None))
        self.entry = e.entry + self.exe.bias
        self.start = self.ldso.e.entry + self.ldso.bias
        ph = next((p for p in e.phdrs if p['type'] == PT_PHDR), None)
        self.phdr = ph['vaddr'] + self.exe.bias if ph else 0
        self.end = self.exe.hi + self.exe.bias
        self.irel, self.inits, self.tls, self.tls_size = [], [], [], 0   # all ld.so's at run time

    def _find(self, name, by):
        dirs = []
        for rp in by.e.runpath:
            for d in (rp or '').split(':'):
                if d: dirs.append(d.replace('$ORIGIN', os.path.dirname(by.path)).replace('${ORIGIN}', os.path.dirname(by.path)))
        dirs += [os.path.dirname(by.path), os.path.dirname(self.path)] + [os.path.join(r, d) for r in self.roots for d in self.LIBDIRS]
        for d in dirs:
            if not d.startswith('/'): d = os.path.join(self.root, d)
            p = os.path.join(d, name)
            if os.path.isfile(p) and any(os.path.realpath(p).startswith(r) for r in self.roots) and _is_elf32(p, self.EM): return p
        hits = [p for p in self.files.get(name, []) if os.path.isfile(p) and _is_elf32(p, self.EM)]
        return hits[0] if hits else None

    def shipped(self, m):
        return m is not self.exe and m is not self.ldso


def _is_elf32(p, em=3):
    """a package can hold both a 32-bit and a 64-bit copy of a library (lib/ and lib64/), or an i386 and an ARM one:
    only one of the program's machine links"""
    try:
        with open(p, 'rb') as f: h = f.read(20)
        return h[:4] == b'\x7fELF' and h[4] == 1 and struct.unpack_from('<H', h, 18)[0] == em
    except OSError: return False


def _is_i386(p): return _is_elf32(p, 3)


def hoisted_table_arm(arm):
    """DiscElf.hoisted_tables on a hand-made function shaped like libpango's: the table's base (lea r8) at the top, an
    early ret and a jmp between it and the switch, so the 12-instruction window of the other resolvers misses it"""
    import capstone, types
    from capstone import x86_const as X_
    T = 0x1100
    code = bytearray(0x1200)
    def put(at, b): code[at:at + len(b)] = b
    put(0x1000, b'\x4c\x8d\x05' + struct.pack('<i', T - 0x1007))      # lea r8, [rip + T]
    put(0x1007, b'\x48\x89\xfa')                                      # mov rdx, rdi
    put(0x100a, b'\xeb\x04')                                          # jmp 0x1010
    put(0x100c, b'\xc3\x90\x90\x90')                                 # ret (an early return), padding
    put(0x1010, b'\x83\x79\x10\x02')                                 # cmp dword ptr [rcx + 0x10], 2
    put(0x1014, b'\x77\x40')                                          # ja 0x1056
    put(0x1016, b'\x8b\x41\x10')                                      # mov eax, [rcx + 0x10]
    put(0x1019, b'\x49\x63\x04\x80')                                 # movsxd rax, dword ptr [r8 + rax*4]
    put(0x101d, b'\x4c\x01\xc0')                                      # add rax, r8
    put(0x1020, b'\xff\xe0')                                          # jmp rax
    for k, t in enumerate((0x1030, 0x1040, 0x1050)): put(t, b'\xc3'); put(T + 4 * k, struct.pack('<i', t - T))
    put(0x1056, b'\xc3')
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64); md.detail = True
    insns = {i.address: i for i in md.disasm(bytes(code[0x1000:0x1060]), 0x1000)}
    DiscElf, _ = lift_classes()
    fake = types.SimpleNamespace(insns=insns, pe=types.SimpleNamespace(base=0, img=bytes(code)), cases=set(),
                                 in_code=lambda a: 0x1000 <= a < 0x1060)
    got = DiscElf.hoisted_tables(fake)
    arm('a jump table whose base register was loaded at the function\'s top (past an early ret and a jmp: libpango\'s '
        'shape) gives its cases, bounded by the compare (3)', got == {0x1030, 0x1040, 0x1050}, sorted(map(hex, got)))
    put(0x1007, b'\x4d\x31\xc0')                                      # xor r8, r8: the base overwritten between
    insns = {i.address: i for i in md.disasm(bytes(code[0x1000:0x1060]), 0x1000)}
    fake.insns = insns; fake.cases = set()
    got2 = DiscElf.hoisted_tables(fake)
    arm('negative control: another write to the base register between the lea and the jump stops the walk (no cases)', not got2, sorted(map(hex, got2)))


def lift_classes32():
    """Disc32 and Lifter32: code discovery for an i386 ELF and the 32-bit lifter with the Linux i386 ABI"""
    sys.path.insert(0, H); sys.path.insert(0, os.path.join(H, 'pe2mac'))
    import bisect
    from collections import defaultdict
    import capstone
    from capstone import x86_const as X
    from pe2mac import lift_a64 as L
    from pe2mac.rewrite import Slim

    class Disc32:
        """recursive descent from every entry, plus a linear sweep of every function the exception tables or the
        symbols bound (gcc and glibc's assembly describe every function in .eh_frame on i386), which reaches the case
        blocks of a switch; jump tables then make those cases block starts (a case reached only through the table
        must be in the block map)"""

        def __init__(self, src, only=None):
            self.pe = src; self.elf = src.elf
            self.cs = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32); self.cs.detail = True
            self.insns, self.entries, self.problems, self.cases = {}, set(), defaultdict(list), set()
            self.import_targets = ()
            inside = (lambda a: any(x <= a < y for x, y in only)) if only else (lambda a: True)
            self.code = sorted((a, b) for a, b in src.code if inside(a))
            self.seeds = {s for s in src.seeds if inside(s)}
            self.funcs = sorted({f for f in src.funcs if inside(f[0])})
            self.chunks = sorted(src.chunks)
            self.got, self.got_read = list(src.got), set()

        def in_code(self, a): return any(x <= a < y for x, y in self.code)

        def read(self, a, n):
            for lo, b in self.chunks:
                if lo <= a < lo + len(b): return bytes(b[a - lo:a - lo + n])
            return b''

        def u32(self, a):
            b = self.read(a, 4)
            return struct.unpack('<I', b)[0] if len(b) == 4 else None

        def got_of(self, a):
            for k, (x, y, g) in enumerate(self.got):
                if not x <= a < y: continue
                if g is None and k not in self.got_read:
                    self.got_read.add(k); g = self.got_from_code(x, y)
                    if g is not None: self.got[k] = (x, y, g)
                return g
            return None

        def got_from_code(self, x, y):
            """a module whose files name no GOT: `call thunk; add rB, imm` (the thunk: mov rB, [esp]; ret) sets rB to the
            return address + imm, the GOT, in every PIC function; the most common value is it"""
            seen = {}
            for a, i in self.insns.items():
                if not x <= a < y or i.mnemonic != 'call' or i.bytes[0] != 0xe8: continue
                t = (a + i.size + struct.unpack_from('<i', i.bytes, 1)[0]) & 0xffffffff
                th = self.read(t, 4)
                nx = self.insns.get(a + i.size)
                if len(th) == 4 and th[0] == 0x8b and th[2] == 0x24 and th[3] == 0xc3 and nx is not None and nx.mnemonic == 'add':
                    o = nx.operands
                    if o[1].type == X.X86_OP_IMM: v = (a + i.size + o[1].imm) & 0xffffffff; seen[v] = seen.get(v, 0) + 1
            return max(seen, key=seen.get) if seen else None

        def decode(self, start, end=None):
            work = [start]
            while work:
                a = work.pop()
                while self.in_code(a) and (end is None or a < end):
                    if a in self.insns:
                        if end is None: break
                        a += self.insns[a].size; continue
                    try: i = next(self.cs.disasm(self.read(a, 16), a, 1))
                    except StopIteration:
                        self.problems['undecodable'].append(a); break
                    self.insns[a] = Slim(i, self.cs)
                    m = L.flow_mn(i.mnemonic)
                    if m in L.JCC or m in L.LOOPS or m in ('jmp', 'call', 'jecxz'):
                        op = i.operands[0]
                        if op.type == X.X86_OP_IMM:
                            work.append(op.imm)
                            if m == 'call': self.entries.add(op.imm)
                    # a function's address as an immediate (non-PIC code: push offset handler, mov [esp+4], func)
                    if i.mnemonic in ('push', 'mov') and i.operands[-1].type == X.X86_OP_IMM and self.in_code(i.operands[-1].imm & 0xffffffff):
                        t = i.operands[-1].imm & 0xffffffff
                        if t in self.fstarts: self.entries.add(t)
                    if end is None and m in ('ret', 'jmp', 'int3', 'ud2', 'hlt'):
                        break
                    a += i.size
                end = None

        def discover(self):
            self.fstarts = {f for f, _ in self.funcs} | self.seeds
            self.fsorted = sorted(self.funcs)
            for f0, f1 in self.funcs:
                self.entries.add(f0); self.decode(f0, f1)
            for s in sorted(self.seeds):
                self.entries.add(s); self.decode(s)
            self.resolved = set()
            for _ in range(4):
                new = self.jump_tables() - self.entries
                if not new: break
                self.entries.update(new)
                for t in new: self.decode(t)
            # an indirect jmp through a register that no table explains (gcc's computed goto: glibc's vfprintf keeps a
            # label address in a stack slot and jumps to it; a tail call through a pointer looks the same): every
            # instruction of the function holding it starts a block, so whatever label it reaches is in the block map
            self.computed = 0
            for a, i in list(self.insns.items()):
                if a in self.resolved or L.flow_mn(i.mnemonic) != 'jmp' or i.bytes[0] in (0xe9, 0xeb): continue
                op = i.operands[0]
                if op.type == X.X86_OP_MEM and not op.mem.index: continue   # jmp [GOT slot]: a PLT entry or a tail call
                f = self.func_of(a)
                if f is None: continue
                self.computed += 1
                for b in [x for x in self.insns if f[0] <= x < f[1]]: self.entries.add(b)
            # a GOT-relative address of code (lea eax, [ebx + f@GOTOFF]: a callback, ld.so's _dl_runtime_resolve) is an
            # entry when it lands on an instruction start
            for a, i in list(self.insns.items()):
                if i.mnemonic != 'lea': continue
                o = i.operands[1]
                if o.type != X.X86_OP_MEM or not o.mem.base or o.mem.index: continue
                g = self.got_of(a)
                if g is not None and (g + o.mem.disp) & 0xffffffff in self.insns: self.entries.add((g + o.mem.disp) & 0xffffffff)
            self.entries = {e for e in self.entries if e in self.insns}
            self.stats = dict(seeds=len(self.seeds), functions=len(self.funcs), cases=len(self.cases), computed=self.computed)

        def func_of(self, a):
            """the smallest function range (FDE or sized symbol) holding a, or None"""
            best = None
            k = bisect.bisect_right(self.fsorted, (a, 0xffffffff))
            for f0, f1 in self.fsorted[max(0, k - 64):k]:
                if f0 <= a < f1 and (best is None or f1 - f0 < best[1] - best[0]): best = (f0, f1)
            return best

        def jump_tables(self):
            """the case targets of every indirect jmp that reads a table:
                 absolute (non-PIC)  jmp dword ptr [rI*4 + T]                              (target = entry)
                 GOT-relative (PIC)  mov rX, [rG + rI*4 + D]; add rX, rG; jmp rX           (rG = the GOT: target = GOT + entry)
                 table-relative      call thunk; add rB, T - .; add rB, [rB + rI*4]; jmp rB  (glibc's i386 string
                                     functions, BRANCH_TO_JMPTBL_ENTRY: target = T + entry)
            Inside a function the exception tables bound (decoded whole, so every case is already an instruction), the walk
            stops at the first entry that is not an instruction start of that function; elsewhere at the bound of the
            range check before the jump (cmp rI, N; ja) - a table read past its end gave garbage targets in the middle
            of instructions (decoded as cli and undecodable bytes in Debian's libc)."""
            out, ins = set(), self.insns
            order = sorted(ins)
            JA = {'ja': 1, 'jae': 0, 'jbe': 1, 'jb': 0}

            def bound(k, ix):
                # the range check must test the table's own index register: the nearest cmp/ja before the jump can
                # belong to other code (a check on another variable a few instructions up), and its bound then cut
                # the table short, leaving cases with no lifted code (a run stops on them)
                for j in range(k - 1, max(-1, k - 16), -1):
                    b = ins[order[j]]
                    if b.mnemonic in JA and j > 0:
                        c = ins[order[j - 1]]
                        if c.mnemonic == 'cmp' and c.operands[1].type == X.X86_OP_IMM and c.operands[0].type == X.X86_OP_REG \
                                and (ix is None or c.operands[0].reg == ix):
                            return (c.operands[1].imm & 0xffffffff) + JA[b.mnemonic]
                return None

            def walk(T, conv, r, k, ix=None):
                f, n = self.func_of(r), bound(k, ix)
                if f is None and n is None: return
                # inside a function the exception tables bound, every case must be an instruction start of it, which
                # stops the walk at the table's end; a bound from a range check is then only a floor (an extra block
                # start is harmless, a missing case is not)
                lim = 4096 if f is not None else n
                for e in range(min(lim, 4096)):
                    v = self.u32(T + 4 * e)
                    if v is None: break
                    t = conv(v) & 0xffffffff
                    if f is not None and not (f[0] <= t < f[1] and t in ins): break
                    if f is None and not self.in_code(t): break
                    out.add(t); self.cases.add(t)
                self.resolved.add(r)
            for k, r in enumerate(order):
                i = ins[r]
                if L.flow_mn(i.mnemonic) != 'jmp': continue
                op = i.operands[0]
                if op.type == X.X86_OP_MEM and not op.mem.base and op.mem.index and op.mem.scale == 4:
                    walk(op.mem.disp & 0xffffffff, lambda v: v, r, k, op.mem.index); continue
                if op.type != X.X86_OP_REG: continue
                jr = op.reg
                back = [ins[order[j]] for j in range(k - 1, max(-1, k - 10), -1)]
                for j, b in enumerate(back):
                    if b.mnemonic in ('ret', 'call') or L.flow_mn(b.mnemonic) == 'jmp': back = back[:j]; break
                if not back or back[0].mnemonic != 'add' or back[0].operands[0].type != X.X86_OP_REG or back[0].operands[0].reg != jr: continue
                o1 = back[0].operands[1]
                if o1.type == X.X86_OP_REG:
                    g = self.got_of(r); rg = o1.reg
                    ld = next((b for b in back[1:] if b.mnemonic == 'mov' and b.operands[0].type == X.X86_OP_REG and b.operands[0].reg == jr), None)
                    if g is None or ld is None or ld.operands[1].type != X.X86_OP_MEM: continue
                    mm = ld.operands[1].mem
                    if mm.base == rg and mm.index and mm.scale == 4:
                        walk((g + mm.disp) & 0xffffffff, lambda v, g=g: g + struct.unpack('<i', struct.pack('<I', v))[0], r, k, mm.index)
                elif o1.type == X.X86_OP_MEM and o1.mem.base == jr and o1.mem.index and o1.mem.scale == 4 and not o1.mem.disp:
                    # add rB, imm right after a call to a pc thunk (mov rB, [esp]; ret): rB = the add's address + imm
                    ai = next((b for b in back[1:] if b.mnemonic == 'add' and b.operands[0].type == X.X86_OP_REG
                               and b.operands[0].reg == jr and b.operands[1].type == X.X86_OP_IMM), None)
                    if ai is None: continue
                    T = (ai.address + ai.operands[1].imm) & 0xffffffff
                    walk(T, lambda v, T=T: T + struct.unpack('<i', struct.pack('<I', v))[0], r, k, o1.mem.index)
            return out

    class Lifter32(L.Lifter):
        """the 32-bit lifter with the Linux i386 ABI: `int 0x80` is a call into the layer (linux/lx32_sys.c), the thread
        pointer is gs: (Windows' is fs:), and reading %gs gives the selector set_thread_area handed out"""

        def __init__(self, rw):
            super().__init__(rw, 32)

        @staticmethod
        def is_int80(i):
            return L.flow_mn(i.mnemonic) == 'int' and i.operands and i.operands[0].type == X.X86_OP_IMM and i.operands[0].imm == 0x80

        def leaders(self):
            L_ = super().leaders()
            for a, i in self.rw.insns.items():
                if self.is_int80(i):
                    L_.add(a)                   # a SA_RESTART handler runs the call again from the int 0x80 itself
                    if a + i.size in self.rw.insns:
                        L_.add(a + i.size)      # a clone child, and a signal frame's return, start after it
            return L_

        def ea(self, op, lea=False, insn=None):
            m = op.mem
            if m.segment == X.X86_REG_GS:
                op = _Op32(op, _Mem32(m, segment=X.X86_REG_FS))      # the lifter's thread-pointer segment is c->fsbase
            elif m.segment == X.X86_REG_FS and not lea:
                raise L.Unlifted('fs: on Linux i386 (no thread pointer there)')
            return super().ea(op, lea, insn)

        def insn(self, rva, i):
            self.cur = i
            if L.opcode_byte(i) == 0x62 and i.mnemonic != 'bound':
                raise L.Unlifted(f'{i.mnemonic}: EVEX')               # AVX-512: a64_cpuid offers none, as for x86-64
            if i.mnemonic in ('rdsspd', 'incsspd'):
                return [], False                                         # CET shadow stack: none, as on a CPU without it
            if self.is_int80(i):
                return [self.SYNC, f'if (lx32_int80(c, {self.gaddr(rva + i.size)})) {{ MUSTTAIL return a64_go(c); }}', self.RELOAD], False
            if i.mnemonic == 'mov' and i.operands[1].type == X.X86_OP_REG and self.rname(i.operands[1]) == 'gs':
                return [self.wr(i.operands[0], 'LX32_GS_SEL')], False
            return super().insn(rva, i)

        def i_xsavec(self, i, o):
            # the compacted form: x87 and SSE (all a64_cpuid offers) sit where the standard form puts them; XCOMP_BV
            # says compacted (bit 63) with the components saved
            return self.i_xsave(i, o)[:-1] + ['ST64(M, fxa + 520, (1ull << 63) | rfbm); ST64(M, fxa + 512, LD64(M, fxa + 512) | rfbm); }']
        i_xsaveopt = L.Lifter.i_xsave

        def emit(self, prefix, outdir, shard_blocks=4000):
            files = super().emit(prefix, outdir, shard_blocks)
            with open(os.path.join(outdir, f'{prefix}.h'), 'a') as f:
                f.write('#include "lx32_cpu.h"\n')
            return files

    class _Mem32:
        def __init__(self, m, **kw): self._m, self._kw = m, kw
        def __getattr__(self, k): return self._kw[k] if k in self._kw else getattr(self._m, k)

    class _Op32:
        def __init__(self, op, mem): self._op, self.mem = op, mem
        def __getattr__(self, k): return getattr(self._op, k)

    return Disc32, Lifter32


def lift_fingerprint32():
    """lift_fingerprint for the i386 route: the same inputs, its own classes and runtime header"""
    import inspect
    h = hashlib.sha256(lift_fingerprint().encode())
    h.update(open(os.path.join(H, 'linux', 'lx32_cpu.h'), 'rb').read())
    h.update(open(os.path.join(H, 'pe2mac', 'rewrite.py'), 'rb').read())
    for f in (lift_classes32, _seeds32, Link32, ElfImage32, eh_scan):
        h.update(inspect.getsource(f).encode())
    return h.hexdigest()


def build32(elf, out, name=None, arch='arm64', root=None, kit=None, dlopen=(), cache=True):
    """an i386 Linux program -> a native Mac program at <out>/<name> (docs/LINUX.md 8b): static as it is, dynamic as a
    glibc set with Debian's i386 ld.so, libc and the GCC runtime from the i386 userland kit when the package lacks them"""
    if arch not in ('arm64', 'x86_64'):
        raise SystemExit(f'elf2mac: --arch {arch}: arm64 or x86_64')
    name = name or os.path.basename(elf)
    out = os.path.abspath(out); src = os.path.join(out, 'src'); shutil.rmtree(src, ignore_errors=True); os.makedirs(src)
    Disc32, Lifter32 = lift_classes32()
    with open(elf, 'rb') as h: hd = h.read(1 << 20)
    dyn = any(p['type'] == PT_INTERP for p in Elf(hd, elf, end_only=True).phdrs)
    if dyn:
        try: img = Link32(elf, root, kit, dlopen, work=os.path.join(src, 'work'))
        except SystemExit as ex:
            if kit or 'come from the Linux userland kit' not in str(ex): raise
            kit = userland_kit(pkgs=USERLAND32); print(f'elf2mac: i386 glibc from the userland kit ({kit})')
            img = Link32(elf, root, kit, dlopen, work=os.path.join(src, 'work'))
        print(f'linked (i386): {", ".join(f"{m.name} at {m.bias + m.lo:#x}" for m in img.mods)}')
        for n, why in img.dlopened: print(f'  dlopen: {n} ({why})')
        units = [('lxa', [m for m in img.mods if m.slot is None], False)] + \
                [(f'lk32_{hashlib.sha256(m.e.b).hexdigest()[:16]}', [m], True) for m in img.mods if m.slot is not None]
    else:
        img = ElfImage32(elf)
        units = [('lxa', None, False)]
    inc = ['-I', os.path.join(H, 'runtime', 'arm64'), '-I', os.path.join(H, 'runtime'), '-I', os.path.join(H, 'linux')]
    pm = [f'-ffile-prefix-map={out}=.', f'-ffile-prefix-map={H}=daisy']
    cc = ['clang', '-arch', arch, '-mmacosx-version-min=14.4', '-c', '-Wno-everything'] + pm + inc

    def compile_(f, opt, extra=()):
        o = f[:-2] + '.o'
        r = subprocess.run(cc + list(extra) + opt + [f, '-o', o], capture_output=True, text=True)
        if r.returncode: raise SystemExit(f'elf2mac: compile {os.path.basename(f)}:\n{r.stderr[-2000:]}')
        return o

    fp = lift_fingerprint32() if dyn and cache else None
    lifted, prefixes = [], []
    for prefix, mods, cacheable in units:
        prefixes.append(prefix)
        udir = os.path.join(src, prefix); os.makedirs(udir)
        cdir = None
        if cacheable and fp:
            m = mods[0]
            # the key covers discovery's starting points inside this module (see the x86-64 route)
            disc = hashlib.sha256(' '.join(map(str, sorted(x for x in img.seeds if m.lo + m.bias <= x < m.hi + m.bias))).encode()).hexdigest()
            cdir = os.path.join(LIFT_CACHE, hashlib.sha256(f'{fp} i386 {arch} {disc} {hashlib.sha256(m.e.b).hexdigest()} {m.slot:#x}'.encode()).hexdigest()[:32])
            meta = os.path.join(cdir, 'unit.json')
            if os.path.isfile(meta):
                info = json.load(open(meta))
                lifted += [os.path.join(cdir, f) for f in info['objects']]
                print(f'{m.name}: lifted code from the cache ({info["instructions"]} instructions in {info["blocks"]} blocks)')
                continue
        t0 = time.time()
        only = [(m.lo + m.bias, m.hi + m.bias) for m in mods] if mods else None
        rw = Disc32(img, only); rw.discover()
        lf = Lifter32(rw)
        files = lf.emit(prefix, udir)
        bad = sum(len(v) for v in lf.unimpl.values())
        what = ', '.join(m.name for m in mods) if mods else os.path.basename(elf)
        print(f'{what}: i386 {img.elf.kind() if not mods else "unit " + prefix}, {lf.stats["instructions"]} instructions in {lf.stats["blocks"]} blocks, '
              f'{rw.stats["functions"]} functions, {rw.stats["cases"]} switch cases'
              + (f', {bad} not lifted: ' + ', '.join(f'{k} x{len(v)}' for k, v in sorted(lf.unimpl.items(), key=lambda kv: -len(kv[1]))[:8]) if bad else ''))
        for k, v in sorted(rw.problems.items()): print(f'  PROBLEM {k}: {len(v)}')
        objs = [compile_(f, CFLAGS_LIFT, ['-I', udir]) for f in files]
        print(f'  {prefix}: lifted and compiled in {time.time() - t0:.0f} s')
        if cdir:
            tmp = cdir + f'.tmp{os.getpid()}'; shutil.rmtree(tmp, ignore_errors=True); os.makedirs(tmp)
            for o in objs: shutil.copyfile(o, os.path.join(tmp, os.path.basename(o)))
            json.dump(dict(module=mods[0].name, objects=[os.path.basename(o) for o in objs], instructions=lf.stats['instructions'],
                           blocks=lf.stats['blocks']), open(os.path.join(tmp, 'unit.json'), 'w'))
            shutil.rmtree(cdir, ignore_errors=True); os.makedirs(os.path.dirname(cdir), exist_ok=True); os.replace(tmp, cdir)
        lifted += objs
    with open(os.path.join(src, 'lx32_image.c'), 'w') as f:
        f.write(c_image32(img, name, prefixes))
    with open(os.path.join(src, 'image.s'), 'w') as f:
        for k, (lo, b) in enumerate(img.chunks):
            open(os.path.join(src, f'image{k}.bin'), 'wb').write(bytes(b))
            f.write(f'.section __DATA,__lximg\n.p2align 14\n.globl _lx32_chunk_{k}\n_lx32_chunk_{k}:\n.incbin "image{k}.bin"\n')
        for k, m in enumerate(img.mods):
            if not img.shipped(m): continue
            shutil.copyfile(m.path, os.path.join(src, f'file{k}.so'))
            f.write(f'.section __TEXT,__lxfiles\n.p2align 4\n.globl _lx32_file_{k}\n_lx32_file_{k}:\n.incbin "file{k}.so"\n')
    objs = list(lifted)
    rt = os.path.join(src, 'rt'); os.makedirs(rt)
    for n in ('lx32_rt.c', 'lx32_sys.c', 'lx32_sig.c', 'lx_common.c'):
        shutil.copyfile(os.path.join(H, 'linux', n), os.path.join(rt, n))
        objs.append(compile_(os.path.join(rt, n), ['-O1']))
    objs.append(compile_(os.path.join(src, 'lx32_image.c'), ['-O1']))
    o = os.path.join(src, 'image.o')
    r = subprocess.run(['clang', '-arch', arch, '-mmacosx-version-min=14.4', '-c', 'image.s', '-o', o], cwd=src, capture_output=True, text=True)
    if r.returncode: raise SystemExit('elf2mac: image: ' + r.stderr[-1000:])
    objs.append(o)
    exe = os.path.join(out, name)
    r = subprocess.run(['clang', '-arch', arch, '-mmacosx-version-min=14.4', '-o', exe] + objs, capture_output=True, text=True)
    if r.returncode: raise SystemExit('elf2mac: link: ' + r.stderr[-2000:])
    subprocess.run(['codesign', '-s', '-', '-f', exe], capture_output=True)
    print('built', exe)
    return exe


def c_image32(img, name, prefixes):
    """linux/lx32_image.c: the image's chunks, the block maps, and for a glibc set its modules (ld.so opens and maps the
    shipped ones at run time, linux/lx32_sys.c)"""
    q = lambda v: f'{v & 0xffffffff:#x}u'
    mods = img.mods
    out = ['/* generated by tools/elf2mac.py - do not edit */', '#include "lx32.h"']
    out += [f'extern const uint8_t lx32_chunk_{k}[];' for k in range(len(img.chunks))]
    out.append('static const lx32_chunk chunks[] = {' + ', '.join(f'{{{q(lo)}, {len(b)}u, lx32_chunk_{k}}}' for k, (lo, b) in enumerate(img.chunks)) + '};')
    out += [f'extern const uint8_t lx32_file_{k}[];' for k, m in enumerate(mods) if img.shipped(m)]
    out.append('static const lx32_mod mods[] = {' + (', '.join(
        f'{{{json.dumps(m.name)}, {json.dumps(os.path.basename(m.path))}, {f"lx32_file_{k}" if img.shipped(m) else "0"}, '
        f'{len(m.e.b) if img.shipped(m) else 0}u, {q(m.lo + m.bias)}, {q(m.hi + m.bias)}}}' for k, m in enumerate(mods)) or '{0, 0, 0, 0, 0, 0}') + '};')
    out += [f'extern const lx32_moddesc {p}_mod;' for p in prefixes]
    out.append('static const lx32_moddesc *const maps[] = {' + ', '.join(f'&{p}_mod' for p in prefixes) + '};')
    ld = img.ldso
    out.append(f'const lx32_image lx32_img = {{{q(img.entry)}, {q(img.start)}, {q(img.phdr or 0)}, {img.elf.phnum}u, {img.elf.phentsize}u, '
               f'{json.dumps(name)}, {q(ld.bias) if ld else "0u"}, {q(img.end)}, {len(img.chunks)}u, chunks, {len(prefixes)}u, maps, '
               f'{len(mods)}u, mods}};')
    return '\n'.join(out) + '\n'


# ================================================================ the 32-bit ARM route (docs/LINUX.md 8d)
# A 32-bit ARM Linux program (armhf: ARMv7 with VFPv3 and the hard-float ABI; armel too, it is the same code with soft
# float) has no processor to run on in any Mac: Apple silicon has no AArch32 state. Its code, A32 and Thumb-2, is lifted
# to C (tools/a32lift/la32.py) and compiled for this Mac, into the same 4 GB guest window and the same 32-bit Linux layer
# as an i386 program (linux/lx32_*.c built with LX32_ARM): svc with the EABI numbers (linux/lr32_rt.c), TPIDRURO as the
# thread pointer, ARM signal frames. Placement is the i386 route's.
ARM_LIBDIRS = ('lib/arm-linux-gnueabihf', 'usr/lib/arm-linux-gnueabihf', 'lib/arm-linux-gnueabi', 'usr/lib/arm-linux-gnueabi',
               'lib', 'usr/lib', 'usr/local/lib')
ARM_GLIBC_SET = ('libc.so', 'libm.so', 'libpthread.so', 'libdl.so', 'librt.so', 'ld-linux-armhf.so', 'ld-linux.so.3',
                 'libstdc++.so', 'libgcc_s.so')
# (name, MB): Debian 13's armhf libraries with room to grow (libc 1.5 MB, libstdc++ 1.9 MB of segments)
ARM_KIT_SLOTS = (('ld-linux-armhf.so.3', 1), ('libc.so.6', 4), ('libm.so.6', 2), ('libgcc_s.so.1', 1), ('libstdc++.so.6', 4),
                 ('libpthread.so.0', 1), ('libdl.so.2', 1), ('librt.so.1', 1), ('libresolv.so.2', 1), ('libutil.so.1', 1),
                 ('libanl.so.1', 1), ('libnss_files.so.2', 1), ('libnss_dns.so.2', 1))
# the armhf userland kit: the same Debian 13 versions as the others, armhf builds, pinned the same way: SHA-256 as Debian's
# armhf index (dists/trixie/main/binary-armhf/Packages) lists it, SHA-1 of the same file for snapshot.debian.org
USERLAND_ARMHF = (
    ('libc6_2.41-12+deb13u5_armhf.deb', 'pool/main/g/glibc/', '2061abc005d078226a3be33e11e2e422f712827833eedd81fae55b203f792604', 'a76f90875bdb733ae850c9734d9bc1c56863bc4f'),
    ('libgcc-s1_14.2.0-19_armhf.deb', 'pool/main/g/gcc-14/', '25910c3a0bce3985e388de445244578b7922dc670c9bba1c8673779b89447873', 'd9b2688af92ff6f5545328a6887bad6a0c85fea3'),
    ('libstdc++6_14.2.0-19_armhf.deb', 'pool/main/g/gcc-14/', '9c82eecc30961a3da3e062c0dba8ce076736059f4b8e7794c803985e75aea48b', '6ac233e7cf347245e37c04c29777b4ebf3f6824d'),
)
KIT_DIR_ARM = os.environ.get('DAISY_LINUX_KIT_ARM') or os.path.expanduser('~/Library/Caches/DAISY/linux-kit/debian13-armhf')
R_ARM_ABS32, R_ARM_GLOB_DAT, R_ARM_JUMP_SLOT, R_ARM_RELATIVE, R_ARM_IRELATIVE = 2, 21, 22, 23, 160
SHT_ARM_EXIDX = PT_ARM_EXIDX = 0x70000001
CFLAGS_LIFT_ARM = CFLAGS_LIFT + ['-ffp-contract=off']   # VMLA rounds its product: never fused by the compiler


def arm_kit(where=None, fetch=None):
    return userland_kit(where or KIT_DIR_ARM, fetch, 'armhf', USERLAND_ARMHF)


def _seeds_arm(e, b, lo, bias, code, lookup=None):
    """(seeds, functions, loose, maps) of one ARM module, guest addresses. seeds are la32 keys (bit 0: Thumb): function
    symbols (their value carries the bit), init/fini arrays and DT_INIT/DT_FINI, the entry, relocation targets and with
    lookup what a symbol reference binds to. loose: .ARM.exidx function starts, whose mode the table does not say. maps:
    the mapping symbols ($a ARM, $t Thumb, $d data) when the file keeps .symtab. functions: sized symbols, and each
    exidx start to the next (what la32 sweeps when a function jumps through a register no table explains)."""
    inside = lambda a: any(x <= (a & ~1) < y for x, y in code)
    word = lambda va: struct.unpack_from('<I', b, va - lo)[0] if 0 <= va - lo <= len(b) - 4 else None
    seeds, funcs, maps, loose = set(), [], [], set()
    for nm, val, sz, typ, bind, shn in list(e.symbols('.symtab')) + list(e.symbols('.dynsym')):
        if typ == 0 and nm[:2] in ('$a', '$t', '$d') and (len(nm) == 2 or nm[2] == '.') and shn:
            maps.append((val + bias, nm[1])); continue
        if typ in (2, 10) and val and shn:
            seeds.add(val + bias)
            if sz: funcs.append(((val & ~1) + bias, (val & ~1) + bias + sz))
    ex = next((s for s in e.shdrs if s['type'] == SHT_ARM_EXIDX), None)
    ex_at, ex_sz = (ex['addr'], ex['size']) if ex else next(((p['vaddr'], p['memsz']) for p in e.phdrs if p['type'] == PT_ARM_EXIDX), (0, 0))
    starts = []
    for k in range(ex_sz // 8):
        at = ex_at + 8 * k; w = word(at)
        if w is None: break
        off = w & 0x7fffffff
        if off & 0x40000000: off -= 0x80000000
        starts.append((at + off) & 0xffffffff)
    starts = sorted(set(starts))
    for k, f0 in enumerate(starts):
        loose.add(f0 + bias)
        if k + 1 < len(starts): funcs.append((f0 + bias, starts[k + 1] + bias))
    for t, s_ in ((DT_INIT_ARRAY, DT_INIT_ARRAYSZ), (DT_FINI_ARRAY, DT_FINI_ARRAYSZ), (DT_PREINIT_ARRAY, DT_PREINIT_ARRAYSZ)):
        if t in e.dyn and s_ in e.dyn:
            for k in range(e.dyn[s_][0] // 4):
                v = word(e.dyn[t][0] + 4 * k)
                if v not in (None, 0, 0xffffffff): seeds.add(v + (bias if e.type == 3 else 0))
    for t in (DT_INIT, DT_FINI):
        if t in e.dyn: seeds.add(e.dyn[t][0] + bias)
    if e.entry: seeds.add(e.entry + bias)
    # a program linked at a fixed address carries no relocations to say which data words are code pointers (a
    # function table, a callback in a structure): every aligned word of its data segments that points into its code is
    # a candidate, an entry only where it decodes as code (la32 Disc.cand). A PIC module's pointers have their
    # RELATIVE/ABS32 relocations, read below.
    ptrs = set()
    if e.type == 2:
        for p in e.phdrs:
            if p['type'] != PT_LOAD or p['flags'] & 1: continue
            for va in range(p['vaddr'] + (-p['vaddr'] & 3), p['vaddr'] + p['filesz'] - 3, 4):
                v = word(va)
                if v and inside(v): ptrs.add(v)
    m = Module.__new__(Module); m.e = e
    for off, t, si, _ in Module.rel32(m):
        # RELR comes back as R_386_RELATIVE (8): no ARM dynamic relocation has that number
        if t in (R_ARM_RELATIVE, R_ARM_IRELATIVE, R_ARM_JUMP_SLOT, R_386_RELATIVE):
            v = word(off)
            if v is not None: seeds.add(v + bias)
        elif t in (R_ARM_ABS32, R_ARM_GLOB_DAT) and si and lookup:
            hit = lookup(si)
            if hit: seeds.add(hit)
    return {s for s in seeds if inside(s)}, [(a, z) for a, z in funcs if inside(a)], {s for s in loose if inside(s)}, maps, ptrs


class ArmImage:
    """a static 32-bit ARM program (fixed-address or static-pie) in the window, placed as ElfImage32 places an i386 one"""

    def __init__(self, path):
        data = open(path, 'rb').read()
        self.elf = e = Elf(data, path); self.path = path
        if (e.cls, e.machine) != (32, 40): raise SystemExit(f'{path}: not a 32-bit ARM ELF ({EM.get(e.machine, e.machine)}, {e.cls}-bit)')
        if e.interp: raise SystemExit(f'{path}: dynamically linked ({e.interp}): LinkArm')
        if e.type not in (2, 3): raise SystemExit(f'{path}: not a program ({e.kind()})')
        loads, lo, hi = _span(e)
        self.bias = 0 if e.type == 2 else I386_PIE_AT - lo
        if hi + self.bias > I386_TOP or lo + self.bias < 0x10000:
            raise SystemExit(f'{path}: its segments ({lo + self.bias:#x}-{hi + self.bias:#x}) are outside the 32-bit window the runtime gives a program')
        self.chunks = [(lo + self.bias, _mod_bytes(e, loads, lo, hi))]
        self.code = _code_ranges(e, loads, self.bias)
        self.seeds, self.funcs, self.loose, self.maps, self.ptrs = _seeds_arm(e, self.chunks[0][1], lo, self.bias, self.code)
        self.entry = self.start = e.entry + self.bias
        ph = next((p for p in e.phdrs if p['type'] == PT_PHDR), None)
        self.phdr = ph['vaddr'] + self.bias if ph else (e.phoff + loads[0]['vaddr'] - loads[0]['offset'] + self.bias
                                                         if loads[0]['offset'] <= e.phoff else 0)
        self.end = hi + self.bias
        self.mods, self.ldso = [], None


class LinkArm(Link32):
    """a 32-bit ARM program and its libraries as a glibc set: Link32 with ARM's machine, library folders and kit slots"""
    EM, ARCH, LIBDIRS, SLOTS, GLIBC_SET = 40, 'ARM', ARM_LIBDIRS, ARM_KIT_SLOTS, ARM_GLIBC_SET

    def seeds_of(self, m, b, code, lookup):
        return _seeds_arm(m.e, b, m.lo, m.bias, code, lookup)


def arm_fingerprint():
    """what a cached ARM unit's compiled code depends on besides the library's bytes and slot"""
    import inspect
    h = hashlib.sha256()
    for f in ('tools/a32lift/la32.py', 'linux/lr32_cpu.h', 'linux/lr32_lift.h'):
        h.update(open(os.path.join(H, f), 'rb').read())
    for f in (Elf, Module, Link, Link32, LinkArm, _seeds_arm, ArmImage):
        h.update(inspect.getsource(f).encode())
    h.update(subprocess.run(['clang', '--version'], capture_output=True, text=True).stdout.encode())
    return h.hexdigest()


def arm_undecodable_lines(rw, mods, img):
    """each place the 32-bit ARM discovery stopped at bytes that decode as nothing, named for the build log: the module,
    the function symbol it is in (or follows), the mode, the bytes, and what they look like - zero fill, a UDF trap
    (deliberate: __builtin_trap), or other (to be read). Every one, not just the first: a reader decides from these
    whether it is data or code the decoder lacks. Kept with the lift cache, so a cached unit reports them too."""
    out = []
    for a in sorted(set(rw.problems.get('undecodable', []))):
        t = rw.undec_mode.get(a, 0); b = rw.read(a, 4) or b''
        where = f'{a:#x}'
        for m in mods:
            if m.lo + m.bias <= a < m.hi + m.bias:
                best = None
                for nm, val, sz, typ, bind, shn in list(m.e.symbols('.symtab')) + list(m.e.symbols('.dynsym')):
                    st = (val & ~1) + m.bias
                    if nm and typ == 2 and st <= a and (best is None or st > best[1]): best = (nm, st, sz)
                where = f'{a:#x} {m.name}' + ((f' {best[0]}+{a - best[1]:#x}' + ('' if a < best[1] + best[2] else ' (past its end)')) if best else '')
                break
        hw = int.from_bytes(b[:2], 'little') if len(b) >= 2 else 0; w = int.from_bytes(b[:4], 'little') if len(b) >= 4 else 0
        if not b or not any(b): what = 'zero fill'
        elif (t and (hw & 0xff00) == 0xde00) or (not t and (w & 0x0ff000f0) == 0x07f000f0): what = 'UDF (a deliberate trap)'
        else: what = 'to be read'
        out.append(f'    undecodable {where} {"Thumb" if t else "ARM"} bytes {b.hex()}: {what}')
    return out


def build_arm(elf, out, name=None, arch='arm64', root=None, kit=None, dlopen=(), cache=True):
    """a 32-bit ARM Linux program -> a native Mac program at <out>/<name> (docs/LINUX.md 8d): static as it is, dynamic as
    a glibc set with Debian's armhf ld.so, libc and the GCC runtime from the armhf userland kit when the package lacks them"""
    if arch not in ('arm64', 'x86_64'):
        raise SystemExit(f'elf2mac: --arch {arch}: arm64 or x86_64')
    sys.path.insert(0, os.path.join(H, 'tools', 'a32lift'))
    import la32
    name = name or os.path.basename(elf)
    out = os.path.abspath(out); src = os.path.join(out, 'src'); shutil.rmtree(src, ignore_errors=True); os.makedirs(src)
    with open(elf, 'rb') as h: hd = h.read(1 << 20)
    hdr = Elf(hd, elf, end_only=True)
    if not struct.unpack_from('<I', hd, 36)[0] & 0x400:          # EF_ARM_ABI_FLOAT_HARD
        print('elf2mac: an armel (soft-float) program: its floating point is the program\'s own code, lifted the same way')
    dyn = any(p['type'] == PT_INTERP for p in hdr.phdrs)
    if dyn:
        try: img = LinkArm(elf, root, kit, dlopen, work=os.path.join(src, 'work'))
        except SystemExit as ex:
            if kit or 'come from the Linux userland kit' not in str(ex): raise
            kit = arm_kit(); print(f'elf2mac: armhf glibc from the userland kit ({kit})')
            img = LinkArm(elf, root, kit, dlopen, work=os.path.join(src, 'work'))
        print(f'linked (ARM): {", ".join(f"{m.name} at {m.bias + m.lo:#x}" for m in img.mods)}')
        for n, why in img.dlopened: print(f'  dlopen: {n} ({why})')
        units = [('lra', [m for m in img.mods if m.slot is None], False)] + \
                [(f'lk_arm_{hashlib.sha256(m.e.b).hexdigest()[:16]}', [m], True) for m in img.mods if m.slot is not None]
    else:
        img = ArmImage(elf)
        units = [('lra', None, False)]
    lin = os.path.join(H, 'linux')
    pm = [f'-ffile-prefix-map={out}=.', f'-ffile-prefix-map={H}=daisy']
    cc = ['clang', '-arch', arch, '-mmacosx-version-min=14.4', '-c', '-Wno-everything', '-DLX32_ARM'] + pm + ['-I', lin]

    def compile_(f, opt, extra=()):
        o = f[:-2] + '.o'
        r = subprocess.run(cc + list(extra) + opt + [f, '-o', o], capture_output=True, text=True)
        if r.returncode: raise SystemExit(f'elf2mac: compile {os.path.basename(f)}:\n{r.stderr[-2000:]}')
        return o

    fp = arm_fingerprint() if dyn and cache else None
    lifted, prefixes = [], []
    for prefix, mods, cacheable in units:
        prefixes.append(prefix)
        udir = os.path.join(src, prefix); os.makedirs(udir)
        cdir = None
        if cacheable and fp:
            m = mods[0]
            # the key covers discovery's starting points inside this module: seeds, loose and pointer words, mapping
            # symbols and sized functions (see the x86-64 route)
            in_ = lambda x: m.lo + m.bias <= (x & ~1) < m.hi + m.bias
            disc = hashlib.sha256(repr((sorted(x for x in img.seeds if in_(x)), sorted(x for x in img.loose if in_(x)),
                                        sorted(x for x in img.ptrs if in_(x)), sorted(x for x in img.maps if in_(x[0])),
                                        sorted(x for x in img.funcs if in_(x[0])))).encode()).hexdigest()
            cdir = os.path.join(LIFT_CACHE, hashlib.sha256(f'{fp} arm {arch} {disc} {hashlib.sha256(m.e.b).hexdigest()} {m.slot:#x}'.encode()).hexdigest()[:32])
            meta = os.path.join(cdir, 'unit.json')
            if os.path.isfile(meta):
                info = json.load(open(meta))
                lifted += [os.path.join(cdir, f) for f in info['objects']]
                print(f'{m.name}: lifted code from the cache ({info["instructions"]} instructions in {info["blocks"]} blocks)')
                for ln in info.get('problems', []): print(ln)   # what its first lift reported, every time it is used
                continue
        t0 = time.time()
        only = [(m.lo + m.bias, m.hi + m.bias) for m in mods] if mods else None
        mine = (lambda a: any(x <= (a & ~1) < y for x, y in only)) if only else (lambda a: True)
        srcu = la32.Src(img.chunks, [c for c in img.code if mine(c[0])], {k for k in img.seeds if mine(k)},
                        {a for a in img.loose if mine(a)}, [m_ for m_ in img.maps if mine(m_[0])], [f for f in img.funcs if mine(f[0])], {v for v in img.ptrs if mine(v)})
        rw = la32.Disc(srcu); rw.discover()
        lf = la32.Lifter(rw)
        files = lf.emit(prefix, udir)
        bad = sum(len(v) for v in lf.unimpl.values())
        what = ', '.join(m.name for m in mods) if mods else os.path.basename(elf)
        print(f'{what}: ARM {img.elf.kind() if not mods else "unit " + prefix}, {lf.stats["instructions"]} instructions in {lf.stats["blocks"]} blocks, '
              f'{rw.stats["computed"]} computed jumps, {rw.stats["candidates"]} computed code addresses'
              + (f', {bad} not lifted: ' + ', '.join(f'{k} x{len(v)}' for k, v in sorted(lf.unimpl.items(), key=lambda kv: -len(kv[1]))[:8]) if bad else ''))
        plines = [f'  PROBLEM {k}: {len(v)} (first at {v[0]:#x})' for k, v in sorted(rw.problems.items())]
        plines += arm_undecodable_lines(rw, mods or [], img)
        for ln in plines: print(ln)
        objs = [compile_(f, CFLAGS_LIFT_ARM, ['-I', udir]) for f in files]
        print(f'  {prefix}: lifted and compiled in {time.time() - t0:.0f} s')
        if cdir:
            tmp = cdir + f'.tmp{os.getpid()}'; shutil.rmtree(tmp, ignore_errors=True); os.makedirs(tmp)
            for o in objs: shutil.copyfile(o, os.path.join(tmp, os.path.basename(o)))
            json.dump(dict(module=mods[0].name, objects=[os.path.basename(o) for o in objs], instructions=lf.stats['instructions'],
                           blocks=lf.stats['blocks'], problems=plines), open(os.path.join(tmp, 'unit.json'), 'w'))
            shutil.rmtree(cdir, ignore_errors=True); os.makedirs(os.path.dirname(cdir), exist_ok=True); os.replace(tmp, cdir)
        lifted += objs
    with open(os.path.join(src, 'lx32_image.c'), 'w') as f:
        f.write(c_image32(img, name, prefixes))
    with open(os.path.join(src, 'image.s'), 'w') as f:
        for k, (lo, b) in enumerate(img.chunks):
            open(os.path.join(src, f'image{k}.bin'), 'wb').write(bytes(b))
            f.write(f'.section __DATA,__lximg\n.p2align 14\n.globl _lx32_chunk_{k}\n_lx32_chunk_{k}:\n.incbin "image{k}.bin"\n')
        for k, m in enumerate(img.mods):
            if not img.shipped(m): continue
            shutil.copyfile(m.path, os.path.join(src, f'file{k}.so'))
            f.write(f'.section __TEXT,__lxfiles\n.p2align 4\n.globl _lx32_file_{k}\n_lx32_file_{k}:\n.incbin "file{k}.so"\n')
    objs = list(lifted)
    rt = os.path.join(src, 'rt'); os.makedirs(rt)
    for n in ('lx32_rt.c', 'lx32_sys.c', 'lx32_sig.c', 'lx_common.c', 'lr32_rt.c', 'lr32_excl.c'):
        shutil.copyfile(os.path.join(lin, n), os.path.join(rt, n))
        objs.append(compile_(os.path.join(rt, n), ['-O1']))
    objs.append(compile_(os.path.join(src, 'lx32_image.c'), ['-O1']))
    o = os.path.join(src, 'image.o')
    r = subprocess.run(['clang', '-arch', arch, '-c', 'image.s', '-o', o], cwd=src, capture_output=True, text=True)
    if r.returncode: raise SystemExit('elf2mac: image: ' + r.stderr[-1000:])
    objs.append(o)
    exe = os.path.join(out, name)
    r = subprocess.run(['clang', '-arch', arch, '-mmacosx-version-min=14.4', '-o', exe] + objs, capture_output=True, text=True)
    if r.returncode: raise SystemExit('elf2mac: link: ' + r.stderr[-2000:])
    subprocess.run(['codesign', '-s', '-', '-f', exe], capture_output=True)
    print('built', exe)
    return exe


# ================================================================ the 32-bit MIPS route (o32, mipsel; docs/LINUX.md 1c)
# A mipsel program (Debian's mipsel port: MIPS32 release 2, o32, the FPU in "any" mode, FPXX) is lifted by the mips64el
# front end in window mode (tools/glift/mips64.py with core.WINDOW: MIPS32 is the 32-bit subset of MIPS64, a 32-bit
# value kept sign-extended in a 64-bit register, every address an offset into the 32-bit window) and runs on the shared
# 32-bit Linux layer built with LX32_MIPS: o32 system calls by name onto the layer's (linux/lm32_rt.c), MIPS signal
# numbers and frames, UserLocal (rdhwr $29) as the thread pointer. Placement is the i386 route's: a fixed-address
# program at its own address, nothing moved. A glibc set is linked by Debian 12's lifted ld.so.1 at run time.
MIPSEL_LIBDIRS = ('lib/mipsel-linux-gnu', 'usr/lib/mipsel-linux-gnu', 'lib', 'usr/lib', 'usr/local/lib')
MIPSEL_GLIBC_SET = ('libc.so', 'libm.so', 'libpthread.so', 'libdl.so', 'librt.so', 'ld.so.1', 'libstdc++.so', 'libgcc_s.so')
MIPSEL_KIT_SLOTS = (('ld.so.1', 1), ('libc.so.6', 4), ('libm.so.6', 2), ('libgcc_s.so.1', 1), ('libstdc++.so.6', 4),
                    ('libpthread.so.0', 1), ('libdl.so.2', 1), ('librt.so.1', 1), ('libresolv.so.2', 1), ('libutil.so.1', 1),
                    ('libanl.so.1', 1), ('libnss_files.so.2', 1), ('libnss_dns.so.2', 1))
# mipsel left Debian with 13: Debian 12's (bookworm) packages, pinned as the others (SHA-256 as bookworm's mipsel
# index lists it, SHA-1 for snapshot.debian.org)
USERLAND_MIPSEL = (
    ('libc6_2.36-9+deb12u14_mipsel.deb', 'pool/main/g/glibc/', 'c1857cd91fd59d63c8fbd75b7a64397af81153d5a9972dfd2872e6764fbbb6a1', '5ba1f0fd6230cc69637ce157e598d16187b951c0'),
    ('libgcc-s1_12.2.0-14+deb12u1_mipsel.deb', 'pool/main/g/gcc-12/', '7f37e54a4d555eaf1bc7752b83768fcda526032755ffada77cd1ad79be181afc', 'e793d96910847063ec49152f31bdf3ca38eb5ae3'),
    ('libstdc++6_12.2.0-14+deb12u1_mipsel.deb', 'pool/main/g/gcc-12/', '71d9fddc165ae23ba9861fc57c87e6f450ba457044345a7ab4804a56c32046c9', 'd03f800d2eaac48fa994d6f3ca240756d5a6e7e7'),
)
MIPSEL_DEV = (
    ('libc6-dev_2.36-9+deb12u14_mipsel.deb', 'pool/main/g/glibc/', '97f8f0ba46d20f4ea4cdd4b182032ce37c0a23c0de8408fc08299b4fe23f2edd', '79fa764ef0c06a6a9f89b927c30e3131285f5bbc'),
    ('libgcc-12-dev_12.2.0-14+deb12u1_mipsel.deb', 'pool/main/g/gcc-12/', '3255a03db0fda8ff201c949de2dc48dc9a0cb2b138216e00c1db5293db9fe054', '240d954ac65566c0bfbe100c0caeeb443e57cf4e'),
)
KIT_DIR_MIPSEL = os.environ.get('DAISY_LINUX_KIT_MIPSEL') or os.path.expanduser('~/Library/Caches/DAISY/linux-kit/debian12-mipsel')
USERLAND['mipsel'] = USERLAND_MIPSEL; KIT_DIRS['mipsel'] = KIT_DIR_MIPSEL     # the glibc proof's kit and sysroot (glift_sysroot)
DT_MIPS_LOCAL_GOTNO, DT_MIPS_GOTSYM, DT_MIPS_SYMTABNO = 0x7000000a, 0x70000013, 0x70000011


def mipsel_kit(where=None, fetch=None):
    return userland_kit(where or KIT_DIR_MIPSEL, fetch, 'mipsel', USERLAND_MIPSEL)


def mipsel_check(e, path):
    """why a 32-bit MIPS ELF cannot be built, or None: o32, little-endian (big-endian is refused before), and an FPU
    mode the lift carries (64-bit FPU registers: FPXX, which Debian builds, or FP64; an FP32 object pairs the halves of a
    double in two registers)"""
    if e.type not in (2, 3): return f'{path}: ELF type {e.type} is not a program'
    fl = struct.unpack_from('<I', e.b, 36)[0]
    if fl & 0x20: return f'{path}: an n32 MIPS program (64-bit registers, 32-bit pointers): only o32 is lifted for 32-bit MIPS'
    if (fl >> 12) & 0xf not in (0, 1): return f'{path}: a 32-bit MIPS ELF with ABI {(fl >> 12) & 0xf} (only o32 is lifted)'
    if fl & 0x06000000: return f'{path}: MIPS16 or microMIPS code, which is not lifted (only the 32-bit instruction set is)'
    abf = next((s for s in e.shdrs if s['type'] == 0x7000002a), None)             # .MIPS.abiflags
    if abf and abf['size'] >= 24:
        fp = e.b[abf['offset'] + 7]
        if fp in (1, 2):   # Val_GNU_MIPS_ABI_FP_DOUBLE: FP32 (doubles in even/odd pairs)
            return f'{path}: an FP32 (FR=0) MIPS program: its doubles are pairs of 32-bit FPU registers, which the lift (64-bit FPU registers) does not carry'
    return None


def _seeds_mips32(e, b, lo, bias, code):
    """(seeds, functions) of one o32 module, at placed addresses: function symbols, the .eh_frame function starts, the
    entry, the init/fini arrays and DT_INIT/DT_FINI, every word of the module's data that points into its code (the
    local GOT, the global GOT's lazy stubs, the init arrays, function pointers in tables), and the stub sections"""
    sys.path.insert(0, os.path.join(H, 'tools', 'glift'))
    import core as gc
    inside = lambda a: any(x <= a < y for x, y in code)
    seeds = {v + bias for v, _ in gc.symbol_starts(e.b)} | {v + bias for v in gc.fde_starts(e.b)} | {v + bias for v in gc.stub_starts(e.b)}
    if e.entry: seeds.add(e.entry + bias)
    for t in (DT_INIT, DT_FINI):
        if t in e.dyn: seeds.add(e.dyn[t][0] + bias)
    for p in e.phdrs:
        if p['type'] != PT_LOAD or p['flags'] & 1: continue
        a0 = p['vaddr'] - lo
        for o in range(a0 + (-a0 & 3), a0 + p['filesz'] - 3, 4):
            v = struct.unpack_from('<I', b, o)[0]
            if not v & 3 and inside(v + bias): seeds.add(v + bias)          # instructions are words on word boundaries
    return {s for s in seeds if inside(s) and not s & 3}, []


class MipsImage:
    """a static o32 program (fixed-address or static-pie) in the window, placed as ElfImage32 places an i386 one"""

    def __init__(self, path):
        data = open(path, 'rb').read()
        self.elf = e = Elf(data, path); self.path = path
        if (e.cls, e.machine) != (32, 8): raise SystemExit(f'{path}: not a 32-bit MIPS ELF ({EM.get(e.machine, e.machine)}, {e.cls}-bit)')
        if e.interp: raise SystemExit(f'{path}: dynamically linked ({e.interp}): LinkMips')
        loads, lo, hi = _span(e)
        self.bias = 0 if e.type == 2 else I386_PIE_AT - lo
        if hi + self.bias > I386_TOP or lo + self.bias < 0x10000:
            raise SystemExit(f'{path}: its segments ({lo + self.bias:#x}-{hi + self.bias:#x}) are outside the 32-bit window the runtime gives a program')
        self.chunks = [(lo + self.bias, _mod_bytes(e, loads, lo, hi))]
        self.code = _code_ranges(e, loads, self.bias)
        self.seeds, self.funcs = _seeds_mips32(e, self.chunks[0][1], lo, self.bias, self.code)
        self.entry = self.start = e.entry + self.bias
        ph = next((p for p in e.phdrs if p['type'] == PT_PHDR), None)
        self.phdr = ph['vaddr'] + self.bias if ph else (e.phoff + loads[0]['vaddr'] - loads[0]['offset'] + self.bias
                                                         if loads[0]['offset'] <= e.phoff else 0)
        self.end = hi + self.bias
        self.mods, self.ldso = [], None
        self.units = [('lma', [(path, self.bias)], (lo + self.bias, hi + self.bias), None)]

    def shipped(self, m): return False


class LinkMips(Link32):
    """an o32 program and its libraries as a glibc set: Link32 with MIPS's machine, library folders and kit slots"""
    EM, ARCH, LIBDIRS, SLOTS, GLIBC_SET = 8, 'MIPS', MIPSEL_LIBDIRS, MIPSEL_KIT_SLOTS, MIPSEL_GLIBC_SET

    def seeds_of(self, m, b, code, lookup):
        return _seeds_mips32(m.e, b, m.lo, m.bias, code)

    @property
    def units(self):
        """(prefix, [(file, bias)], (lo, hi), module): the program and the package's libraries are one unit each; each
        kit library in its slot is its own, cacheable"""
        return [((f'lm_{hashlib.sha256(m.e.b).hexdigest()[:16]}' if m.slot is not None else f'lmu{k}'), [(m.path, m.bias)],
                 (m.lo + m.bias, m.hi + m.bias), m) for k, m in enumerate(self.mods)]


def mipsel_fingerprint():
    """what a cached o32 unit's compiled code depends on besides the library's bytes and slot"""
    import inspect
    h = hashlib.sha256()
    for f in ('tools/glift/core.py', 'tools/glift/mips64.py', 'linux/mp_cpu.h', 'linux/lm32_cpu.h'):
        h.update(open(os.path.join(H, f), 'rb').read())
    for f in (Elf, Module, Link32, LinkMips, _seeds_mips32, MipsImage, build_mipsel):
        h.update(inspect.getsource(f).encode())
    h.update(subprocess.run(['clang', '--version'], capture_output=True, text=True).stdout.encode())
    return h.hexdigest()


def build_mipsel(elf, out, name=None, arch='arm64', root=None, kit=None, dlopen=(), cache=True):
    """a 32-bit MIPS (o32, mipsel) Linux program -> a native Mac program at <out>/<name> (docs/LINUX.md 1c): static as it
    is, dynamic as a glibc set with Debian 12's mipsel ld.so.1, libc and the GCC runtime from the mipsel userland kit
    when the package lacks them"""
    from concurrent.futures import ThreadPoolExecutor
    if arch not in ('arm64', 'x86_64'): raise SystemExit(f'elf2mac: --arch {arch}: arm64 or x86_64')
    sys.path.insert(0, os.path.join(H, 'tools', 'glift'))
    import core as gc, mips64
    hdr = Elf(open(elf, 'rb').read(), elf)
    why = mipsel_check(hdr, elf)
    if why: raise SystemExit('elf2mac: ' + why)
    name = name or os.path.basename(elf)
    out = os.path.abspath(out); src = os.path.join(out, 'src'); shutil.rmtree(src, ignore_errors=True); os.makedirs(src)
    t0 = time.time()
    if hdr.interp:
        try: img = LinkMips(elf, root, kit, dlopen, work=os.path.join(src, 'work'))
        except SystemExit as ex:
            if kit or 'come from the Linux userland kit' not in str(ex): raise
            kit = mipsel_kit(); print(f'elf2mac: mipsel glibc from the userland kit ({kit})')
            img = LinkMips(elf, root, kit, dlopen, work=os.path.join(src, 'work'))
        for m in img.mods:
            w = mipsel_check(m.e, m.path)
            if w and 'not a program' not in w: raise SystemExit('elf2mac: ' + w)
        print(f'linked (MIPS): {", ".join(f"{m.name} at {m.bias + m.lo:#x}" for m in img.mods)}')
        for n, why_ in img.dlopened: print(f'  dlopen: {n} ({why_})')
        units = img.units
    else:
        img = MipsImage(elf)
        units = img.units
    lin = os.path.join(H, 'linux')
    pm = [f'-ffile-prefix-map={out}=.', f'-ffile-prefix-map={H}=daisy']
    cc = ['clang', '-arch', arch, '-mmacosx-version-min=14.4', '-c', '-Wno-everything', '-DLX32_MIPS'] + pm + ['-I', lin]

    def compile_(f, opt, extra=()):
        o = f.rsplit('.', 1)[0] + '.o'
        r = subprocess.run(cc + list(extra) + opt + [f, '-o', o], capture_output=True, text=True)
        if r.returncode: raise SystemExit(f'elf2mac: compile {os.path.basename(f)}:\n{r.stderr[-2000:]}')
        return o

    fp = mipsel_fingerprint() if hdr.interp and cache else None
    lifted, prefixes, spans = [], [], []
    jobs = max(1, min(8, (os.cpu_count() or 2) - 1))
    gc.WINDOW = True
    try:
        for prefix, files, (ulo, uhi), m in units:
            prefixes.append(prefix)
            t1 = time.time()
            mips64.STARTS.clear(); mips64._FILES.clear()
            insns = []
            for path, bias in files: insns += mips64.disassemble(path, bias)
            insns.sort(key=lambda t: t[0])
            at = {x for x, n_, _ in insns if n_ not in mips64.DATA}
            if not at: raise SystemExit(f'elf2mac: {files[0][0]}: no code')
            seeds = {s for s in img.seeds if s in at} | mips64.code_pointers(insns, at)
            glift_dump(prefix, insns, at, seeds, mips64.STARTS)
            cdir = None
            if m is not None and m.slot is not None and fp:
                # the key covers what discovery found (seeds and region starts), as build_a64's does: a change in
                # discovery never serves a unit lifted without its entries
                disc = hashlib.sha256(' '.join(map(str, sorted(seeds) + sorted(mips64.STARTS))).encode()).hexdigest()
                cdir = os.path.join(LIFT_CACHE + '-mipsel', hashlib.sha256(f'{fp} {arch} {disc} {hashlib.sha256(m.e.b).hexdigest()} {m.slot:#x}'.encode()).hexdigest()[:32])
                meta = os.path.join(cdir, 'unit.json')
                if os.path.isfile(meta):
                    info = json.load(open(meta))
                    lifted += [os.path.join(cdir, f) for f in info['objects']]; spans.append((prefix, ulo, uhi))
                    print(f'{m.name}: lifted code from the cache ({info["instructions"]} instructions)')
                    continue
            ue = img.start if img.start in at else (img.entry if img.entry in at else min(seeds or at))
            mods_ir, info = mips64.lift(insns, seeds, ue, arch, tab=f'la_entries_{prefix}')
            what = m.name if m is not None else os.path.basename(elf)
            print(f'{what} (MIPS o32, {arch}): {info["instructions"]} instructions in {info["regions"]} regions, {info["entries"]} entry points'
                  + (f', {len(info["unlifted"])} not lifted' if info['unlifted'] else ''))
            for pc, w in info['unlifted'][:12]: print(f'  not lifted at {pc:#x}: {w}')
            ud = os.path.join(src, prefix); os.makedirs(ud)
            irs = []
            for fn, text in mods_ir:
                p_ = os.path.join(ud, fn); open(p_, 'w').write(text); irs.append(p_)
            with ThreadPoolExecutor(jobs) as ex:
                uo = list(ex.map(lambda p_: compile_(p_, ['-O2', '-Wno-override-module'] + mips64.cflags(arch)), irs))
            print(f'  {prefix}: lifted and compiled in {time.time() - t1:.0f} s')
            if cdir:
                tmp = cdir + f'.tmp{os.getpid()}'; shutil.rmtree(tmp, ignore_errors=True); os.makedirs(tmp)
                for o in uo: shutil.copyfile(o, os.path.join(tmp, os.path.basename(o)))
                json.dump(dict(objects=[os.path.basename(o) for o in uo], instructions=info['instructions']), open(os.path.join(tmp, 'unit.json'), 'w'))
                shutil.rmtree(cdir, ignore_errors=True); os.makedirs(os.path.dirname(cdir), exist_ok=True); os.replace(tmp, cdir)
                uo = [os.path.join(cdir, os.path.basename(o)) for o in uo]
            lifted += uo; spans.append((prefix, ulo, uhi))
    finally:
        gc.WINDOW = False
        mips64.STARTS.clear(); mips64._FILES.clear()
    with open(os.path.join(src, 'lx32_image.c'), 'w') as f:
        f.write(c_image32(img, name, prefixes) +
                ''.join(f'extern const la_entry la_entries_{p}[]; extern const uint64_t la_entries_{p}_n;\n'
                        f'const lx32_moddesc {p}_mod = {{{lo_:#x}ull, {hi_:#x}ull, la_entries_{p}, &la_entries_{p}_n}};\n' for p, lo_, hi_ in spans))
    with open(os.path.join(src, 'image.s'), 'w') as f:
        for k, (lo, b) in enumerate(img.chunks):
            open(os.path.join(src, f'image{k}.bin'), 'wb').write(bytes(b))
            f.write(f'.section __DATA,__lximg\n.p2align 14\n.globl _lx32_chunk_{k}\n_lx32_chunk_{k}:\n.incbin "image{k}.bin"\n')
        for k, m in enumerate(img.mods):
            if not img.shipped(m): continue
            shutil.copyfile(m.path, os.path.join(src, f'file{k}.so'))
            f.write(f'.section __TEXT,__lxfiles\n.p2align 4\n.globl _lx32_file_{k}\n_lx32_file_{k}:\n.incbin "file{k}.so"\n')
    objs = list(lifted)
    rt = os.path.join(src, 'rt'); os.makedirs(rt)
    for n in ('lx32_rt.c', 'lx32_sys.c', 'lx32_sig.c', 'lx_common.c', 'lm32_rt.c', 'mp_fp.c'):
        shutil.copyfile(os.path.join(lin, n), os.path.join(rt, n))
        objs.append(compile_(os.path.join(rt, n), ['-O1']))
    objs.append(compile_(os.path.join(src, 'lx32_image.c'), ['-O1']))
    o = os.path.join(src, 'image.o')
    r = subprocess.run(['clang', '-arch', arch, '-c', 'image.s', '-o', o], cwd=src, capture_output=True, text=True)
    if r.returncode: raise SystemExit('elf2mac: image: ' + r.stderr[-1000:])
    objs.append(o)
    exe = os.path.join(out, name)
    r = subprocess.run(['clang', '-arch', arch, '-mmacosx-version-min=14.4', '-o', exe] + objs, capture_output=True, text=True)
    if r.returncode: raise SystemExit('elf2mac: link: ' + r.stderr[-2000:])
    subprocess.run(['codesign', '-s', '-', '-f', exe], capture_output=True)
    print(f'built {exe} in {time.time() - t0:.0f} s')
    return exe


# ---------------------------------------------------------------- arm64 Linux programs (tools/a64lift/la64.py)
def a64_check(e, path):
    """why an arm64 ELF cannot be built, or None"""
    if e.cls != 64 or e.machine != 183: return f'{path}: not a 64-bit arm64 ELF ({EM.get(e.machine, e.machine)}, {e.cls}-bit)'
    if e.type not in (2, 3): return f'{path}: ELF type {e.type} is not a program'
    if e.interp and e.type != 3: return f'{path}: a dynamic arm64 program linked at a fixed address (not PIE): not in this step'
    return None


# the lifted routes: the arm64 one (tools/a64lift, vendored semantics) and the two tools/glift front ends. mod: the
# lifter module; rt: the runtime's C (linux/la_rt.c built with define for the machine); hdr: the register file
LIFT_ISA = {
    183: dict(mod='la64', bridge='lx_bridge.c', dir='a64lift', mach='arm64', define=[], hdr='la_cpu.h', cache='-a64',
              rt=('la_rt.c', 'la_neon.c', 'lx_sys.c', 'lx_common.c'),
              files=('tools/a64lift/la64.py', 'tools/a64lift/a64sem.py', 'linux/la_cpu.h')),
    243: dict(mod='rv64', bridge='lg_bridge.c', dir='glift', mach='riscv64', define=['-DLA_ISA_RV64'], hdr='rv_cpu.h', cache='-rv64',
              rt=('la_rt.c', 'rv_fp.c', 'lx_sys.c', 'lx_common.c'),
              files=('tools/glift/core.py', 'tools/glift/rv64.py', 'linux/rv_cpu.h')),
    8: dict(mod='mips64', bridge=None, dir='glift', mach='mips64el', define=['-DLA_ISA_MIPS64'], hdr='mp_cpu.h', cache='-mips64',
            rt=('la_rt.c', 'mp_fp.c', 'mp_abi.c', 'lx_sys.c', 'lx_common.c'),
            files=('tools/glift/core.py', 'tools/glift/mips64.py', 'linux/mp_cpu.h')),
    21: dict(mod='ppc64', bridge='lg_bridge.c', dir='glift', mach='ppc64le', define=['-DLA_ISA_PPC64'], hdr='pp_cpu.h', cache='-ppc64',
             rt=('la_rt.c', 'pp_vec.c', 'lx_sys.c', 'lx_common.c'),
             files=('tools/glift/core.py', 'tools/glift/ppc64.py', 'linux/pp_cpu.h', 'linux/pp_vec_ops.h')),
}


def glift_check(e, path, I):
    """why a riscv64 or ppc64le ELF cannot be built, or None"""
    if e.type not in (2, 3): return f'{path}: ELF type {e.type} is not a program'
    if e.interp and e.type != 3: return f'{path}: a dynamic {I["mach"]} program linked at a fixed address (not PIE): not in this step'
    if e.machine == 8 and e.cls != 64: return f'{path}: 32-bit MIPS (o32) is not in this route'
    if e.machine == 21 and (struct.unpack_from('<I', e.b, 48)[0] & 3) not in (0, 2): return f'{path}: a ppc64 ELFv1 program (only ELFv2, little-endian, is lifted)'
    return None


def a64_fingerprint(I=None):
    """what a cached arm64 unit's compiled code depends on besides the library's bytes and slot: the lifter, and the
    code here that finds the unit's entry points (Elf, Module and Link read the seeds; build_a64 adds the code pointers).
    Without the second, a change to how seeds are found kept serving units lifted with the old seeds, missing the
    entries the new code finds (a computed jump then reaches no lifted code)."""
    import inspect
    h = hashlib.sha256()
    for f in (I or LIFT_ISA[183])['files']:
        h.update(open(os.path.join(H, f), 'rb').read())
    for f in (Elf, Module, Link, eh_scan, build_a64):
        h.update(inspect.getsource(f).encode())
    h.update(subprocess.run(['clang', '--version'], capture_output=True, text=True).stdout.encode())
    return h.hexdigest()


def glift_dump(pfx, insns, at, seeds, starts):
    """DAISY_GLIFT_DUMP=<folder>: what a glift unit was planned from (its instruction addresses, seeds and region
    starts), one gzipped JSON per unit, for tests/linux-glift/entrycheck.py to compare with its own replay"""
    d = os.environ.get('DAISY_GLIFT_DUMP')
    if not d: return
    import gzip
    os.makedirs(d, exist_ok=True)
    lo, hi = min(at), max(at)
    with gzip.open(os.path.join(d, f'{pfx}.json.gz'), 'wt') as f:
        json.dump(dict(insns=sorted(a for a, _, _ in insns), seeds=sorted(seeds), starts=sorted(x for x in starts if lo <= x <= hi)), f)


def build_a64(elf, out, name=None, arch='arm64', root=None, kit=None, dlopen=(), cache=True):
    """an arm64 Linux program -> a native Mac program at <out>/<name>, for arch arm64, x86_64 or universal (one lift
    per slice, then lipo). Every instruction is lifted to LLVM IR (tools/a64lift/la64.py) over the guest register file;
    system calls go to the Linux layer (linux/la_rt.c, linux/lx_sys.c). Static and static-pie programs are one unit. A
    dynamic one is linked at build time (Link, arm64 relocations) with the libraries its DT_NEEDED names, found in root
    (the package folder) and then kit (the arm64 userland kit, fetched and checked when glibc is needed): a glibc set is
    placed for ld.so to relocate at run time, each kit library in its slot is its own unit (lifted once, cached), the
    program and the package's libraries are one more; without glibc everything is relocated here."""
    from concurrent.futures import ThreadPoolExecutor
    import importlib
    if arch not in ('arm64', 'x86_64', 'universal'): raise SystemExit(f'elf2mac: --arch {arch}: arm64, x86_64 or universal')
    data = open(elf, 'rb').read(); e = Elf(data, elf)
    I = LIFT_ISA.get(e.machine) if e.cls == 64 else None
    why = a64_check(e, elf) if e.machine == 183 or I is None else glift_check(e, elf, I)
    if why: raise SystemExit('elf2mac: ' + why)
    sys.path.insert(0, os.path.join(H, 'tools', I['dir']))
    la64 = importlib.import_module(I['mod'])
    name = name or os.path.basename(elf)
    out = os.path.abspath(out); src = os.path.join(out, 'src'); shutil.rmtree(src, ignore_errors=True); os.makedirs(src)
    t0 = time.time(); link = None
    if e.interp:
        try: link = Link(elf, root, kit, dlopen, work=os.path.join(src, 'work'))
        except SystemExit as ex:
            if kit or not ('come from the Linux userland kit' in str(ex) or 'headers' in str(ex) and 'in the kit' in str(ex)): raise
            kit = userland_kit(mach=I['mach']); print(f'elf2mac: glibc from the {I["mach"]} userland kit ({kit})')
            link = Link(elf, root, kit, dlopen, work=os.path.join(src, 'work'))
        if e.machine == 8 and not link.ldso:
            raise SystemExit(f'elf2mac: {elf}: a mips64el program with libraries but without glibc is not in this route '
                             '(MIPS relocations and the implicit GOT are applied only by glibc\'s lifted ld.so)')
        print(f'linked: {", ".join(f"{m.name} at {m.bias + m.lo:#x}" for m in link.mods)}; init order {link.init_order}; '
              f'{len(link.inits)} start-up functions, {len(link.irel)} IRELATIVE, TLS {link.tls_size} bytes in {len(link.tls)} modules'
              + ('; ld.so does the relocations' if link.ldso else ''))
        for n, why_ in link.dlopened: print(f'  dlopen: {n} ({why_})')
        for w, ns in lib_sources(link, link.root, link.roots[1] if len(link.roots) > 1 else None).items(): print(f'  from {w}: {", ".join(ns)}')
        for n, why_a, nsym in link.absent: print(f'  absent: {n}: {why_a}; its {nsym} functions answer 0')
        for n, what, nfun, nref in link.bridged: print(f'  bridged: {n} -> the Mac\'s {what} ({nfun} functions, {nref} refused by name)')
        if not os.environ.get('DAISY_NO_MAC_LIBS'): mac_libs_soft({what for _, what, _, _ in link.bridged})
        for k, v in sorted(link.problems.items()): print(f'  PROBLEM {k}: {len(v)}: ' + ', '.join(map(str, v[:12])))
        seeds_all = {link.base + x for x in link.seeds}
        start = link.start + link.base
        units = [(pfx, [(m.path, m.bias) for m in mods], cacheable, mods) for pfx, mods, cacheable in link.units()]
        img, size = link.img, link.size
        chunks = [(m.lo + m.bias - LX_BASE, m.hi - m.lo) for m in link.mods]
        entry, phdr_ = link.entry + LX_BASE, (link.phdr + LX_BASE if link.phdr is not None else 0)
        problems = {}
    else:
        bias, lo, size, img, seeds_all, problems = la64.image(e, data)
        start = entry = e.entry + bias
        units = [('lxa', [(elf, bias)], False, None)]
        chunks = [(0, size)]
        loads = [p for p in e.phdrs if p['type'] == PT_LOAD]
        ph = next((p for p in e.phdrs if p['type'] == PT_PHDR), None)
        phdr_ = ph['vaddr'] + bias if ph else (e.phoff + loads[0]['vaddr'] - loads[0]['offset'] + bias if loads[0]['offset'] <= e.phoff else 0)
    for k, v in sorted(problems.items()): print(f'  PROBLEM {k}: {len(v)}')
    with open(os.path.join(src, 'image.s'), 'w') as f:
        for k, (o, n) in enumerate(chunks):
            open(os.path.join(src, f'image{k}.bin'), 'wb').write(bytes(img[o:o + n]))
            f.write(f'.section __DATA,__lximg\n.p2align 14\n.globl _lx_chunk_{k}\n_lx_chunk_{k}:\n.incbin "image{k}.bin"\n')
        for k, m in enumerate(link.mods if link else ()):
            if not link.shipped(m): continue
            shutil.copyfile(m.path, os.path.join(src, f'file{k}.so'))
            f.write(f'.section __TEXT,__lxfiles\n.p2align 4\n.globl _lx_file_{k}\n_lx_file_{k}:\n.incbin "file{k}.so"\n')
    pm = [f'-ffile-prefix-map={out}=.', f'-ffile-prefix-map={H}=daisy']
    inc = ['-I', os.path.join(H, 'runtime', 'arm64'), '-I', os.path.join(H, 'linux')]
    jobs = max(1, int(os.environ.get('DAISY_JOBS', '0') or 0) or min(4, os.cpu_count() or 1))
    fp = a64_fingerprint(I) if cache else None
    disasm = {}
    slices = ['arm64', 'x86_64'] if arch == 'universal' else [arch]
    exes = []
    for a in slices:
        sd = os.path.join(src, a); os.makedirs(sd)
        objs, spans = [], []
        def cc(srcf, extra, odir=sd):
            o = os.path.join(odir, os.path.basename(srcf).rsplit('.', 1)[0] + '.o')
            r = subprocess.run(['clang', '-arch', a, '-mmacosx-version-min=14.4', '-c', '-Wno-everything'] + pm + extra + [srcf, '-o', o],
                               capture_output=True, text=True)
            if r.returncode: raise SystemExit(f'elf2mac: compile {os.path.basename(srcf)} ({a}):\n{r.stderr[-2000:]}')
            return o
        for pfx, mods, cacheable, lmods in units:
            insns = []
            for path, b in mods:
                if (path, b) not in disasm: disasm[path, b] = la64.disassemble(path, b)
                insns += disasm[path, b]
            insns.sort(key=lambda t: t[0])
            if not insns: continue
            at = {x for x, m_, _ in insns if m_ not in la64.DATA}
            seeds = {x for x in seeds_all if x in at} | la64.code_pointers(insns, at)
            ue = start if start in at else (entry if entry in at else min(seeds or at))
            glift_dump(pfx, insns, at, seeds, getattr(la64, 'STARTS', ()))
            cdir = None
            if cacheable and fp:
                # what discovery found is part of the key too: the seeds and region starts inside this unit. A change to
                # how they are found (a new kind of stub, a new code pointer) then misses the cache even where the
                # sources the fingerprint hashes did not change, instead of serving a unit without the new entries
                lo_u, hi_u = min(at), max(at)
                disc = hashlib.sha256(' '.join(map(str, sorted(seeds) + sorted(x for x in getattr(la64, 'STARTS', ()) if lo_u <= x <= hi_u))).encode()).hexdigest()
                key = hashlib.sha256(f'{fp} {a} {disc} {" ".join(hashlib.sha256(m.e.b).hexdigest() + hex(m.bias) for m in lmods)}'.encode()).hexdigest()[:32]
                cdir = os.path.join(LIFT_CACHE + I['cache'], key)
                meta = os.path.join(cdir, 'unit.json')
                if os.path.isfile(meta):
                    info = json.load(open(meta))
                    objs += [os.path.join(cdir, f) for f in info['objects']]; spans.append((pfx, *info['span']))
                    print(f'{pfx} ({a}): lifted code from the cache ({info["instructions"]} instructions)')
                    continue
            t1 = time.time()
            mods_ir, info = la64.lift(insns, seeds, ue, a, tab=f'la_entries_{pfx}')
            what = ', '.join(m.name for m in lmods) if lmods else os.path.basename(elf)
            print(f'{what} ({a}): {e.kind() if not link else "unit " + pfx}, {info["instructions"]} instructions in {info["regions"]} regions, '
                  f'{info["entries"]} entry points' + (f', {len(info["unlifted"])} not lifted' if info['unlifted'] else ''))
            for pc, w in info['unlifted'][:12]: print(f'  not lifted at {pc:#x}: {w}')
            ud = os.path.join(sd, pfx); os.makedirs(ud)
            files = []
            for fn, text in mods_ir:
                p_ = os.path.join(ud, fn); open(p_, 'w').write(text); files.append(p_)
            with ThreadPoolExecutor(jobs) as ex:
                uo = list(ex.map(lambda p_: cc(p_, ['-O2', '-Wno-override-module'] + la64.cflags(a), ud), files))
            print(f'  {pfx}: lifted and compiled in {time.time() - t1:.0f} s')
            if cdir:
                tmp = cdir + f'.tmp{os.getpid()}'; shutil.rmtree(tmp, ignore_errors=True); os.makedirs(tmp)
                for o in uo: shutil.copyfile(o, os.path.join(tmp, os.path.basename(o)))
                json.dump(dict(objects=[os.path.basename(o) for o in uo], instructions=info['instructions'], span=list(info['span'])),
                          open(os.path.join(tmp, 'unit.json'), 'w'))
                shutil.rmtree(cdir, ignore_errors=True); os.makedirs(os.path.dirname(cdir), exist_ok=True); os.replace(tmp, cdir)
            objs += uo; spans.append((pfx, *info['span']))
        with open(os.path.join(sd, 'la_image.c'), 'w') as f:
            f.write(f'/* generated by tools/elf2mac.py - do not edit */\n#include "lx.h"\n#include "{I["hdr"]}"\n' + (link.c_tables() if link else '') +
                    ''.join(f'extern const uint8_t lx_chunk_{k}[];\n' for k in range(len(chunks))) +
                    'static const lx_chunk lx_chunks[] = {' + ', '.join(f'{{{o:#x}ull, {n:#x}ull, lx_chunk_{k}}}' for k, (o, n) in enumerate(chunks)) + '};\n' +
                    f'const lx_image lx_img_desc = {{{LX_BASE:#x}ull, {size:#x}ull, {entry:#x}ull, {phdr_:#x}ull, {e.phnum}, {e.phentsize}, '
                    f'{json.dumps(name)}, {"&lx_link_desc" if link else "0"}, {len(chunks)}, lx_chunks, 0, 0}};\n' +
                    ''.join(f'extern const la_entry la_entries_{p}[]; extern const uint64_t la_entries_{p}_n;\n' for p, _, _ in spans) +
                    'const la_unit la_units[] = {' + ', '.join(f'{{{lo_:#x}ull, {hi_:#x}ull, la_entries_{p}, &la_entries_{p}_n}}' for p, lo_, hi_ in spans) + '};\n' +
                    f'const uint32_t la_nunits = {len(spans)};\n'
                    f'const uint64_t la_hwcap = {la64.HWCAP:#x}ull, la_hwcap2 = {la64.HWCAP2:#x}ull;\n' +
                    (f'const uint64_t rv_hwprobe_ext = {la64.RV_HWPROBE_EXT:#x}ull;\n' if hasattr(la64, 'RV_HWPROBE_EXT') else ''))
        objs.append(cc(os.path.join(sd, 'la_image.c'), ['-O1'] + inc + I['define']))
        rt = list(I['rt']) + ([I['bridge'], 'lx_audio.c'] if link and I.get('bridge') else [])
        for n in rt: objs.append(cc(os.path.join(H, 'linux', n), ['-O1'] + inc + I['define']))
        fw = []
        if link and I.get('bridge'):
            # the X11 layer, as the x86-64 route builds it: its Xlib half with the kit's own X11 and GL headers
            xinc = os.path.join(src, 'x11inc')
            for r in (link.roots[1:] + link.roots[:1]):
                for sub in ('X11', 'GL', 'KHR', 'xcb'):
                    p_ = os.path.join(r, 'usr', 'include', sub)
                    if os.path.isdir(p_) and not os.path.isdir(os.path.join(xinc, sub)): shutil.copytree(p_, os.path.join(xinc, sub), symlinks=False)
            for n in ('lx_x11.c', 'lx_x11mac.m'):
                objs.append(cc(os.path.join(H, 'linux', n), ['-O1', '-fno-objc-arc'] + inc + (['-I', xinc] if n.endswith('.c') and os.path.isdir(xinc) else [])))
            for f_ in ('AudioToolbox', 'Cocoa', 'QuartzCore', 'CoreText', 'OpenGL'): fw += ['-framework', f_]
        o = os.path.join(sd, 'image.o')
        r = subprocess.run(['clang', '-arch', a, '-mmacosx-version-min=14.4', '-c', 'image.s', '-o', o], cwd=src, capture_output=True, text=True)
        if r.returncode: raise SystemExit('elf2mac: image: ' + r.stderr[-1000:])
        objs.append(o)
        exe = os.path.join(sd, name)
        r = subprocess.run(['clang', '-arch', a, '-mmacosx-version-min=14.4', '-o', exe] + objs + fw, capture_output=True, text=True)
        if r.returncode: raise SystemExit(f'elf2mac: link ({a}): ' + r.stderr[-2000:])
        exes.append(exe)
    exe = os.path.join(out, name)
    if len(exes) == 1: shutil.copyfile(exes[0], exe)
    else:
        r = subprocess.run(['lipo', '-create', '-output', exe] + exes, capture_output=True, text=True)
        if r.returncode: raise SystemExit('elf2mac: lipo: ' + r.stderr[-1000:])
    os.chmod(exe, 0o755)
    subprocess.run(['codesign', '-s', '-', '-f', exe], capture_output=True)
    print(f'built {exe} ({"+".join(slices)}) in {time.time() - t0:.0f} s')
    return exe


def hostile_package_arms(arm, d):
    """a package's own bytes chose these: a link it wrote earlier that later names go through, symbol names written into
    an assembler file, and a RuntimeRepo that would swap the runtime's key"""
    out_ = os.path.join(d, 'hp-outside'); os.makedirs(out_)
    R = _Root(os.path.join(d, 'hp-root'))
    R.link('a', out_); R.file('a/b/c/x', b'x'); R.dir('a/q/r')
    arm('a link the package wrote (a -> outside) is never written or made folders through (a/b/c/x, a/q/r): nothing appears outside',
        os.listdir(out_) == [] and len(R.skipped) == 2, (os.listdir(out_), R.skipped))
    hostile = 'wl_x\n.incbin "/etc/hosts"\n'
    w = asm_safe({'wl_display_connect': ('', 2, 0), hostile: ('', 2, 0), 'wl_y': ('BAD\nVER', 2, 0)}, 'test')
    s_ = ''
    try: make_absent('libwayland-client.so.0', {'wl_display_connect': (None, 2, 0), hostile: (None, 2, 0)}, os.path.join(d, 'hp-absent'))
    except SystemExit: pass                                            # the toolchain is not needed for this arm
    try: s_ = open(os.path.join(d, 'hp-absent', 'libwayland-client.so.0.s')).read()
    except OSError: pass
    arm('a symbol name holding a newline and an assembler directive (.incbin of a file on this Mac) never reaches the '
        'absent library\'s assembler file; plain names do', list(w) == ['wl_display_connect'] and 'incbin' not in s_ and 'wl_display_connect:' in s_, (list(w), s_[:200]))
    page = b'[Flatpak Repo]\nUrl=https://evil.example.invalid/repo\nGPGKey=\n'
    r1 = runtime_repo_source('http://rt.example.invalid/x.flatpakrepo', 'https://app/', 'APPKEY', False, get=lambda u: page)
    r2 = runtime_repo_source('https://rt.example.invalid/x.flatpakrepo', 'https://app/', 'APPKEY', False, get=lambda u: page)
    r3 = runtime_repo_source('https://rt.example.invalid/x.flatpakrepo', 'https://app/', 'APPKEY', False,
                             get=lambda u: b'[Flatpak Repo]\nUrl=https://rt/repo\nGPGKey=RTKEY\n')
    import openpgp as _P, ostree as _O
    arm('openpgp.py\'s and ostree.py\'s own selftests pass (exact RSA padding, Ed25519 encodings, the hash list, subkey '
        'back-signatures; decompression bombs, a tree named 2^41 times)', _P.selftest() == 0 and _O.selftest() == 0, '')
    arm('a RuntimeRepo over plain http is not used for a signed app; an empty GPGKey keeps the app\'s key; a real one is taken',
        r1 == ('https://app/', 'APPKEY', r1[2]) and r1[2] and r2 == ('https://evil.example.invalid/repo', 'APPKEY', None)
        and r3 == ('https://rt/repo', 'RTKEY', None), (r1, r2, r3))


def glift_arms(arm, d):
    """the riscv64 and ppc64le routes (tools/glift): register files, decoders against encodings llvm-mc made, the
    frame on tiny instruction lists (and its two switches turned off as negative controls), the lui move of a
    fixed-address riscv64 program, the probes lifted and run here (and a planted wrong semantics caught), the system
    call numbers, the routes, and one lift of every instruction shape in Debian's libraries when the kit is here"""
    import contextlib
    sys.path.insert(0, os.path.join(H, 'tools', 'glift'))
    import core as gc, rv64, ppc64
    host = 'arm64' if os.uname().machine == 'arm64' else 'x86_64'
    rh, ph = open(os.path.join(H, 'linux', 'rv_cpu.h')).read(), open(os.path.join(H, 'linux', 'pp_cpu.h')).read()
    arm('rv_cpu.h and pp_cpu.h assert the offsets the IR uses',
        all(w in rh for w in (f'offsetof(la_cpu, pc) == {rv64.OFF_PC}', f'offsetof(la_cpu, f) == {rv64.OFF_F}', f'offsetof(la_cpu, res_addr) == {rv64.OFF_RES}', f'sizeof(la_cpu) == {rv64.CPU_SIZE}'))
        and all(w in ph for w in (f'offsetof(la_cpu, lr) == {ppc64.OFF_LR}', f'offsetof(la_cpu, cr) == {ppc64.OFF_CR}', f'offsetof(la_cpu, so) == {ppc64.OFF_SO}',
                                  f'offsetof(la_cpu, fpscr) == {ppc64.OFF_FPSCR}', f'offsetof(la_cpu, res_addr) == {ppc64.OFF_RES}', f'offsetof(la_cpu, vsr) == {ppc64.OFF_VSR}',
                                  f'sizeof(la_cpu) == {ppc64.CPU_SIZE}')), '')
    # encodings from llvm-mc (--mattr=+c,+d,+a,+zba,+zbb,+zbs,+zicond; --mcpu=pwr8), with the name and kind each decodes to
    rvk = [('0808', 'addi', 'seq'), ('33c5c520', 'sh2add', 'seq'), ('13d57528', 'orc.b', 'seq'), ('2fa50514', 'lr.w', 'seq'),
           ('531505c2', 'fcvt.w.d', 'seq'), ('33f5c50e', 'czero.nez', 'seq'), ('8280', 'jalr', 'ret'), ('8297', 'jalr', 'icall'),
           ('0000', 'unimp', 'trap'), ('43f5c56a', 'fmadd.d', 'seq'), ('2f35b6e0', 'amomaxu.d', 'seq'), ('2265', 'ld', 'seq'),
           ('13d5856b', 'rev8', 'seq'), ('1b953508', 'slli.uw', 'seq')]
    got = [(h, (lambda i: (i.name, i.kind) if i else None)(rv64.decode(bytes.fromhex(h), 0, 0x1000))) for h, _, _ in rvk]
    arm('riscv64: compressed, Zba, Zbb, Zicond, A, F/D words decode to their instructions and control kinds',
        all(g == (n, k) for (h, g), (_, n, k) in zip(got, rvk)), [g for g in got])
    ins = rv64.decode(bytes.fromhex('0808'), 0, 0x1000)
    arm('c.addi4spn a0, sp, 16 is addi a0 (x10), sp, 16 at two bytes', (ins.size, ins.f) == (2, dict(rd=10, rs1=2, imm=16)), (ins.size, ins.f))
    arm('a word that is no riscv64 instruction decodes to nothing (negative control)', rv64.decode(bytes.fromhex('7f000000'), 0, 0) is None, '')
    ppk = [('2000804e', 'bclr', 'ret'), ('2104804e', 'bcctr', 'icall'), ('2000824d', 'bclr', 'cret'), ('9e28647c', 'isel', 'seq'),
           ('08006484', 'lwzu', 'seq'), ('ad29647c', 'stdcx.', 'seq'), ('2c448378', 'rldimi', 'seq'), ('501a22f0', 'xxpermdi', 'seq'),
           ('2b192210', 'vperm', 'seq'), ('9826237c', 'lxvd2x', 'seq'), ('6600237c', 'mfvsrd', 'seq'), ('1e1020fc', 'fctiwz', 'seq'),
           ('02000044', 'sc', 'sys'), ('a603697c', 'mtspr', 'seq'), ('2600607c', 'mfcr', 'seq')]
    got = [(lambda i: (i.name, i.kind) if i else None)(ppc64.decode(bytes.fromhex(h), 0, 0x1000)) for h, _, _ in ppk]
    arm('ppc64le: branch forms, fixed point, larx/stcx., VMX, VSX, FP and sc decode to their instructions and kinds',
        got == [(n, k) for _, n, k in ppk], got)
    ins = ppc64.decode(bytes.fromhex('2c448378'), 0, 0)
    arm('rldimi 3, 4, 8, 48: the MD form\'s split 6-bit fields read back (sh 8, mb 48)', (ins.f['sh'], ins.f['m']) == (8, 48), ins.f)
    arm('the vector and VSX operation numbers are linux/pp_vec_ops.h as tools/elf2mac.py gen-header makes it',
        open(os.path.join(H, 'linux', 'pp_vec_ops.h')).read() == ppc64.ops_header(), '')

    # the frame on a tiny riscv64 program: a call, ecall, a load, a CSR it does not carry, a computed jump, a loop
    def rv(addr, hx): return rv64.decode(bytes.fromhex(hx), 0, addr)
    enc = __import__('struct')
    def jal(addr, rd, tgt):
        o = tgt - addr; w = ((o >> 20) & 1) << 31 | ((o >> 1) & 0x3ff) << 21 | ((o >> 11) & 1) << 20 | ((o >> 12) & 0xff) << 12 | rd << 7 | 0x6f
        return rv64.decode(enc.pack('<I', w), 0, addr)
    prog = [jal(0x1000, 1, 0x2000), rv(0x1004, '73000000'), rv(0x1008, '83b50500'), rv(0x100c, '7325007c'),
            rv(0x1010, '67800000'), rv(0x2000, '13051500'), rv(0x2004, '67800700'), rv(0x2008, '67800000')]
    tri = [(i.addr, i.name, i) for i in prog]
    mods, info = rv64.lift(tri, {0x2000}, 0x1000, 'arm64')
    ir = '\n'.join(t for _, t in mods)
    r1 = ir[ir.index('define void @R_1000'):ir.index('define void @R_2000')]
    arm('a jal sets ra and leaves by a guaranteed tail call into the callee\'s region; its return address is an entry',
        'store i64 4100, ptr %r_x1' in r1 and 'musttail call void @R_2000(ptr %cpu)' in r1 and 'i64 4100, label %L1004' in r1, '')
    arm('ecall is the Linux layer with every register in la_cpu (la_svc)', 'call i32 @la_svc(ptr %cpu, i64 4104)' in r1, '')
    arm('before a load the registers written since the last such point and its pc go to la_cpu (precise faults)',
        'store i64 4104, ptr %pp' in r1, '')
    arm('a CSR Linux code may not use stops there by name, and the rest still lifts',
        [a for a, _ in info['unlifted']] == [0x100c] and '@la_unlifted(ptr %cpu, i64 4108' in r1 and 'define void @R_2000' in ir, info['unlifted'])
    tab = mods[-1][1]
    arm('a region with a computed jump (jr a5) makes each of its instructions an entry point',
        all(f'i64 {a}, ptr @R_2000' in tab for a in (0x2000, 0x2004, 0x2008)), '')
    loop = [rv(0x3000, '1305f5ff'), rv(0x3004, 'e31e05fe')]            # addi a0, a0, -1; bnez a0, 0x3000
    lm, _ = rv64.lift([(i.addr, i.name, i) for i in loop], {0x3000}, 0x3000, 'arm64')
    arm('a loop\'s back edge tests lx_sig_flag (a signal is taken inside a long loop)', 'load volatile i32, ptr @lx_sig_flag' in lm[0][1], '')
    gc.BACKEDGE = False
    try: lm2, _ = rv64.lift([(i.addr, i.name, i) for i in loop], {0x3000}, 0x3000, 'arm64')
    finally: gc.BACKEDGE = True
    arm('negative control: with BACKEDGE off the same loop has no check', 'load volatile i32, ptr @lx_sig_flag' not in lm2[0][1], '')
    gc.PRECISE = False
    try: pm, _ = rv64.lift(tri, {0x2000}, 0x1000, 'arm64')
    finally: gc.PRECISE = True
    arm('negative control: with PRECISE off no pc is stored before the load', 'store i64 4104, ptr %pp' not in pm[0][1], '')
    # lui in a fixed-address program: inside the program's span (widened by the low 12 bits' reach) it moves
    li = rv64.decode(bytes.fromhex('37350100'), 0, 0x1000)               # lui a0, 0x13
    li.f['move'] = (0x10000 - 0x800, 0x13000 + 0x800, 0x10000000000 - 0x10000)
    lo_ = rv64.decode(bytes.fromhex('37050500'), 0, 0x1004)              # lui a0, 0x50: outside
    lo_.f['move'] = li.f['move']
    mm, _ = rv64.lift([(0x1000, 'lui', li), (0x1004, 'lui', lo_)], {0x1000}, 0x1000, 'arm64')
    arm('a fixed-address riscv64 program\'s lui of an address in it moves with it; one outside it does not (negative control)',
        f'store i64 {0x10000000000 - 0x10000 + 0x13000}, ptr %r_x10' in mm[0][1] and 'store i64 327680, ptr %r_x10' in mm[0][1], '')
    # ppc64le frame: sc, the get-pc idiom, bdnz, blr
    def pp(addr, hx): return ppc64.decode(bytes.fromhex(hx), 0, addr)
    pprog = [pp(0x1000, '05009f42'), pp(0x1004, '02000044'), pp(0x1008, 'f8ff0042'), pp(0x100c, '2000804e')]
    pmods, pinfo = ppc64.lift([(i.addr, i.name, i) for i in pprog], set(), 0x1000, 'arm64')
    pir = pmods[0][1]
    arm('ppc64le: bcl 20,31,$+4 only writes LR (no call); sc is la_svc; bdnz decrements CTR and loops; blr leaves through la_go',
        [i.kind for i in pprog] == ['seq', 'sys', 'cond', 'ret'] and 'call i32 @la_svc(ptr %cpu, i64 4104)' in pir and
        'sub i64' in pir and 'musttail call void @la_go' in pir, [i.kind for i in pprog])
    ok, errs = True, []
    for a in ('arm64', 'x86_64'):
        for n, t in rv64.lift(tri, {0x2000}, 0x1000, a)[0] + ppc64.lift([(i.addr, i.name, i) for i in pprog], set(), 0x1000, a)[0]:
            pth = os.path.join(d, f'g-{a}-{n}'); open(pth, 'w').write(t)
            r = subprocess.run(['clang', '-target', f'{a}-apple-macos14.4', '-O1', '-c', '-x', 'ir', pth, '-o', pth + '.o', '-Wno-override-module'],
                               capture_output=True, text=True)
            if r.returncode: ok = False; errs.append(f'{a} {n}: {r.stderr[-300:]}')
    arm('the lifted riscv64 and ppc64le modules compile for arm64 and for x86_64', ok, errs)

    # system calls and routes
    arm('the ppc64 numbers the probe uses map to the layer\'s names, and riscv64 uses the generic (arm64) column',
        (PPC64_NR['write'], PPC64_NR['exit_group'], PPC64_NR['clone'], PPC64_NR['rt_sigaction'], PPC64_NR['openat'], PPC64_NR['mmap']) == (4, 234, 120, 173, 286, 90)
        and 'lx_ppc_ids[LX_PPC_COUNT]' in open(os.path.join(H, 'linux', 'lx_sysnr.h')).read(), '')
    rd_ = os.path.join(d, 'gr'); os.makedirs(rd_)
    def put(n, b): pth = os.path.join(rd_, n); open(pth, 'wb').write(b); return pth
    f1 = identify(put('rvs', _elf(machine=243, etype=2, payload=b'\x13\x00\x00\x00' * 8)))
    f2 = identify(put('ppd', _elf(machine=21, etype=3, interp='/lib64/ld64.so.2', needed=['libc.so.6'], pie=True)))
    arm('a static riscv64 ELF takes the riscv64 lift route; a dynamic ppc64le one the ppc64le dynamic route',
        f1['machine'] == 'riscv64' and f1['route'] == 'lift-riscv64' and f2['machine'] == 'ppc64le' and f2['route'] == 'lift-ppc64le-dynamic',
        (f1['route'], f2['route']))
    v1 = bytearray(_elf(machine=21, etype=2, payload=b'\x00' * 16)); struct.pack_into('<I', v1, 48, 1)
    e1 = Elf(bytes(v1), 'v1')
    arm('a ppc64 ELFv1 program is refused by name (only ELFv2 is lifted)', 'ELFv1' in (glift_check(e1, 'v1', LIFT_ISA[21]) or ''), '')

    # the probes: lifted for this Mac, run, compared line by line; the Intel slice under Rosetta; a planted wrong
    # semantics must turn a check BAD (a probe that cannot fail proves nothing)
    for sub, prog_, isa_mod, plant in (('linux-rv64', 'rvprobe', rv64, 'canon'), ('linux-ppc64', 'ppprobe', ppc64, 'cmpb')):
        t = os.path.join(H, 'tests', sub); pd = os.path.join(d, sub); os.makedirs(pd, exist_ok=True)
        r = subprocess.run(['sh', os.path.join(t, 'build.sh'), pd], capture_output=True, text=True)
        src = pd if r.returncode == 0 else os.path.join(t, 'prebuilt')
        if r.returncode: print(f'note: {prog_} from tests/{sub}/prebuilt (no cross compiler here: {(r.stderr.strip().splitlines() or ["?"])[-1][:120]})')
        want = open(os.path.join(t, prog_ + '.expect')).read()
        for f in (prog_, prog_ + '-pie'):
            with contextlib.redirect_stdout(io.StringIO()):
                exe = build_a64(os.path.join(src, f), os.path.join(pd, 'o-' + f), 'probe', host, cache=False)
            r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
            arm(f'the {isa_mod.NAME} probe ({f}) lifted for {host} passes every check and exits 7',
                r.stdout == want and r.returncode == 7, f'rc={r.returncode} {r.stderr[-200:]} ' + ' | '.join(x for x in r.stdout.splitlines() if x.startswith('BAD'))[:300])
        if host == 'arm64' and subprocess.run(['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0:
            with contextlib.redirect_stdout(io.StringIO()):
                exe = build_a64(os.path.join(src, prog_), os.path.join(pd, 'o-x86'), 'probe', 'x86_64', cache=False)
            r = subprocess.run(['arch', '-x86_64', exe], capture_output=True, text=True, timeout=60)
            arm(f'the same {isa_mod.NAME} probe lifted for x86_64 (run under Rosetta here) passes and exits 7',
                r.stdout == want and r.returncode == 7, f'rc={r.returncode} {r.stderr[-200:]}')
        else:
            print(f'UNKNOWN the x86_64 slice of the {isa_mod.NAME} probe did not run here (no Rosetta); run the selftest on an Intel Mac')
        if plant == 'canon': saved = isa_mod.CANON_D; isa_mod.CANON_D = 0x7ff0000000000000
        else:   # cmpb lifted as a plain xor
            saved = isa_mod.SEM['cmpb']
            isa_mod.SEM['cmpb'] = lambda c, ins, f: isa_mod.W(c, f['ra'], c.v(f"xor i64 {isa_mod.R(c, f['rs'])}, {isa_mod.R(c, f['rb'])}"))
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                exe = build_a64(os.path.join(src, prog_), os.path.join(pd, 'o-plant'), 'probe', host, cache=False)
            r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
        finally:
            if plant == 'canon': isa_mod.CANON_D = saved
            else: isa_mod.SEM['cmpb'] = saved
        badw = 'BAD canonical-nan' if plant == 'canon' else 'BAD cmpb'
        arm(f'negative control: a planted wrong {isa_mod.NAME} semantics ({plant}) turns its check BAD and the probe fails',
            badw in r.stdout and r.returncode == 1, f'rc={r.returncode} ' + r.stdout[-200:])

    # one lift of every instruction shape in Debian's libraries (the kit, when this Mac has fetched it): each must
    # compile, and what stops by name must be only what the program is never told it has (POWER9 and later, TM)
    for mach, isa_mod in (('riscv64', rv64), ('ppc64le', ppc64)):
        kit = KIT_DIRS[mach]
        sub = 'riscv64-linux-gnu' if mach == 'riscv64' else 'powerpc64le-linux-gnu'
        libs = [os.path.join(kit, 'usr', 'lib', sub, n) for n in ('libc.so.6', 'libm.so.6', 'libstdc++.so.6')]
        if not all(os.path.isfile(x) for x in libs):
            print(f'UNKNOWN the {mach} shape census did not run: no {mach} userland kit in {kit} (tools/elf2mac.py userland_kit fetches it)')
            continue
        samples = {}
        for k_, f in enumerate(libs):
            for a, n, i in isa_mod.disassemble(f, k_ << 32):
                if n in gc.DATA: continue
                key = (n, i.kind, i.f.get('bo'), i.f.get('lk'), i.f.get('csr'), i.f.get('rd') == 0, i.f.get('rm'), i.f.get('oe'), i.f.get('rc'), i.f.get('spr'))
                samples.setdefault(key, i)
        ins = sorted(samples.values(), key=lambda i: i.addr)
        ms, inf = isa_mod.lift([(i.addr, i.name, i) for i in ins], {i.addr for i in ins}, ins[0].addr, host)
        errs = []
        for n, t in ms:
            pth = os.path.join(d, f'census-{mach}-{n}'); open(pth, 'w').write(t)
            r = subprocess.run(['clang', '-target', f'{host}-apple-macos14.4', '-O0', '-c', '-x', 'ir', pth, '-o', pth + '.o', '-Wno-override-module'], capture_output=True, text=True)
            if r.returncode: errs.append(r.stderr[-300:])
        stray = [w for _, w in inf['unlifted'] if 'POWER9' not in w and 'scv' not in w and 'mfspr 131' not in w]
        arm(f'every instruction shape in Debian\'s {mach} libc, libm and libstdc++ ({len(ins)} shapes) lifts and compiles; '
            f'only POWER9-and-later and transactional-memory ones stop by name', not errs and not stray, (errs[:2], stray[:6]))


def glift_bridge_arms(arm, d, host):
    """riscv64 and ppc64le with libraries: the stub libraries written without an assembler, each machine's calling
    convention read from C headers (and refused by name where the Mac's differs), a program with its own library and a
    bridged one through the build-time linker (TLS by each psABI, an ifunc, an init) on both slices, the Wayland
    stand-in, a planted wrong class caught, and a big-endian ppc64 (ELFv1) program named and refused"""
    import contextlib
    for mach, words in (('riscv64', (0x00088293, 0x4c5808b7, 0x0038889b, 0x00000073, 0x00008067)),
                        ('ppc64le', (0x3c004c58, 0x60000003, 0x44000002, 0x4e800020))):
        code = stub_code(mach, 'bridge', LX_BRIDGE_NR + 3)
        arm(f'the {mach} bridge stub is the system call LX_BRIDGE_NR + id' + (' (the eighth argument kept in t0)' if mach == 'riscv64' else ' (in r0, no argument)'),
            struct.unpack(f'<{len(code) // 4}I', code) == words, [hex(w) for w in struct.unpack(f'<{len(code) // 4}I', code)])
        so = os.path.join(d, f'stub-{mach}.so')
        open(so, 'wb').write(elf_so(mach, 'libx.so.1', [('f1', code), ('f2', stub_code(mach, 'zero'))], [('o1', 40)],
                                    {'f1': 'X_1', 'o1': 'X_2', '__v': 'X_3'}, 'LX_BRIDGE'))
        m = Module(so, open(so, 'rb').read())
        got = {nm: (typ, m.vdef.get(m.versym[k] & 0x7fff)) for k, (nm, val, sz, typ, bind, shn) in enumerate(m.syms) if nm}
        arm(f'a {mach} stub library written here reads back as a shared object: functions and data with their versions, '
            f'every version node the program asks for (an unused one too), the soname',
            got == {'f1': (2, 'X_1'), 'f2': (2, 'LX_BRIDGE'), 'o1': (1, 'X_2')} and 'X_3' in m.vdef.values() and m.name == 'libx.so.1'
            and m.mach == mach, (got, m.vdef, m.name))
    # each machine's classes from a header
    hd = os.path.join(d, 'gbr.h')
    open(hd, 'w').write('typedef struct { double a, b; } g_dd;\ntypedef struct { float x, y, z; } g_f3;\n'
                        'typedef struct { float f; int i; } g_fi;\ntypedef struct { long v[5]; } g_big;\n'
                        'typedef struct { double a, b, c; } g_d3;\ntypedef struct { float a, b, c, d, e; } g_f5;\n'
                        'extern g_dd gb_dd(g_dd v);\nextern g_f3 gb_f3(g_f3 v);\nextern g_fi gb_fi(g_fi v);\nextern g_big gb_big(long s);\n'
                        'extern void gb_bigarg(g_big v);\nextern long double gb_ld(long double v);\nextern char gb_ch(char c);\n'
                        'extern void gb_d3(g_d3 v);\nextern void gb_f5(g_f5 v);\n')
    rv = {k: v for k, v in c_api([hd], r'gb_\w+', 'extern', 'riscv64').items()}
    pp = {k: v for k, v in c_api([hd], r'gb_\w+', 'extern', 'ppc64le').items()}
    arm('riscv64 classes: two doubles in fa registers, three floats as integer-register bytes to a Mac aggregate, a '
        'float and an integer member refused, 40 bytes through the caller\'s buffer, char unsigned',
        rv['gb_dd'] == ('W2W2', '') and rv['gb_f3'] == ('E12:ii:f3;E12:ii:f3;', '') and 'fa and an a register' in rv['gb_fi'][1]
        and rv['gb_big'] == ('X40;p', '') and rv['gb_ch'] == ('bb', '') and 'by reference' in rv['gb_d3'][1], rv)
    arm('ppc64le classes: aggregates of floats in FPRs, a mixed one in a GPR, a structure over 16 bytes by value refused '
        'as an argument, five floats refused; long double refused on both (negative controls)',
        pp['gb_dd'] == ('W2W2', '') and pp['gb_f3'] == ('w3w3', '') and pp['gb_fi'] == ('pp', '') and pp['gb_big'] == ('X40;p', '')
        and 'POWER passes its bytes' in pp['gb_bigarg'][1] and '5 members' in pp['gb_f5'][1]
        and 'long double' in rv['gb_ld'][1] and 'long double' in pp['gb_ld'][1], pp)
    # the programs: tests/linux-glift/dyn, rebuilt when this Mac has the cross compiler, else the prebuilt ones
    t = os.path.join(H, 'tests', 'linux-glift', 'dyn'); a64 = os.path.join(H, 'tests', 'linux-a64', 'dyn')
    want = open(os.path.join(t, 'dynprog.expect')).read()
    slices = [host] + (['x86_64'] if host == 'arm64' and subprocess.run(['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0 else [])
    BRIDGES['libdaisybr.so.1'] = dict(name='daisytest', headers=['usr/include/daisybr.h'], export=r'br_\w+')
    try:
        for mach in ('riscv64', 'ppc64le'):
            dd = os.path.join(d, f'gdyn-{mach}')
            r = subprocess.run(['sh', os.path.join(t, 'build.sh'), mach, dd], capture_output=True, text=True)
            if r.returncode: shutil.rmtree(dd, ignore_errors=True); shutil.copytree(os.path.join(t, 'prebuilt', mach), dd)
            L = Link(os.path.join(dd, 'dynprog'), dd, work=os.path.join(dd, 'w'))
            tp = {m.name: m.tpoff for m in L.tls}
            wtp = {'riscv64': {'dynprog': 0, 'libdyn.so': 8}, 'ppc64le': {'dynprog': -0x7000, 'libdyn.so': -0x7000 + 8}}[mach]
            lib_ = next(m for m in L.mods if m.name == 'libdyn.so'); T = MACH[mach]['rel']
            dtp = [struct.unpack_from('<Q', L.img, off + lib_.bias - L.base)[0] for off, ty, si, add in lib_.rela() if ty == T['DTPOFF']]
            arm(f'{mach} with libraries, no glibc: TLS blocks where its psABI puts them (tp offsets {wtp}), DTPREL biased by '
                f'{MACH[mach]["dtv"]:#x}, an IRELATIVE pair and an init, nothing unresolved',
                tp == wtp and dtp and all(v == (-MACH[mach]['dtv']) & (2 ** 64 - 1) for v in dtp) and len(L.irel) == 1 and len(L.inits) == 1
                and not L.problems and not L.ldso, (tp, [hex(v) for v in dtp], L.irel, L.problems))
            for a in slices:
                lib = os.path.join(dd, f'libdaisybr_{a}.dylib')
                subprocess.run(['clang', '-arch', a, '-dynamiclib', '-O1', '-I', a64, os.path.join(a64, 'daisybr_mac.c'), '-o', lib], check=True)
                with contextlib.redirect_stdout(io.StringIO()):
                    exe = build_a64(os.path.join(dd, 'dynprog'), os.path.join(dd, 'o-' + a), 'dynprog', a, root=dd, cache=False)
                r = subprocess.run((['arch', '-x86_64'] if a != host else []) + [exe], capture_output=True, text=True, timeout=60, env=dict(os.environ, DAISY_TESTLIB=lib))
                arm(f'a dynamic {mach} program with its own library and a bridged one, lifted for {a}' + (' (under Rosetta)' if a != host else '')
                    + ', prints its expected lines and exits 9', r.stdout == want and r.returncode == 9,
                    f'rc={r.returncode} {r.stderr[-200:]} diff: ' + ' | '.join(x for x in r.stdout.splitlines() if x + '\n' not in want)[:300])
            # negative control: br_vadd's three floats carried as plain integer words (the Mac reads float registers)
            orig = c_api
            def planted(paths, export, decl='extern', mach_='x86_64'):
                out = orig(paths, export, decl, mach_)
                if 'br_vadd' in out: out['br_vadd'] = ('pppp', '')
                return out
            globals()['c_api'] = planted
            try:
                lib = os.path.join(dd, f'libdaisybr_{host}.dylib')
                with contextlib.redirect_stdout(io.StringIO()):
                    exe = build_a64(os.path.join(dd, 'dynprog'), os.path.join(dd, 'o-plant'), 'dynprog', host, root=dd, cache=False)
                r = subprocess.run([exe], capture_output=True, text=True, timeout=60, env=dict(os.environ, DAISY_TESTLIB=lib))
            finally:
                globals()['c_api'] = orig
            arm(f'negative control ({mach}): the same structure carried with the wrong class gives another vadd line',
                'vadd_x1000 70302000' not in r.stdout and 'sum9 936' in r.stdout, r.stdout[-300:])
            # the Wayland stand-in
            Lw = Link(os.path.join(dd, 'wlprog'), dd, work=os.path.join(dd, 'ww'))
            with contextlib.redirect_stdout(io.StringIO()):
                exe = build_a64(os.path.join(dd, 'wlprog'), os.path.join(dd, 'o-wl'), 'wlprog', host, root=dd, cache=False)
            r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
            arm(f'a {mach} program linking libwayland-client gets the absent stand-in (written here): no display, zeroed '
                f'interface data, and the build log says why', r.stdout == 'wl 0 0\n' and r.returncode == 9 and Lw.absent
                and 'Wayland' in Lw.absent[0][1], (r.returncode, r.stdout, r.stderr[-200:], Lw.absent))
    finally:
        BRIDGES.pop('libdaisybr.so.1', None)
    # big-endian ppc64 (ELFv1): named and refused, never taken for something else
    be = bytearray(64); be[0:4] = b'\x7fELF'; be[4] = 2; be[5] = 2; be[6] = 1
    struct.pack_into('>HH', be, 16, 2, 21); struct.pack_into('>I', be, 48, 1)
    pth = os.path.join(d, 'be-ppc64'); open(pth, 'wb').write(bytes(be) + bytes(64))
    f = identify(pth)
    try: build(pth, os.path.join(d, 'be-out')); berr = ''
    except SystemExit as ex: berr = str(ex)
    arm('a big-endian ppc64 program (ELFv1) is identified with its machine and refused by name, by identify and by build',
        f.get('machine') == 'ppc64' and f.get('endian') == 'big' and 'ELFv1' in f['route'] and f['route'].startswith('refused')
        and 'ELFv1' in berr, (f, berr))



def glift_mipsel_arms(arm, d, host):
    """the mipsel (o32) route: the system call table, the signal numbering both ways, the refusals (n32, FP32, MIPS16 or
    microMIPS), the no-libc probe lifted in window mode and run on both slices (a planted wrong NaN caught), and every
    instruction shape in Debian 12's mipsel libraries lifted and compiled in window mode when the kit is here"""
    import contextlib, re as re_
    sys.path.insert(0, os.path.join(H, 'tools', 'glift'))
    import core as gc, mips64
    hp = os.path.join(H, 'linux', 'lm32_sysnr.h')
    arm('linux/lm32_sysnr.h is the header MIPS_O32_SYSCALLS makes (gen-header-mips)', os.path.exists(hp) and open(hp).read() == gen_header_mips())
    on = {e[0]: e[1] for e in MIPS_O32_SYSCALLS}
    want = dict(read=3, write=4, pipe=42, rt_sigaction=194, mmap2=210, fstat64=215, exit_group=246, set_thread_area=283, openat=288)
    i386 = {n for n, _, _ in I386_SYSCALLS}
    arm('the o32 table holds o32 numbers less 4000 (write 4, rt_sigaction 194, mmap2 210, exit_group 246, set_thread_area 283, '
        'openat 288), one name per number, each naming a call the 32-bit layer has',
        all(on.get(k) == v for k, v in want.items()) and len(on) == len(set(on.values()))
        and all((e[2] if len(e) > 2 else e[0]) in i386 for e in MIPS_O32_SYSCALLS), {k: on.get(k) for k in want})
    src = open(os.path.join(H, 'linux', 'lm32_rt.c')).read()
    tab = lambda n: [int(x) for x in re_.search(n + r'\[32\] = \{([^}]*)\}', src).group(1).replace('\n', ' ').split(',')]
    m2g, g2m = tab('m2g'), tab('g2m')
    mips = dict(USR1=16, USR2=17, CHLD=18, WINCH=20, URG=21, IO=22, STOP=23, TSTP=24, CONT=25, BUS=10, SYS=12, PWR=19)
    gen = dict(USR1=10, USR2=12, CHLD=17, WINCH=28, URG=23, IO=29, STOP=19, TSTP=20, CONT=18, BUS=7, SYS=31, PWR=30)
    arm('signal numbers: MIPS -> generic and back are inverse permutations of 1-31, and name the same signals (USR1 16/10, '
        'CHLD 18/17, STOP 23/19, CONT 25/18, BUS 10/7, SYS 12/31, ...)',
        sorted(m2g[1:]) == list(range(1, 32)) and all(g2m[m2g[k]] == k for k in range(1, 32)) and all(m2g[mips[n]] == gen[n] for n in mips),
        (m2g, g2m))
    jr_ = mips64.decode(bytes.fromhex('09f82003' + '00000000'), 0, 0xe0015000)        # jalr $25 at 0xe0015000 (a kit slot)
    outs = []
    for w_ in (True, False):
        gc.WINDOW = w_
        try: outs.append(mips64.lift([(jr_.addr, jr_.name, jr_)], {jr_.addr}, jr_.addr, host)[0][0][1])
        finally: gc.WINDOW = False
    arm('o32: a return address above 2 GB is written sign-extended (0xffffffffe0015008), as a MIPS64 processor writes ra in '
        '32-bit code; ld.so\'s lazy resolver compares it with sign-extended map bounds (the n64 lift keeps it as it is)',
        'store i64 -536784888, ptr %r_r31' in outs[0] and 'store i64 3758182408, ptr %r_r31' in outs[1], '')
    pre = os.path.join(H, 'tests', 'linux-mipsel', 'prebuilt', 'mlprobe')
    b = bytearray(open(pre, 'rb').read())
    rd_ = os.path.join(d, 'mlr'); os.makedirs(rd_, exist_ok=True)
    def variant(nm, fix):
        x = bytearray(b); fix(x); p_ = os.path.join(rd_, nm); open(p_, 'wb').write(x); return mipsel_check(Elf(bytes(x), p_), p_) or ''
    def fp32(x):
        e_ = Elf(bytes(x), 'x'); s_ = next(s for s in e_.shdrs if s['type'] == 0x7000002a); x[s_['offset'] + 7] = 1
    ok_ = mipsel_check(Elf(bytes(b), pre), pre)
    n32 = variant('n32', lambda x: struct.pack_into('<I', x, 36, struct.unpack_from('<I', x, 36)[0] | 0x20))
    mm = variant('mm', lambda x: struct.pack_into('<I', x, 36, struct.unpack_from('<I', x, 36)[0] | 0x02000000))
    f32 = variant('fp32', fp32)
    arm('the o32 FPXX probe is accepted; an n32 program, microMIPS code and an FP32 (paired-register doubles) program are '
        'each refused by name', ok_ is None and 'n32' in n32 and 'microMIPS' in mm and 'FP32' in f32, (ok_, n32, mm, f32))
    t = os.path.join(H, 'tests', 'linux-mipsel'); pd = os.path.join(d, 'mipsel'); os.makedirs(pd, exist_ok=True)
    r = subprocess.run(['sh', os.path.join(t, 'build.sh'), pd], capture_output=True, text=True)
    srcd = pd if r.returncode == 0 else os.path.join(t, 'prebuilt')
    want_out = open(os.path.join(t, 'mlprobe.expect')).read()
    with contextlib.redirect_stdout(io.StringIO()):
        exe = build_mipsel(os.path.join(srcd, 'mlprobe'), os.path.join(pd, 'o'), 'probe', host, cache=False)
    r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    arm(f'the mipsel probe lifted for {host} passes every check (delay slots, HI/LO, release 2 bit fields, unaligned, ll/sc, '
        f'the legacy NaN, unfused madd, FCC branches, rdhwr, a3 errors in MIPS numbers, pipe in v0/v1, mmap2\'s stack '
        f'arguments, stat64, SIGUSR1 = 16, MIPS sigaction and mask bits) and exits 7',
        r.stdout == want_out and r.returncode == 7, f'rc={r.returncode} {r.stderr[-200:]} ' + ' | '.join(x for x in r.stdout.splitlines() if x.startswith('BAD'))[:300])
    if host == 'arm64' and subprocess.run(['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0:
        with contextlib.redirect_stdout(io.StringIO()):
            exe = build_mipsel(os.path.join(srcd, 'mlprobe'), os.path.join(pd, 'o-x86'), 'probe', 'x86_64', cache=False)
        r = subprocess.run(['arch', '-x86_64', exe], capture_output=True, text=True, timeout=60)
        arm('the same mipsel probe lifted for x86_64 (under Rosetta here) passes and exits 7', r.stdout == want_out and r.returncode == 7,
            f'rc={r.returncode} {r.stderr[-200:]}')
    saved = mips64.NAN_D; mips64.NAN_D = 0x7ff8000000000000
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            exe = build_mipsel(os.path.join(srcd, 'mlprobe'), os.path.join(pd, 'o-plant'), 'probe', host, cache=False)
        r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    finally:
        mips64.NAN_D = saved
    arm('negative control: the host\'s NaN in place of MIPS\'s legacy one turns that check BAD and the mipsel probe fails',
        'BAD default-nan' in r.stdout and r.returncode == 1, r.stdout[-200:])
    kit = KIT_DIR_MIPSEL
    libs = [next((os.path.join(kit, sub, 'mipsel-linux-gnu', n) for sub in ('lib', 'usr/lib')
                  if os.path.isfile(os.path.join(kit, sub, 'mipsel-linux-gnu', n))), '') for n in ('libc.so.6', 'libm.so.6', 'libstdc++.so.6', 'ld.so.1')]
    if not all(libs):
        print(f'UNKNOWN the mipsel shape census did not run: no mipsel userland kit in {kit} (tools/elf2mac.py mipsel_kit fetches it)')
        return
    samples = {}
    for k_, f in enumerate(libs):
        for a, n, i in mips64.disassemble(f, k_ << 28):
            if n in gc.DATA: continue
            ds = i.f.get('ds')
            samples.setdefault((n, i.kind, ds.name if ds else None, i.f.get('likely'), i.f.get('cond'), i.f.get('hw')), i)
    ins = sorted(samples.values(), key=lambda i: i.addr)
    gc.WINDOW = True
    try: ms, inf = mips64.lift([(i.addr, i.name, i) for i in ins], {i.addr for i in ins}, ins[0].addr, host)
    finally: gc.WINDOW = False; mips64.STARTS.clear()
    errs = []
    for n, t_ in ms:
        pth = os.path.join(d, f'census-mipsel-{n}'); open(pth, 'w').write(t_)
        r = subprocess.run(['clang', '-target', f'{host}-apple-macos14.4', '-O0', '-c', '-x', 'ir', pth, '-o', pth + '.o', '-Wno-override-module'], capture_output=True, text=True)
        if r.returncode: errs.append(r.stderr[-300:])
    arm(f'every instruction shape in Debian 12\'s mipsel libc, libm, libstdc++ and ld.so ({len(ins)} shapes) lifts and compiles '
        f'in window mode, nothing stops by name', not errs and not inf['unlifted'], (errs[:2], inf['unlifted'][:6]))


def stub_arms(arm, d):
    """the stub libraries are written without an assembler or linker on every machine (a user's Mac has no ld.lld): a
    forwarding stub's jump reads exactly the GOT slot its GLOB_DAT relocation names, on x86-64 and arm64"""
    for mach in ('x86_64', 'arm64'):
        so = elf_so(mach, 'libt.so.1', [('t_zero', stub_code(mach, 'zero')), ('t_br', stub_code(mach, 'bridge', LX_BRIDGE_NR + 7))], [('t_obj', 40)],
                    None, 'LX_BRIDGE', [('t_fwd', 'vsnprintf')])
        e = Elf(so, 'libt.so.1')
        syms = {nm: (val, shn) for nm, val, sz, typ, bind, shn in e.symbols('.dynsym')}
        ro = e.off(e.dyn[7][0]); off, info, _ = struct.unpack_from('<QQq', so, ro)
        names = [nm for nm, *_ in e.symbols('.dynsym')]
        si = info >> 32; target = (names[si] if names and names[0] == '' else names[si - 1]) if si else None   # with or without the null entry
        at = syms['t_fwd'][0]; fo = e.off(at)
        if mach == 'x86_64':
            slot = at + 6 + struct.unpack_from('<i', so, fo + 2)[0] if so[fo:fo + 2] == b'\xff\x25' else None
        else:
            w0, w1 = struct.unpack_from('<II', so, fo)
            imm = ((w0 >> 29) & 3) | (((w0 >> 5) & 0x7ffff) << 2)
            slot = ((at >> 12) + imm << 12) + (((w1 >> 10) & 0xfff) << 3)
        arm(f'{mach}: a stub library written directly: its forwarding stub jumps through the GOT slot its GLOB_DAT relocation '
            f'fills with the C library\'s vsnprintf; bridged and zero stubs and a data symbol beside it',
            target == 'vsnprintf' and slot == off and (info & 0xffffffff) == (6 if mach == 'x86_64' else 1025)
            and syms['vsnprintf'][1] == 0 and syms['t_obj'][1] != 0 and 't_br' in syms, (mach, target, hex(off), slot and hex(slot)))
    arm('every absent X extension has the names it answers (ABSENT_PREFIX), every zero-answered name is a bridged '
        'library\'s (BRIDGE_ZERO), and a zero stub answers 0 on both machines',
        set(ABSENT_PREFIX) <= set(ABSENT_LIBS) and set(BRIDGE_ZERO) <= set(BRIDGES)
        and stub_code('x86_64', 'zero') == b'\x31\xc0\xc3' and stub_code('arm64', 'zero') == struct.pack('<II', 0xd2800000, 0xd65f03c0), '')



def gtk_arms(arm, d):
    """what a GTK program's Debian packages would have made at install: the compiled GSettings schemas (read back by
    GLib's own gsettings when this Mac has it: the same values, enums and ranges as GLib's own compiler gives) and
    gdk-pixbuf's loaders.cache naming the svg loader (which the build set then takes in)"""
    sys.path.insert(0, os.path.join(H, 'tools'))
    import gschema
    sd = os.path.join(d, 'gsch'); os.makedirs(sd)
    xml = """<schemalist gettext-domain="t">
  <enum id="t.Mode"><value nick="off" value="0"/><value nick="on" value="7"/></enum>
  <schema id="t.app" path="/t/app/"><child name="win" schema="t.app.win"/>
    <key name="mode" enum="t.Mode"><default>'on'</default></key>
    <key name="width" type="u"><range min="1" max="9000"/><default>640</default></key>
    <key name="recent" type="as"><default>['a', "b c"]</default></key>
    <key name="pos" type="(ii)"><default>(-1, 2)</default></key>
    <key name="ok" type="b"><default>true</default></key>
    <key name="name" type="s"><choices><choice value="x"/><choice value="y"/></choices><default>'y'</default></key>
  </schema>
  <schema id="t.app.win" path="/t/app/win/"><key name="max" type="b"><default>false</default></key></schema>
</schemalist>"""
    open(os.path.join(sd, 't.gschema.xml'), 'w').write(xml)
    b = gschema.compile_schemas(sd)
    arm('GSettings schemas compile without GLib: a GVDB file ("GVariant" header, root table of schemas)', b[:8] == b'GVariant' and len(b) > 200, len(b))
    gs = shutil.which('gsettings')
    if not gs:
        print('UNKNOWN the compiled schemas were not read back: no GLib gsettings on this Mac (brew install glib)')
    else:
        open(os.path.join(sd, 'gschemas.compiled'), 'wb').write(b)
        q = lambda *a: subprocess.run([gs, '--schemadir', sd] + list(a), capture_output=True, text=True,
                                      env=dict(os.environ, GSETTINGS_BACKEND='memory')).stdout.strip()
        got = q('list-recursively').splitlines()
        want = ["t.app mode 'on'", 't.app width uint32 640', "t.app recent ['a', 'b c']", 't.app pos (-1, 2)', 't.app ok true',
                "t.app name 'y'", 't.app.win max false']
        arm('GLib\'s own gsettings reads every key back from the file written here (enum, uint32, string array, tuple, '
            'boolean, choices, a child schema)', sorted(got) == sorted(want), got)
        arm('the enum and range tables are GLib\'s (gsettings range: enum \'off\' \'on\'; range u 1 9000) and the child is listed',
            q('range', 't.app', 'mode').split() == ['enum', "'off'", "'on'"] and q('range', 't.app', 'width').split() == ['range', 'u', '1', '9000']
            and q('list-children', 't.app').split() == ['win', 't.app.win'], (q('range', 't.app', 'mode'), q('list-children', 't.app')))
    rt = os.path.join(d, 'gtkroot'); ld = os.path.join(rt, 'usr/lib/x86_64-linux-gnu/gdk-pixbuf-2.0/2.10.0/loaders')
    os.makedirs(ld); open(os.path.join(ld, 'libpixbufloader_svg.so'), 'wb').write(b'\x7fELF')
    import contextlib
    with contextlib.redirect_stdout(io.StringIO()): deb_postinst(rt)
    cache = open(os.path.join(os.path.dirname(ld), 'loaders.cache')).read()
    arm('gdk-pixbuf\'s loaders.cache is written naming the svg loader by its path in the package (the build set reads '
        '.cache files for dlopen names)', cache.startswith('"/usr/lib/x86_64-linux-gnu/gdk-pixbuf-2.0/2.10.0/loaders/libpixbufloader_svg.so"\n"svg" 6'), cache[:120])

def glift_reach_arms(arm, d):
    global H
    """code a loaded pointer reaches, not a decoded call: a far call (auipc + jalr) names its target an entry; the stub
    sections (riscv64 .plt, ppc64 .glink lazy stubs) are entries; and the negative control: without them, the same
    addresses are not (without them the glibc proofs stop: no lifted code at a PLT stub and at a .glink stub)"""
    sys.path.insert(0, os.path.join(H, 'tools', 'glift'))
    import core as gc, rv64, ppc64
    b = bytes.fromhex('97f0fdff' + 'e780c01f')                            # auipc ra, -0x21; jalr ra, 0x1fc(ra) (libc 0x482f4)
    ins = [(0x482f4, 'auipc', rv64.decode(b, 0, 0x482f4)), (0x482f8, 'jalr', rv64.decode(b, 4, 0x482f8))]
    arm('riscv64: a far call (auipc + jalr) names its target, the PLT stub at 0x274f0, as code',
        rv64.code_pointers(ins, {0x274f0}) == {0x274f0}, rv64.code_pointers(ins, {0x274f0}))
    g = os.path.join(H, 'tests', 'linux-glift', 'glibc', 'prebuilt', 'ppc64le', 'gprog')
    data = open(g, 'rb').read()
    st = gc.stub_starts(data)
    ppc64.STARTS.clear(); dis = ppc64.disassemble(g, 0)
    at = {a for a, n, _ in dis if n not in ppc64.DATA}
    _, ent = gc.plan(dis, ppc64.code_pointers(dis, at), dis[0][0], ppc64.STARTS)
    _, ent0 = gc.plan(dis, ppc64.code_pointers(dis, at), dis[0][0], ppc64.STARTS - st)
    arm('ppc64le: every lazy-binding stub in .glink (0x11158 to 0x111d4) is an entry the .plt slots can reach; without '
        'the stub sections 0x111a0 is not (negative control)', 0x111a0 in st and 0x111a0 in ent and 0x11158 in ent and 0x111a0 not in ent0,
        (0x111a0 in st, 0x111a0 in ent, 0x111a0 in ent0))
    ppc64.STARTS.clear()
    # the lift cache: a glift unit's key moves when the front end's sources change (a copy of the tree with one byte
    # added to core.py gives another fingerprint)
    I_ = LIFT_ISA[243]; t_ = os.path.join(d, 'fp-tree')
    for f_ in I_['files']:
        os.makedirs(os.path.join(t_, os.path.dirname(f_)), exist_ok=True)
        shutil.copyfile(os.path.join(H, f_), os.path.join(t_, f_))
    h0 = H
    try:
        H = t_; fa = a64_fingerprint(I_)
        with open(os.path.join(t_, 'tools', 'glift', 'core.py'), 'a') as w_: w_.write('\n')
        fb = a64_fingerprint(I_)
    finally:
        H = h0
    arm('the glift lift cache key changes when tools/glift/core.py changes (a fingerprint of a tree copy before and after one '
        'added byte)', fa != fb and fa == a64_fingerprint(I_), (fa[:12], fb[:12]))
    # the entry table does not depend on the number of compile jobs: the riscv64 probe built with DAISY_JOBS=1 (as the
    # proofs run) and with 4 writes the same la_entries table
    import contextlib
    tabs = []
    for j in ('1', '4'):
        old = os.environ.get('DAISY_JOBS'); os.environ['DAISY_JOBS'] = j
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                build_a64(os.path.join(H, 'tests', 'linux-rv64', 'prebuilt', 'rvprobe'), os.path.join(d, f'jobs{j}'), 'probe',
                          'arm64' if os.uname().machine == 'arm64' else 'x86_64', cache=False)
        finally:
            if old is None: os.environ.pop('DAISY_JOBS', None)
            else: os.environ['DAISY_JOBS'] = old
        a_ = 'arm64' if os.uname().machine == 'arm64' else 'x86_64'
        tabs.append(open(os.path.join(d, f'jobs{j}', 'src', a_, 'lxa', 'la_entries_lxa.ll')).read())
    arm('one compile job or four: the riscv64 probe\'s entry table is the same text', tabs[0] == tabs[1] and tabs[0].count('ptr @R_') > 100,
        (len(tabs[0]), len(tabs[1])))
    import mips64
    g = os.path.join(H, 'tests', 'linux-glift', 'glibc', 'prebuilt', 'mips64el', 'gprog-static')
    data = open(g, 'rb').read(); e_ = Elf(data, g)
    got = next(s_ for s_ in e_.shdrs if s_.get('name') == '.got')
    slot = next(k for k in range(0, got['size'], 8) if struct.unpack_from('<Q', data, got['offset'] + k)[0] == 0xf0000)
    _, lo_, _, img0, _, _ = gc.image(e_, data, -1, -1)
    bias, lo_, _, img, _, _ = mips64.image(e_, data)
    v0 = struct.unpack_from('<Q', img0, got['addr'] - lo_ + slot)[0]; v1 = struct.unpack_from('<Q', img, got['addr'] - lo_ + slot)[0]
    arm('mips64el, a fixed-address glibc program: a GOT page entry past the program\'s end (0xf0000, for __malloc_initialized '
        'at 0xeb170) moves with it; the data scan alone leaves it (negative control: the fault at 0xeb170 without it)',
        v1 == 0xf0000 + bias and v0 == 0xf0000, (hex(v0), hex(v1)))
    mips64.STARTS.clear(); mips64._FILES.clear()
    dis = {x: i for x, n, i in mips64.disassemble(g, 0)}
    arm('mips64el, a fixed-address glibc program: a data word holding an unaligned value inside the code no longer restarts '
        'the sweep out of step (0xa6870 decodes as its ld)', 0xa6870 in dis and dis[0xa6870].name == 'ld'
        and not any(x & 3 for x in dis), (dis.get(0xa6870), sum(1 for x in dis if x & 3)))
    gm = os.path.join(H, 'tests', 'linux-glift', 'glibc', 'prebuilt', 'mipsel', 'gprog-static')
    mips64.STARTS.clear(); mips64._FILES.clear()
    dm = {x: i for x, n, i in mips64.disassemble(gm, 0)}
    arm('mipsel: a start that names a branch\'s delay slot keeps the pair (0x881e0, bgez with its slot, reached after '
        'ptmalloc_init returns) and decodes the slot on its own too', 0x881e0 in dm and dm[0x881e0].name == 'bgez' and 0x881e4 in dm,
        (dm.get(0x881e0), dm.get(0x881e4)))
    mips64.STARTS.clear(); mips64._FILES.clear()
    kit = KIT_DIRS['mips64el']
    ld = next((os.path.join(kit, sub, 'mips64el-linux-gnuabi64', 'ld.so.1') for sub in ('lib', 'usr/lib')
               if os.path.isfile(os.path.join(kit, sub, 'mips64el-linux-gnuabi64', 'ld.so.1'))), None)
    if not ld:
        print(f'UNKNOWN the mips64el ld.so entry arm did not run: no mips64el userland kit in {kit}')
    else:
        mips64.STARTS.clear(); dis = mips64.disassemble(ld, 0)
        arm('mips64el ld.so: the function at 0x1e728 (no symbol, reached only through a GOT word from _dl_start) is a region start',
            0x1e728 in mips64.STARTS and 0x1e728 in gc.data_code_words(open(ld, 'rb').read()), sorted(mips64.STARTS)[:4])
        at_ = {x for x, n, _ in dis if n not in mips64.DATA}
        cp = mips64.code_pointers(dis, at_)
        arm('mips64el ld.so: functions reached as a GOT page word plus an offset ($gp in $7 in a leaf: 0x174d0) '
            'are code pointers', 0x174d0 in cp, len(cp))
        mips64.STARTS.clear(); mips64._FILES.clear()


def glift_mips_arms(arm, d, host):
    """the mips64el route (tools/glift/mips64.py): words llvm-mc encoded decode to their instructions, a branch and its
    delay slot as one, a branch in a delay slot refused; the n64 numbers; the routes (32-bit and big-endian MIPS named
    and refused); the probe lifted and run on both slices, and a planted wrong semantics caught; every instruction
    shape in Debian 12's mips64el libraries lifted and compiled when the kit is here"""
    import contextlib
    sys.path.insert(0, os.path.join(H, 'tools', 'glift'))
    import core as gc, mips64
    mh = open(os.path.join(H, 'linux', 'mp_cpu.h')).read()
    arm('mp_cpu.h asserts the offsets the IR uses', all(w in mh for w in (f'offsetof(la_cpu, hi) == {mips64.OFF_HI}', f'offsetof(la_cpu, tp) == {mips64.OFF_TP}',
        f'offsetof(la_cpu, fcsr) == {mips64.OFF_FCSR}', f'offsetof(la_cpu, f) == {mips64.OFF_F}', f'sizeof(la_cpu) == {mips64.CPU_SIZE}')), '')
    words = [('f0ffbd67', 'daddiu'), ('0339627c', 'dext'), ('067a627c', 'dinsu'), ('03008288', 'lwl'), ('000082c0', 'll'),
             ('35102446', 'c.5.d'), ('2120464c', 'madd.d'), ('0d100046', 'trunc.w.s'), ('3be8037c', 'rdhwr'), ('f401a000', 'teq'),
             ('0c000000', 'syscall')]
    got = [(lambda i: i.name if i else None)(mips64.decode32(struct.unpack('<I', bytes.fromhex(h))[0], 0x1000)) for h, _ in words]
    arm('mips64el: words llvm-mc encoded (release 2 bit fields, unaligned, ll, FPU compare and madd, rdhwr, traps) decode to them',
        got == [n for _, n in words], got)
    pair = mips64.decode(bytes.fromhex('09f82003' + 'f0ffbd67'), 0, 0x1000)
    likely = mips64.decode(bytes.fromhex('02004350' + 'f0ffbd67'), 0, 0x1000)
    inslot = mips64.decode(bytes.fromhex('0800e003' + '09f82003'), 0, 0x1000)
    arm('a jump and its delay slot are one instruction of eight bytes (jalr $25 a call, its slot the daddiu); a likely '
        'branch keeps its flag; a branch in a delay slot is refused by name',
        pair.size == 8 and pair.kind == 'icall' and pair.f['ds'].name == 'daddiu' and likely.f.get('likely') and likely.kind == 'cond'
        and inslot.kind == 'bad' and 'delay slot' in inslot.why, (pair, likely, inslot))
    lm, _ = mips64.lift([(likely.addr, likely.name, likely)], {0x1000}, 0x1000, 'arm64')
    arm('a likely branch runs its delay slot only on the taken path (a block of its own)', lm[0][1].count('br i1') >= 2, '')
    arm('the n64 numbers the probe uses map to the layer\'s names (less 5000)',
        (MIPS64_NR['write'], MIPS64_NR['exit_group'], MIPS64_NR['rt_sigaction'], MIPS64_NR['openat'], MIPS64_NR['kill']) == (1, 205, 13, 247, 60)
        and 'lx_mips_ids[LX_MIPS_COUNT]' in open(os.path.join(H, 'linux', 'lx_sysnr.h')).read(), '')
    rd_ = os.path.join(d, 'mr'); os.makedirs(rd_)
    def put(n, b): pth = os.path.join(rd_, n); open(pth, 'wb').write(b); return pth
    f64 = identify(put('m64', _elf(machine=8, etype=2, payload=b'\0' * 16)))
    f32 = identify(put('m32', _elf(machine=8, cls=32, etype=2)))
    be = bytearray(64); be[0:4] = b'\x7fELF'; be[4] = 2; be[5] = 2; be[6] = 1; struct.pack_into('>HH', be, 16, 2, 8)
    fbe = identify(put('mbe', bytes(be) + bytes(64)))
    arm('a mips64el ELF takes the mips64el route, a 32-bit mipsel one the mipsel route; big-endian MIPS is refused by name',
        f64['route'] == 'lift-mips64el' and f32['route'] == 'lift-mipsel' and fbe['route'].startswith('refused: big-endian mips'),
        (f64['route'], f32['route'], fbe['route']))
    t = os.path.join(H, 'tests', 'linux-mips64'); pd = os.path.join(d, 'mips64'); os.makedirs(pd, exist_ok=True)
    r = subprocess.run(['sh', os.path.join(t, 'build.sh'), pd], capture_output=True, text=True)
    src = pd if r.returncode == 0 else os.path.join(t, 'prebuilt')
    want = open(os.path.join(t, 'mpprobe.expect')).read()
    with contextlib.redirect_stdout(io.StringIO()):
        exe = build_a64(os.path.join(src, 'mpprobe'), os.path.join(pd, 'o'), 'probe', host, cache=False)
    r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    arm(f'the mips64el probe lifted for {host} passes every check (delay slots, HI/LO, bit fields, unaligned, ll/sc, the '
        f'legacy NaN, unfused madd, FCC branches, rdhwr, a3 errors in MIPS numbers, SIGUSR1 = 16) and exits 7',
        r.stdout == want and r.returncode == 7, f'rc={r.returncode} {r.stderr[-200:]} ' + ' | '.join(x for x in r.stdout.splitlines() if x.startswith('BAD'))[:300])
    if host == 'arm64' and subprocess.run(['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0:
        with contextlib.redirect_stdout(io.StringIO()):
            exe = build_a64(os.path.join(src, 'mpprobe'), os.path.join(pd, 'o-x86'), 'probe', 'x86_64', cache=False)
        r = subprocess.run(['arch', '-x86_64', exe], capture_output=True, text=True, timeout=60)
        arm('the same mips64el probe lifted for x86_64 (under Rosetta here) passes and exits 7', r.stdout == want and r.returncode == 7,
            f'rc={r.returncode} {r.stderr[-200:]}')
    saved = mips64.NAN_D; mips64.NAN_D = 0x7ff8000000000000
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            exe = build_a64(os.path.join(src, 'mpprobe'), os.path.join(pd, 'o-plant'), 'probe', host, cache=False)
        r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    finally:
        mips64.NAN_D = saved
    arm('negative control: the host\'s NaN in place of MIPS\'s legacy one turns that check BAD and the probe fails',
        'BAD default-nan' in r.stdout and r.returncode == 1, r.stdout[-200:])
    kit = KIT_DIRS['mips64el']
    libs = [next((os.path.join(kit, sub, 'mips64el-linux-gnuabi64', n) for sub in ('lib', 'usr/lib')
                  if os.path.isfile(os.path.join(kit, sub, 'mips64el-linux-gnuabi64', n))), '') for n in ('libc.so.6', 'libm.so.6', 'libstdc++.so.6')]
    if not all(libs):
        print(f'UNKNOWN the mips64el shape census did not run: no mips64el userland kit in {kit} (tools/elf2mac.py userland_kit fetches it)')
        return
    samples = {}
    for k_, f in enumerate(libs):
        for a, n, i in mips64.disassemble(f, k_ << 32):
            if n in gc.DATA: continue
            ds = i.f.get('ds')
            samples.setdefault((n, i.kind, ds.name if ds else None, i.f.get('likely'), i.f.get('cond'), i.f.get('hw')), i)
    ins = sorted(samples.values(), key=lambda i: i.addr)
    ms, inf = mips64.lift([(i.addr, i.name, i) for i in ins], {i.addr for i in ins}, ins[0].addr, host)
    errs = []
    for n, t_ in ms:
        pth = os.path.join(d, f'census-mips-{n}'); open(pth, 'w').write(t_)
        r = subprocess.run(['clang', '-target', f'{host}-apple-macos14.4', '-O0', '-c', '-x', 'ir', pth, '-o', pth + '.o', '-Wno-override-module'], capture_output=True, text=True)
        if r.returncode: errs.append(r.stderr[-300:])
    arm(f'every instruction shape in Debian 12\'s mips64el libc, libm and libstdc++ ({len(ins)} shapes, delay slots with '
        f'their branches) lifts and compiles, nothing stops by name', not errs and not inf['unlifted'], (errs[:2], inf['unlifted'][:6]))

def absent_arms(arm, d):
    """Wayland and the kernel's GPU libraries are absent on the Mac: a program that links them gets a library of the
    same name whose functions answer 0 and whose data is zero, so it takes X11; glvnd's libOpenGL/libGLX are the GL
    bridge"""
    arm('glvnd\'s libOpenGL.so.0 and libGLX.so.0 go to the Mac\'s OpenGL like libGL.so.1',
        BRIDGES.get('libOpenGL.so.0', {}).get('name') == 'gl' and BRIDGES.get('libGLX.so.0', {}).get('name') == 'gl', '')
    w = os.path.join(d, 'wl'); os.makedirs(w)
    open(os.path.join(w, 'wl.c'), 'w').write('struct wl_interface { const char *name; int version; int n[4]; void *p[2]; };\n'
                                             'const struct wl_interface wl_registry_interface = {"wl_registry", 1};\n'
                                             'void *wl_display_connect(const char *n) { (void)n; return (void *)1; }\n')
    open(os.path.join(w, 'prog.c'), 'w').write('struct wl_interface { const char *name; int version; int n[4]; void *p[2]; };\n'
                                               'extern const struct wl_interface wl_registry_interface;\nvoid *wl_display_connect(const char *);\n'
                                               'long _start(void) { return (long)wl_display_connect(0) + wl_registry_interface.version; }\n')
    cc = ['clang', '--target=x86_64-linux-gnu', '-nostdlib', '-fuse-ld=lld', '-O1']
    r1 = subprocess.run(cc + ['-fPIC', '-shared', '-Wl,-soname,libwayland-client.so.0', os.path.join(w, 'wl.c'), '-o', os.path.join(w, 'libwayland-client.so.0')], capture_output=True, text=True)
    r2 = subprocess.run(cc + ['-fPIE', '-pie', '-Wl,-dynamic-linker,/lib/ld-none.so', os.path.join(w, 'prog.c'), os.path.join(w, 'libwayland-client.so.0'), '-o', os.path.join(w, 'prog')], capture_output=True, text=True)
    if r1.returncode or r2.returncode: print('UNKNOWN the Wayland program did not build: ' + (r1.stderr + r2.stderr)[-200:]); return
    os.remove(os.path.join(w, 'libwayland-client.so.0'))          # the package does not carry it: the absent one answers
    L = Link(os.path.join(w, 'prog'), w, work=os.path.join(w, 'work'))
    m = next((x for x in L.mods if x.name == 'libwayland-client.so.0'), None)
    syms = {nm: (typ, sz) for nm, val, sz, typ, bind, shn in (m.syms if m else []) if shn}
    arm('a program linking libwayland-client gets an absent one: wl_display_connect a function answering 0, '
        'wl_registry_interface zeroed data of its size; the build log says why',
        m is not None and getattr(m, 'absent', False) and syms.get('wl_display_connect', (0,))[0] == 2 and syms.get('wl_registry_interface', (0, 0))[0] == 1
        and syms['wl_registry_interface'][1] >= 40 and L.absent and 'Wayland' in L.absent[0][1], (syms, L.absent))


def flatpak_arms(arm, d):
    """an installed Flatpak app, as a copy of a Flatpak installation holds it: found from the installation, from the
    app's folder and from its deploy folder; its files/ the root, files/bin/<command> first, its runtime the second
    library folder; without the runtime, said; a bundle and a .flatpakref refused by name"""
    inst = os.path.join(d, 'flatpak')
    dep = os.path.join(inst, 'app', 'org.example.Hello', 'x86_64', 'stable', 'abc123')
    os.makedirs(os.path.join(dep, 'files', 'bin')); os.makedirs(os.path.join(dep, 'files', 'lib'))
    os.symlink('abc123', os.path.join(inst, 'app', 'org.example.Hello', 'x86_64', 'stable', 'active'))
    open(os.path.join(dep, 'metadata'), 'w').write('[Application]\nname=org.example.Hello\nruntime=org.freedesktop.Platform/x86_64/24.08\n'
                                                  'sdk=org.freedesktop.Sdk/x86_64/24.08\ncommand=hello\n')
    prog = _elf(etype=3, interp='/lib64/ld-linux-x86-64.so.2', needed=['libhello.so.1', 'libc.so.6'], pie=True)
    for n in ('hello', 'hello-helper'):
        open(os.path.join(dep, 'files', 'bin', n), 'wb').write(prog); os.chmod(os.path.join(dep, 'files', 'bin', n), 0o755)
    rtf = os.path.join(inst, 'runtime', 'org.freedesktop.Platform', 'x86_64', '24.08', 'def456', 'files')
    os.makedirs(os.path.join(rtf, 'lib', 'x86_64-linux-gnu'))
    os.symlink('def456', os.path.join(inst, 'runtime', 'org.freedesktop.Platform', 'x86_64', '24.08', 'active'))
    res = {}
    for where in (inst, os.path.join(inst, 'app', 'org.example.Hello'), dep):
        try: res[where] = unpack(where, os.path.join(d, 'fp-out'))
        except SystemExit as ex: res[where] = dict(error=str(ex))
    ok = all(r.get('kind') == 'flatpak-app' and r.get('root', '').endswith(os.path.join('files'))
             and r.get('candidates', [{}])[0].get('path') == os.path.join('bin', 'hello') and r.get('runtime') == 'org.freedesktop.Platform/x86_64/24.08'
             and (r.get('kit') or '').endswith(os.path.join('active', 'files')) for r in res.values())
    arm('an installed Flatpak app is found from its installation, its app folder and its deploy folder: files/ the root, the '
        'metadata command first, the runtime the second library folder', ok,
        {k[len(d):]: (v.get('error') or (v.get('kind'), v.get('kit'), (v.get('candidates') or [{}])[0].get('path'))) for k, v in res.items()})
    shutil.rmtree(os.path.join(inst, 'runtime'))
    r = unpack(dep, os.path.join(d, 'fp-out2'))
    arm('without its runtime the app still unpacks, and says the runtime was not found (negative control)',
        r.get('kind') == 'flatpak-app' and r.get('kit') is None and r.get('runtime_found') is False, (r.get('kit'), r.get('runtime_found')))
    flatpak_ostree_arms(arm, d)
    class _M:
        def __init__(s, n, p, b=False): s.name, s.path, s.bridge = n, p, b
    class _L: pass
    L = _L(); L.root = os.path.join(dep, 'files')
    L.mods = [_M('hello', os.path.join(dep, 'files', 'bin', 'hello')), _M('libhello.so.1', os.path.join(dep, 'files', 'lib', 'libhello.so.1')),
              _M('libX11.so.6', os.path.join(d, 'rt', 'lib', 'libX11.so.6')), _M('libSDL2-2.0.so.0', os.path.join(d, 'w', 'x'), True)]
    open(os.path.join(dep, 'files', 'lib', 'libhello.so.1'), 'wb').write(b'x')
    os.makedirs(os.path.join(d, 'rt', 'lib'), exist_ok=True); open(os.path.join(d, 'rt', 'lib', 'libX11.so.6'), 'wb').write(b'x')
    src = lib_sources(L, L.root, os.path.join(d, 'rt'))
    arm('the build log says where each library came from: the package, the Flatpak runtime, a bridge',
        src == {'the package': ['libhello.so.1'], 'the Flatpak runtime': ['libX11.so.6'], 'bridged to the Mac': ['libSDL2-2.0.so.0']}, src)


def flatpak_ostree_arms(arm, d):
    """a .flatpak bundle and a .flatpakref, made here by tests/linux/flatpak/mk.py (ostree.py's own GVariant writer;
    GLib, when it is there, confirms every object is in GVariant's normal form): the bundle's commit rebuilt from its
    xz and uncompressed parts, a ref's app fetched from a file:// repository with summary.idx and a gzip subsummary, its
    runtime's libraries fetched by name; and the refusals: an object whose SHA-256 differs, a part whose SHA-256
    differs, a delta from another commit, a bspatch operation"""
    sys.path.insert(0, os.path.join(H, 'tools'))
    import ostree as O
    os.environ['DAISY_FLATPAK_STATE'] = os.path.join(d, 'flatpak-remotes.json')     # never the user's own record
    t = os.path.join(H, 'tests', 'linux', 'flatpak'); src = os.path.join(d, 'fpsrc'); fo = os.path.join(d, 'fpout')
    os.makedirs(os.path.join(src, 'app', 'files', 'bin')); rl = os.path.join(src, 'runtime', 'files', 'lib', 'x86_64-linux-gnu'); os.makedirs(rl)
    open(os.path.join(src, 'app', 'metadata'), 'w').write('[Application]\nname=org.example.Hello\nruntime=org.example.Platform/x86_64/1\n'
                                                       'sdk=org.example.Sdk/x86_64/1\ncommand=hello\n')
    hp = os.path.join(src, 'app', 'files', 'bin', 'hello')
    open(hp, 'wb').write(_elf(etype=3, interp='/lib64/ld-linux-x86-64.so.2', needed=['libfoo.so.1', 'libGL.so.1', 'libwayland-client.so.0'],
                              pie=True, payload=b'P' * 300)); os.chmod(hp, 0o755)
    for n in ('libGL.so.1', 'libwayland-client.so.0'): open(os.path.join(rl, n), 'wb').write(b'M' * 3000)   # Mesa's, Wayland's
    for h in ('GL/gl.h', 'GL/glext.h', 'GL/glx.h', 'GL/glxext.h', 'KHR/khrplatform.h', 'X11/X.h', 'X11/Xlib.h', 'X11/Xutil.h', 'other/unrelated.h'):
        hp_ = os.path.join(src, 'sdk', 'files', 'include', h); os.makedirs(os.path.dirname(hp_), exist_ok=True); open(hp_, 'w').write('/* */\n')
    open(os.path.join(rl, 'libfoo.so.1.0'), 'wb').write(_elf(etype=3, soname='libfoo.so.1', needed=['libbar.so.2'], payload=b'F' * 100))
    os.symlink('libfoo.so.1.0', os.path.join(rl, 'libfoo.so.1'))
    open(os.path.join(rl, 'libbar.so.2'), 'wb').write(_elf(etype=3, soname='libbar.so.2', payload=b'B' * 100))
    open(os.path.join(rl, 'libunused.so.9'), 'wb').write(b'U' * 5000)
    r = subprocess.run([sys.executable, '-B', os.path.join(t, 'mk.py'), src, fo], capture_output=True, text=True)
    if r.returncode: arm('the synthetic Flatpak data is made', False, r.stderr[-300:]); return
    b = unpack(os.path.join(fo, 'hello.flatpak'), os.path.join(d, 'fpu-b'))
    hb = os.path.join(b['root'], 'bin', 'hello')
    arm('a .flatpak bundle: its static delta (an xz part, an uncompressed one, a file written in pieces) rebuilds the app, '
        'every object checked; files/ the root, the metadata command first',
        b.get('kind') == 'flatpak' and b.get('flatpak_ref') == 'app/org.example.Hello/x86_64/stable' and os.path.isfile(hb)
        and open(hb, 'rb').read() == open(hp, 'rb').read() and b['candidates'][0]['path'] == os.path.join('bin', 'hello'),
        (b.get('kind'), b.get('flatpak_ref'), b.get('root')))
    rf = unpack(os.path.join(fo, 'hello.flatpakref'), os.path.join(d, 'fpu-r'))
    kit = rf.get('kit') or ''
    arm('a .flatpakref: the app fetched from its repository (summary.idx, a gzip subsummary), and from its runtime only the '
        'libraries it needs, by name (a link and its target, a library\'s own needs), each checked',
        rf.get('kind') == 'flatpakref' and rf.get('runtime_fetched') == ['libbar.so.2', 'libfoo.so.1', 'libfoo.so.1.0']
        and not os.path.exists(os.path.join(kit, 'lib', 'x86_64-linux-gnu', 'libGL.so.1'))
        and 'bridge' in (rf.get('runtime_instead') or {}).get('libGL.so.1', '') and 'Wayland' in (rf.get('runtime_instead') or {}).get('libwayland-client.so.0', '')
        and os.path.isfile(os.path.join(kit, 'usr', 'include', 'GL', 'gl.h')) and not os.path.exists(os.path.join(kit, 'usr', 'include', 'other'))
        and os.path.isfile(os.path.join(kit, 'lib', 'x86_64-linux-gnu', 'libbar.so.2'))
        and not os.path.exists(os.path.join(kit, 'lib', 'x86_64-linux-gnu', 'libunused.so.9')),
        (rf.get('kind'), kit, rf.get('runtime_fetched'), rf.get('runtime_missing'), rf.get('runtime_error')))
    # the refusals
    repo = os.path.join(fo, 'repo')
    dts = [os.path.join(dp, f) for dp, _, fs in os.walk(os.path.join(repo, 'objects')) for f in fs if f.endswith('.dirtree')]
    goods = {f: open(f, 'rb').read() for f in dts}
    for f, g in goods.items(): open(f, 'wb').write(g[:-1] + bytes([g[-1] ^ 1]))     # every dirtree one bit off
    rp = O.Repo('file://' + repo)
    try: O.walk_commit(rp.store, rp.refs()['app/org.example.Hello/x86_64/stable'], rp.fetch); err = ''
    except O.Bad as ex: err = str(ex)
    for f, g in goods.items(): open(f, 'wb').write(g)
    arm('an object whose bytes do not match its SHA-256 is refused by name (negative control)', 'SHA-256 differs' in err, err[:160])
    sb = O.gv_parse(O.T_SUPERBLOCK, open(os.path.join(fo, 'hello.flatpak'), 'rb').read())
    meta = dict(sb[0])
    k1 = next(k for k in meta if k.endswith('/1')); pt, (ct, body) = meta[k1]
    meta[k1] = (pt, (ct, body[:-1] + bytes([body[-1] ^ 1])))
    try: O.read_bundle(O.gv_build(O.T_SUPERBLOCK, (meta,) + tuple(sb[1:]))); err = ''
    except O.Bad as ex: err = str(ex)
    arm('a bundle part whose bytes do not match its SHA-256 is refused by name (negative control)', 'part 1' in err and 'SHA-256' in err, err[:160])
    try: O.read_bundle(O.gv_build(O.T_SUPERBLOCK, (sb[0], sb[1], b'\1' * 32) + tuple(sb[3:]))); err = ''
    except O.Bad as ex: err = str(ex)
    arm('a delta from another commit is refused (a bundle is made from nothing)', 'from another commit' in err, err[:160])
    try: O.execute_part(O.Store(), b'\1' + b'\0' * 32, ([(0, 0, 0)], [[]], b'', b'B\0\0')); err = ''
    except O.Bad as ex: err = str(ex)
    arm('a bspatch operation is refused by name', 'bspatch' in err, err[:160])
    # GLib's own reading, when GLib is there: every kind of object ostree.py wrote is in GVariant's normal form
    gv = os.path.join(d, 'gvcheck')
    pc = subprocess.run(['pkg-config', '--cflags', '--libs', 'glib-2.0'], capture_output=True, text=True)
    if pc.returncode or subprocess.run(['clang', '-O1', os.path.join(t, 'gvcheck.c'), '-o', gv] + pc.stdout.split(), capture_output=True).returncode:
        print('UNKNOWN GLib is not here: the GVariant writer was not checked against GLib')
    else:
        _glib_arm(arm, d, O, fo, repo, sb, gv)
    # the inline part's name: exactly ostree's (deltas/<base64 of the commit>/<n>)
    cks = O.read_bundle(open(os.path.join(fo, 'hello.flatpak'), 'rb').read())[1]
    names = [k for k in dict(sb[0]) if k.startswith('deltas/')]
    arm('the bundle\'s inline parts are found under ostree\'s exact names (deltas/<base64 of the commit>/<n>), no warning',
        sorted(names) == [f'{O.delta_path(cks)}/0', f'{O.delta_path(cks)}/1'] and not b.get('warnings'), names)
    meta = dict(sb[0]); k0 = f'{O.delta_path(cks)}/0'; meta['deltas/' + cks[:2] + '/' + cks[2:] + '/0'] = meta.pop(k0)
    _, _, inf = O.read_bundle(O.gv_build(O.T_SUPERBLOCK, (meta,) + tuple(sb[1:])))
    arm('a part under another name is taken by its number, with a warning naming both', any('not ' + k0 in w for w in inf.get('warnings', [])), inf.get('warnings'))
    _flatpak_sig_arms(arm, d, O, src, t)


def _glib_arm(arm, d, O, fo, repo, sb, gv):
    import lzma as _lz
    checks = [(os.path.join(fo, 'hello.flatpak'), O.T_SUPERBLOCK), (os.path.join(repo, 'summary'), O.T_SUMMARY),
              (os.path.join(repo, 'summary.idx'), O.T_SUMMARY_IDX)]
    for ext, ty in (('.commit', O.T_COMMIT), ('.dirtree', O.T_DIRTREE), ('.dirmeta', O.T_DIRMETA)):
        checks += [(os.path.join(dp, f), ty) for dp, _, fs in os.walk(os.path.join(repo, 'objects')) for f in fs if f.endswith(ext)]
    for key, val in dict(sb[0]).items():
        if not key.startswith('deltas/'): continue
        ct, body = val[1]
        pb = os.path.join(d, 'part' + key[-1])
        open(pb, 'wb').write(_lz.decompress(body) if ct == ord('x') else body); checks.append((pb, O.T_PART))
    res = [(os.path.basename(f), subprocess.run([gv, f, ty], capture_output=True, text=True).stdout.splitlines()[:1]) for f, ty in checks]
    bad = [x for x in res if x[1] != ['normal=1']]
    arm(f'GLib reads every object ostree.py wrote ({len(checks)}: superblock, parts, summary, summary.idx, commit, dirtrees, dirmetas) as normal form',
        not bad and len(checks) >= 8, bad[:4])


def _flatpak_sig_arms(arm, d, O, src, t):
    """GnuPG (where it is installed) makes real keys and signatures; tools/openpgp.py checks them, and the Flatpak paths
    take or refuse what they sign. Without GnuPG: UNKNOWN (the checker itself needs no GnuPG)"""
    import openpgp as P, shutil as _sh
    gpg = _sh.which('gpg')
    if not gpg: print('UNKNOWN GnuPG is not here: OpenPGP signatures were not checked against real ones'); return
    home = os.path.join(d, 'gpg'); os.makedirs(home, mode=0o700)
    g = lambda *a, **k: subprocess.run([gpg, '--batch', '--quiet', '--homedir', home, '--passphrase', ''] + list(a), capture_output=True, **k)
    g('--quick-gen-key', 'Repo RSA <rsa@example.invalid>', 'rsa3072', 'sign', 'never')
    g('--quick-gen-key', 'Repo Ed <ed@example.invalid>', 'ed25519', 'cert', 'never')
    fed = next(l.split(':')[9] for l in g('--list-keys', '--with-colons', 'Repo Ed').stdout.decode().splitlines() if l.startswith('fpr'))
    g('--quick-add-key', fed, 'ed25519', 'sign', 'never')
    data = os.urandom(3000); ok, why = True, []
    for uid in ('Repo RSA', 'Repo Ed'):
        sig = g('--local-user', uid, '--detach-sign', '-o', '-', input=data).stdout
        keys = P.keyring(g('--export', uid).stdout)
        try: P.verify(keys, sig, data)
        except P.Bad as ex: ok = False; why.append(f'{uid}: {ex}')
        bad = bytearray(sig); bad[-3] ^= 1                         # the signature's number, not its hash prefix
        try: P.verify(keys, bytes(bad), data); ok = False; why.append(f'{uid}: a damaged signature verified')
        except P.Bad: pass
    other = P.keyring(g('--export', 'Repo Ed').stdout)
    try: P.verify(other, g('--local-user', 'Repo RSA', '--detach-sign', '-o', '-', input=data).stdout, data); ok = False; why.append('another key verified')
    except P.Bad: pass
    arm('openpgp.py checks GnuPG\'s own RSA and Ed25519 (signing subkey, bound) signatures, and refuses a damaged one and another key\'s',
        ok, why)
    # signed Flatpak data: summaries and the bundle's commit
    so = os.path.join(d, 'fpsig')
    r = subprocess.run([sys.executable, '-B', os.path.join(t, 'mk.py'), src, so, '--sign', home, 'Repo RSA'], capture_output=True, text=True)
    if r.returncode: arm('signed synthetic Flatpak data is made', False, r.stderr[-300:]); return
    rb = unpack(os.path.join(so, 'hello.flatpak'), os.path.join(d, 'fps-b'))
    rr = unpack(os.path.join(so, 'hello.flatpakref'), os.path.join(d, 'fps-r'))
    arm('a signed bundle\'s commit and a signed repository\'s summary.idx and summary are checked against the keys given (GPGKey)',
        re.fullmatch(r'[0-9a-f]{16}', str(rb.get('signed'))) and re.fullmatch(r'[0-9a-f]{16}', str(rr.get('signed'))), (rb.get('signed'), rr.get('signed')))
    s1 = os.path.join(so, 'repo', 'summary.idx.sig'); keep = open(s1, 'rb').read()
    open(s1, 'wb').write(O.gv_build('a{sv}', {'ostree.gpgsigs': ('aay', [g('--local-user', 'Repo Ed', '--detach-sign', '-o', '-', input=open(os.path.join(so, 'repo', 'summary.idx'), 'rb').read()).stdout])}))
    try: unpack(os.path.join(so, 'hello.flatpakref'), os.path.join(d, 'fps-r2')); err = ''
    except SystemExit as ex: err = str(ex)
    arm('a summary signed by a key the ref does not give is refused: unverified signature (negative control)', 'unverified signature' in err, err[:200])
    os.remove(s1)
    try: unpack(os.path.join(so, 'hello.flatpakref'), os.path.join(d, 'fps-r3')); err = ''
    except SystemExit as ex: err = str(ex)
    os.environ['DAISY_FLATPAK_UNSIGNED'] = '1'
    try: r4 = unpack(os.path.join(so, 'hello.flatpakref'), os.path.join(d, 'fps-r4'))
    finally: del os.environ['DAISY_FLATPAK_UNSIGNED']
    open(s1, 'wb').write(keep)
    arm('a missing signature is refused by name; DAISY_FLATPAK_UNSIGNED=1 converts it and says NOT VERIFIED',
        'unverified signature' in err and 'DAISY_FLATPAK_UNSIGNED' in err and str(r4.get('signed', '')).startswith('NOT VERIFIED'), (err[:120], r4.get('signed')))
    sb = O.gv_parse(O.T_SUPERBLOCK, open(os.path.join(so, 'hello.flatpak'), 'rb').read())
    meta = dict(sb[0]); cm = next(k for k in meta if k.endswith('/commitmeta'))
    meta[cm] = ('a{sv}', {'ostree.gpgsigs': ('aay', [g('--local-user', 'Repo RSA', '--detach-sign', '-o', '-', input=b'something else').stdout])})
    try: O.read_bundle(O.gv_build(O.T_SUPERBLOCK, (meta,) + tuple(sb[1:]))); err = ''
    except O.Bad as ex: err = str(ex)
    arm('a bundle whose commit signature does not cover its commit is refused (negative control)', 'unverified signature' in err, err[:160])


def x86_bridge_arms(arm, d):
    """the x86-64 route's bridges: SysV classes read from a header (tests/linux/brx/bx.h), and the program that calls
    them through a Mac dylib on both slices (needs capstone for the x86-64 lifter)"""
    t = os.path.join(H, 'tests', 'linux', 'brx')
    sig = {k: v[0] for k, v in c_api([os.path.join(t, 'bx.h')], r'bx_\w+', 'extern', 'x86_64').items()}
    want = {'bx_ldmul': 'LLd', 'bx_vadd': 'E12:ss:f3;E12:ss:f3;E12:ss:f3;', 'bx_swap': 'E16:ss:d2;E16:ss:d2;',
            'bx_dlmix': 'E16:si:;E16:si:;d', 'bx_fimix': 'E8:i:;E8:i:;i', 'bx_bigmake': 'M40,8;p', 'bx_bigsum': 'ppM40,8;d',
            'bx_fmix': 'fifpd', 'bx_sum9': 'pppppppppi'}
    arm('x86-64 bridge classes: SSE/INTEGER per eightbyte, a float aggregate for the Mac\'s arm64, memory over 16 bytes, long double',
        sig == want, {k: v for k, v in sig.items() if want.get(k) != v})
    hd = os.path.join(d, 'bxneg.h')
    open(hd, 'w').write('typedef struct { long double v; } bx_q;\ntypedef struct { char c; float f; } bx_s;\n'
                        'extern bx_q bx_qf(bx_q a);\nextern bx_s bx_sf(bx_s a);\n')
    neg = {k: v[0] for k, v in c_api([hd], r'bx_\w+', 'extern', 'x86_64').items()}
    arm('a structure holding a long double goes in memory, one mixing a char and a float in one eightbyte is INTEGER (negative controls)',
        neg.get('bx_qf') == 'M16,16;M16,16;' and neg.get('bx_sf') == 'E8:i:;E8:i:;', neg)
    try:
        import capstone  # noqa: F401
    except ImportError:
        print('UNKNOWN the x86-64 bridge program did not run: capstone is not installed in this Python'); return
    od = os.path.join(d, 'brx')
    r = subprocess.run(['sh', os.path.join(t, 'build.sh'), od], capture_output=True, text=True)
    if r.returncode: print('UNKNOWN the x86-64 bridge program did not build: ' + r.stderr.strip()[-200:]); return
    host = 'arm64' if os.uname().machine == 'arm64' else 'x86_64'
    slices = [host] + (['x86_64'] if host == 'arm64' and subprocess.run(['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0 else [])
    exp = open(os.path.join(t, 'prog.expect')).read()
    BRIDGES['libbx.so.1'] = dict(name='daisytest', headers=['usr/include/bx.h'], export=r'bx_\w+')
    try:
        import contextlib
        for a in slices:
            lib = os.path.join(od, f'libbx_mac_{a}.dylib')
            if not os.path.exists(lib):
                subprocess.run(['clang', '-arch', a, '-dynamiclib', '-O1', '-I', t, os.path.join(t, 'bx_mac.c'), '-o', lib], check=True)
            with contextlib.redirect_stdout(io.StringIO()):
                exe = build(os.path.join(od, 'prog'), os.path.join(od, 'o-' + a), 'prog', a, root=od)
            r = subprocess.run((['arch', '-x86_64'] if a != host else []) + [exe], capture_output=True, text=True, timeout=60,
                               env=dict(os.environ, DAISY_TESTLIB=lib))
            arm(f'an x86-64 program calls a bridged Mac library with every SysV case, lifted for {a}' + (' (under Rosetta)' if a != host else ''),
                r.returncode == 9 and r.stdout == exp, f'rc={r.returncode} {r.stderr[-200:]} out: {r.stdout[-300:]}')
    finally:
        BRIDGES.pop('libbx.so.1', None)


def mmx_layout_arm(arm, d):
    """the i386 lifter's MMX operand layouts (Lifter32.mmx) against the processor's own MMX: tests/linux/mmxlayout.c,
    run natively on an Intel Mac or under Rosetta"""
    exe = os.path.join(d, 'mmxlayout')
    r = subprocess.run(['clang', '-arch', 'x86_64', '-mssse3', '-O1', os.path.join(H, 'tests', 'linux', 'mmxlayout.c'), '-o', exe],
                       capture_output=True, text=True)
    run = ([] if os.uname().machine == 'x86_64' else ['arch', '-x86_64']) + [exe]
    if r.returncode or subprocess.run(['arch', '-x86_64', '/usr/bin/true'] if run[0] == 'arch' else ['true'], capture_output=True).returncode:
        print('UNKNOWN the MMX layout check did not run (no x86_64 build or no Rosetta here)'); return
    r = subprocess.run(run, capture_output=True, text=True, timeout=60)
    arm('MMX phadd/phsub, palignr, pshufb and pextrw run as their 128-bit twins give the MMX results (and the old layouts are caught)',
        r.returncode == 0 and r.stdout.startswith('PASS'), r.stdout.strip()[-300:])


def mmx_lifted_arm(arm, d):
    """the shared 32-bit lifter's MMX (pe2mac/lift_a64.py Lifter.mmx: the Windows route and Linux i386) run as lifted C
    on arm64 against the processor's own MMX under Rosetta, every form (tests/arm64/mmxdiff.py)"""
    if os.uname().machine != 'arm64' or subprocess.run(['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode:
        print('UNKNOWN the lifted MMX differential did not run (it needs Apple silicon with Rosetta)'); return
    w = os.path.join(d, 'mmxdiff'); os.makedirs(w, exist_ok=True)
    r = subprocess.run([sys.executable, '-B', os.path.join(H, 'tests', 'arm64', 'mmxdiff.py'), w], capture_output=True, text=True, timeout=600)
    if r.returncode == 2: print('UNKNOWN the lifted MMX differential could not run: ' + r.stdout.strip()[-200:]); return
    arm('every MMX form the 32-bit lifter takes, lifted to C and run on arm64, gives the processor\'s results; 3DNow! stops by name',
        r.returncode == 0 and r.stdout.startswith('PASS'), (r.stdout + r.stderr).strip()[-400:])


def arm32_arms(arm, d):
    """the 32-bit ARM route (tools/a32lift/la32.py, docs/LINUX.md 8d): the lifter's own arms, the system call table held to
    its header and to the layer, the kit pins, the shared layer built both ways, and the prebuilt probes lifted with
    every block's C type-checked. The run itself is tests/linux-arm32/proof.sh."""
    import contextlib
    sys.path.insert(0, os.path.join(H, 'tools', 'a32lift'))
    import la32
    with contextlib.redirect_stdout(io.StringIO()) as so: rc = la32.selftest()
    out_ = so.getvalue()
    arm('la32 passes its own arms (lift shapes, and every semantic arm run on this Mac when clang is here)',
        rc == 0 and out_.count('ok    ') >= 9, [ln for ln in out_.splitlines() if ln.startswith('FAIL')] or out_[-200:])
    hp = os.path.join(H, 'linux', 'lr32_sysnr.h')
    arm('linux/lr32_sysnr.h is the header ARM_SYSCALLS makes (gen-header-arm)', os.path.exists(hp) and open(hp).read() == gen_header_arm())
    an = {e[0]: e[1] for e in ARM_SYSCALLS}
    want = dict(write=4, mmap2=192, exit_group=248, set_tid_address=256, openat=322, statx=397, clock_gettime64=403)
    arm('the ARM table holds EABI numbers (write 4, mmap2 192, exit_group 248, set_tid_address 256, openat 322, statx 397, clock_gettime64 403)',
        all(an[k] == v for k, v in want.items()) and len(an) == len(set(an.values())), {k: an[k] for k in want})
    i386 = {n for n, _, _ in I386_SYSCALLS}
    unmapped = [e[0] for e in ARM_SYSCALLS if (e[2] if len(e) > 2 else e[0]) not in i386]
    arm('every ARM call is named the way the 32-bit layer names it (or names the call it stands for)', not unmapped, unmapped)
    saved = list(ARM_SYSCALLS)
    try:
        ARM_SYSCALLS.append(('no_such_call', 999))
        try: gen_header_arm(); caught = False
        except KeyError: caught = True
    finally: ARM_SYSCALLS[:] = saved
    arm('a name the layer does not have stops the header (negative control)', caught)
    rt = open(os.path.join(H, 'linux', 'lr32_rt.c')).read()
    reshaped = ('pread64', 'pwrite64', 'truncate64', 'ftruncate64', 'arm_fadvise64_64', 'accept', 'send', 'recv')
    arm('lr32_svc reshapes the calls whose EABI arguments differ (64-bit pairs, the ARM-only names)',
        all(f'case LR32_{n}:' in rt for n in reshaped), [n for n in reshaped if f'case LR32_{n}:' not in rt])
    arm('the ARM-only calls are answered: set_tls, get_tls, cacheflush', all(x in rt for x in ('0xf0005', '0xf0006', '0xf0002')))
    arm('a 32-bit ARM ELF takes the ARM lift route', route(dict(cls=32, machine='arm', type='static')) == 'lift-arm'
        and route(dict(cls=32, machine='arm', type='pie')) == 'lift-arm')
    arm('the armhf userland kit is pinned apart from the others (three armhf packages, SHA-256 and SHA-1 each)',
        len(USERLAND_ARMHF) == 3 and all(f.endswith('_armhf.deb') and len(h2) == 64 and len(h1) == 40 for f, _, h2, h1 in USERLAND_ARMHF)
        and len({KIT_DIR_ARM, KIT_DIR32, KIT_DIR, KIT_DIR_A64}) == 4, [f for f, *_ in USERLAND_ARMHF])
    lin = os.path.join(H, 'linux'); errs = []
    for f_ in ('lx32_rt.c', 'lx32_sys.c', 'lx32_sig.c', 'lr32_rt.c', 'lm32_rt.c'):
        for flags in ([['-DLX32_MIPS']] if f_ == 'lm32_rt.c' else [['-DLX32_ARM']] if f_ == 'lr32_rt.c' else [['-DLX32_ARM'], ['-DLX32_MIPS'], []]):
            r = subprocess.run(['clang', '-fsyntax-only', '-Wno-everything', '-I', lin, '-I', os.path.join(H, 'runtime'),
                                '-I', os.path.join(H, 'runtime', 'arm64')] + flags + [os.path.join(lin, f_)], capture_output=True, text=True)
            if r.returncode: errs.append(f'{f_} {" ".join(flags) or "i386"}: {r.stderr.strip()[-200:]}')
    arm('the shared 32-bit layer compiles for i386, for ARM (LX32_ARM) and for MIPS o32 (LX32_MIPS)', not errs, errs)
    pre = os.path.join(H, 'tests', 'linux-arm32', 'prebuilt')
    for nm in ('a32probe-thumb', 'a32probe-arm'):
        p_ = os.path.join(pre, nm)
        if not os.path.exists(p_): arm(f'tests/linux-arm32/prebuilt/{nm} is there', False); continue
        img = ArmImage(p_)
        rw = la32.Disc(la32.Src(img.chunks, img.code, img.seeds, img.loose, img.maps, img.funcs, img.ptrs)); rw.discover()
        lf = la32.Lifter(rw); od = os.path.join(d, nm + '.lift'); os.makedirs(od, exist_ok=True)
        files = lf.emit('lra', od)
        errs = []
        for f_ in files:
            r = subprocess.run(['clang', '-fsyntax-only', '-Wno-everything', '-DLX32_ARM', '-I', lin, '-I', od, f_], capture_output=True, text=True)
            if r.returncode: errs.append(r.stderr.strip()[-300:])
        arm(f'the {nm.split("-")[1]} probe lifts whole: nothing unlifted, no problem, every block\'s C type-checks',
            not lf.unimpl and not rw.problems and not errs and lf.stats['blocks'] > 100,
            (dict(lf.unimpl), dict(rw.problems), errs[:1], lf.stats))


def a64_arms(arm, d):
    """the arm64 route (tools/a64lift): the lifter's frame on tiny instruction lists, the image move, the refusals,
    and the proof (tests/linux-a64: a small arm64 Linux program lifted and run here) when the cross tools exist"""
    import contextlib
    sys.path.insert(0, os.path.join(H, 'tools', 'a64lift'))
    import la64, a64sem
    with contextlib.redirect_stdout(io.StringIO()) as so: rc = a64sem.selftest()
    arm('the vendored arm64 semantics pass their own selftest', rc == 0, so.getvalue().strip().splitlines()[-1:])
    hdr = open(os.path.join(H, 'linux', 'la_cpu.h')).read()
    want = (f'offsetof(la_cpu, sp) == {la64.OFF_SP}', f'offsetof(la_cpu, pc) == {la64.OFF_PC}', f'offsetof(la_cpu, nzcv) == {la64.OFF_NZCV}',
            f'offsetof(la_cpu, tp) == {la64.OFF_TP}', f'offsetof(la_cpu, v) == {la64.OFF_V}', f'sizeof(la_cpu) == {la64.CPU_SIZE}')
    arm('la_cpu (linux/la_cpu.h) asserts the same offsets the IR uses', all(w in hdr for w in want), [w for w in want if w not in hdr])
    prog = [(0x1000, 'mov', ['x18', '#0x1234']), (0x1004, 'bl', ['0x2000']), (0x1008, 'svc', ['#0']),
            (0x100c, 'mrs', ['x1', 'tpidr_el0']), (0x1010, 'crc32cx', ['w2', 'w2', 'x3']), (0x1014, 'zzznotaninsn', ['x0']),
            (0x1018, 'ret', []), (0x2000, 'add', ['x0', 'x0', '#0x1']), (0x2004, 'br', ['x5']), (0x2008, 'ret', [])]
    out = {}
    for a in ('arm64', 'x86_64'):
        mods, info = la64.lift(prog, {0x2000}, 0x1000, a)
        out[a] = (mods, info)
    ir = '\n'.join(t for _, t in out['arm64'][0])
    r1000 = ir[ir.index('define void @R_1000'):ir.index('define void @R_2000')]
    arm('x18 is the program\'s own register (Linux AAPCS64), written and handed on like any other',
        'store i64 4660, ptr %x18' in r1000 and f'ptr %cpu, i64 {la64.OFF_X + 8 * 18}' in r1000, '')
    arm('a bl sets x30 to the return address and leaves by a guaranteed tail call into the callee\'s region',
        'store i64 4104, ptr %x30' in r1000 and 'musttail call void @R_2000(ptr %cpu)' in r1000 and ' call void @R_2000' not in r1000.replace('musttail call void @R_2000', ''), '')
    arm('the return address after a bl is an entry point of its region (ret comes back through la_go)', 'i64 4104, label %L1008' in r1000, '')
    arm('svc #0 is the Linux layer with every register in la_cpu (la_svc), never a Mac system call',
        'call i32 @la_svc(ptr %cpu, i64 4108)' in r1000 and '__arm2x86_svc' not in r1000, '')
    arm('tpidr_el0 is the program\'s thread pointer in la_cpu, not the Mac thread\'s',
        f'ptr %cpu, i64 {la64.OFF_TP}' in r1000 and 'addrspace(256)' not in r1000, '')
    x86 = '\n'.join(t for _, t in out['x86_64'][0]); x1000 = x86[x86.index('define void @R_1000'):x86.index('define void @R_2000')]
    arm('the arm64 slice lowers crc32cx to the arm64 instruction; the x86-64 slice keeps the semantics\' x86 lowering',
        '@llvm.aarch64.crc32cx' in r1000 and '@llvm.x86.' not in r1000 and '@llvm.x86.sse42.crc32' in x1000, '')
    unl = out['arm64'][1]['unlifted']
    arm('an instruction the semantics do not know stops there by name (la_unlifted), and the rest still lifts',
        [a for a, _ in unl] == [0x1014] and 'zzznotaninsn' in unl[0][1] and '@la_unlifted(ptr %cpu, i64 4116' in r1000 and 'define void @R_2000' in ir, unl)
    tab = out['arm64'][0][-1][1]
    arm('a region with an indirect br makes each of its instructions an entry point (a jump table may land anywhere)',
        all(f'i64 {a}, ptr @R_2000' in tab for a in (0x2000, 0x2004, 0x2008)), '')
    # a conditional branch that ends a region: its not-taken path is a transfer into the next region (Debian's libc)
    edge = [(0x3000, 'cbz', ['x0', '0x3010']), (0x3004, 'ret', []), (0x3008, 'nop', []), (0x300c, 'b.eq', ['0x3000']), (0x3010, 'ret', [])]
    em, _ = la64.lift(edge, {0x3000, 0x3010}, 0x3000, 'arm64')
    eir = em[0][1]
    arm('a conditional branch at a region\'s end leaves for the next region on its not-taken path (never an undefined label)',
        'label %Y' in eir and 'musttail call void @R_3010(ptr %cpu)' in eir and 'label %L3010' not in eir.split('define void @R_3010')[0], '')
    out['arm64'] = (out['arm64'][0] + [('edge.ll', eir)], out['arm64'][1])
    ok, errs = True, []
    for a in ('arm64', 'x86_64'):
        for n, t in out[a][0]:
            pth = os.path.join(d, f'{a}-{n}'); open(pth, 'w').write(t)
            r = subprocess.run(['clang', '-target', f'{a}-apple-macos14.4', '-O1', '-c', pth, '-o', pth + '.o', '-Wno-override-module'] + la64.cflags(a),
                               capture_output=True, text=True)
            if r.returncode: ok = False; errs.append(f'{a} {n}: {r.stderr[-300:]}')
    arm('the lifted modules compile for arm64 and for x86_64 (clang)', ok, errs)
    # two units in one Mac program (the program and a kit library are lifted apart and linked together): nothing they
    # define may collide; ld -r reports a duplicate the way the final link does
    hd = la64.module_head('arm64')
    exported = [ln for ln in hd.splitlines() if re.match(r'define (?!internal |private |linkonce)', ln)]
    uo = []
    for k, (pfx, base) in enumerate((('lxa', 0x5000), ('lk_test', 0x9000))):
        mods_, _ = la64.lift([(base, 'add', ['x0', 'x0', '#0x1']), (base + 4, 'ret', [])], {base}, base, 'arm64', tab=f'la_entries_{pfx}')
        for n, t_ in mods_:
            pth = os.path.join(d, f'u{k}-{n}'); open(pth, 'w').write(t_)
            r = subprocess.run(['clang', '-target', 'arm64-apple-macos14.4', '-O1', '-c', pth, '-o', pth + '.o', '-Wno-override-module'],
                               capture_output=True, text=True)
            uo.append(pth + '.o')
    r = subprocess.run(['clang', '-arch', 'arm64', '-r', '-o', os.path.join(d, 'units.o')] + uo, capture_output=True, text=True)
    arm('two lifted units link into one program: the shared head defines nothing outside its unit',
        not exported and r.returncode == 0, (exported, r.stderr[-300:]))

    # the image: a fixed-address program's pointers move with it, the tail of a string does not
    class FakeElf:
        type, dyn = 2, {}
        phdrs = [dict(type=1, vaddr=0x400000, memsz=0x1000, filesz=0x1000, offset=0, flags=5),
                 dict(type=1, vaddr=0x401000, memsz=0x80000, filesz=0x30, offset=0x1000, flags=6)]
        def symbols(self, kind): return [('f', 0x400100, 4, 2, 1, 1)]
    data = bytearray(0x1030)
    struct.pack_into('<Q', data, 0x1000, 0x400100)            # a code pointer
    data[0x1008:0x1010] = b'abcdefgh'; struct.pack_into('<Q', data, 0x1010, 0x414243)   # "CBA" after text: a string's tail
    bias, lo, size, img, seeds, prob = la64.image(FakeElf(), bytes(data))
    arm('a fixed-address arm64 program moves to the route\'s base, and so does a code pointer in its data',
        bias == la64.LA_BASE - 0x400000 and struct.unpack_from('<Q', img, 0x1000)[0] == la64.LA_BASE + 0x100 and la64.LA_BASE + 0x100 in seeds, hex(bias))
    arm('a quadword that is the tail of a string is not taken for a pointer (negative control)',
        struct.unpack_from('<Q', img, 0x1010)[0] == 0x414243, hex(struct.unpack_from('<Q', img, 0x1010)[0]))
    class FakeDyn: cls, machine, interp, type = 64, 183, '/lib/ld-linux-aarch64.so.1', 3
    class FakeDynFixed: cls, machine, interp, type = 64, 183, '/lib/ld-linux-aarch64.so.1', 2
    why, why2 = a64_check(FakeDyn(), 'prog'), a64_check(FakeDynFixed(), 'prog')
    arm('a dynamically linked arm64 PIE is built; one linked at a fixed address is refused by name',
        why is None and bool(why2) and 'fixed address' in why2, (why, why2))
    # the userland kit per machine: arm64's pins are its own files, in its own folder, refused when the download differs
    asked = []
    try: userland_kit(os.path.join(d, 'kit-a64'), fetch=lambda u: asked.append(u) or b'not a deb', mach='arm64'); kerr = ''
    except SystemExit as ex: kerr = str(ex)
    arm('the arm64 userland kit is pinned like the x86-64 one: Debian, then the snapshot archive, refused when it differs',
        'libc6_2.41-12+deb13u5_arm64.deb' in kerr and 'SHA-256 differs' in kerr and len(asked) == 2 and asked[0].endswith('_arm64.deb')
        and all(f.endswith(('_arm64.deb', '_all.deb')) for f, _, _, _ in USERLAND_A64 + A64_DEV)
        and KIT_DIR_A64 != KIT_DIR, kerr[:200] or asked)
    arm('the arm64 kit holds the same package versions as the x86-64 one',
        [f.replace('_amd64.deb', '') for f, _, _, _ in USERLAND_X64] == [f.replace('_arm64.deb', '') for f, _, _, _ in USERLAND_A64], '')
    # the bridge's classes for arm64, read from tests/linux-a64/dyn/daisybr.h with clang's aarch64 Linux layouts
    hdr = os.path.join(H, 'tests', 'linux-a64', 'dyn', 'daisybr.h')
    api = c_api([hdr], r'br_\w+', 'extern', 'arm64')
    sig = {k: v[0] for k, v in api.items()}
    arm('arm64 bridge classes: long double L, a float aggregate w3, a double aggregate W2, a 40-byte result X40;, the ninth i',
        sig.get('br_ldmul') == 'LLd' and sig.get('br_vadd') == 'w3w3w3' and sig.get('br_swap') == 'W2W2'
        and sig.get('br_bigmake') == 'X40;p' and sig.get('br_sum9') == 'pppppppppi' and sig.get('br_format') == 'ipiF.'
        and not any(v[1] for v in api.values()), sig)
    nest = os.path.join(d, 'nest.h')
    open(nest, 'w').write('typedef struct { struct { float x, y; } p; float z; } br_n3;\ntypedef struct { double a[2]; double c; } br_a3;\n'
                          'typedef struct { union { float a; float b; } u; float c; } br_u2;\n'
                          'extern br_n3 br_nest(br_n3 v);\nextern br_a3 br_arr(br_a3 v);\nextern br_u2 br_un(br_u2 v);\n')
    sn = {k: v[0] for k, v in c_api([nest], r'br_\w+', 'extern', 'arm64').items()}
    arm('an arm64 float aggregate counts its members by size: a union of two floats is one member (w2, not w3), a nested '
        'record and an array member count each float',
        sn.get('br_un') == 'w2w2' and sn.get('br_nest') == 'w3w3' and sn.get('br_arr') == 'W3W3', sn)
    mixed = os.path.join(d, 'mixed.h'); open(mixed, 'w').write('typedef struct { float a; int b; } br_mix;\nextern br_mix br_m(br_mix x);\n')
    api2 = c_api([mixed], r'br_\w+', 'extern', 'arm64')
    arm('a structure of mixed float and integer members up to 16 bytes travels in x registers on both arm64 sides',
        api2.get('br_m') == ('pp', ''), api2)
    nr = {n: a for n, _, a, _, _ in SYSCALLS}
    arm('the arm64 system call numbers the probe uses map to the layer\'s names',
        (nr['write'], nr['exit_group'], nr['clone'], nr['futex'], nr['rt_sigaction'], nr['kill']) == (64, 94, 220, 98, 134, 129), '')

    # the proof: tests/linux-a64/a64probe.c, built for aarch64 Linux here, lifted, run natively, compared line by line
    t = os.path.join(H, 'tests', 'linux-a64'); pd = os.path.join(d, 'a64proof')
    os.makedirs(pd, exist_ok=True)
    r = subprocess.run(['sh', os.path.join(t, 'build.sh'), pd], capture_output=True, text=True)
    if r.returncode:
        print('UNKNOWN the arm64 proof did not run: no aarch64 Linux cross build here (clang --target=aarch64-linux-gnu with '
              'ld.lld): ' + (r.stderr.strip().splitlines() or ['?'])[-1][:200])
        return
    want = open(os.path.join(t, 'a64probe.expect')).read()
    host = 'arm64' if os.uname().machine == 'arm64' else 'x86_64'
    for f in ('a64probe', 'a64probe-pie'):
        with contextlib.redirect_stdout(io.StringIO()):
            exe = build_a64(os.path.join(pd, f), os.path.join(pd, 'o-' + f), 'probe', host)
        r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
        arm(f'the arm64 Linux probe ({f}) lifted for {host} prints what it prints on Linux and exits 7',
            r.stdout == want and r.returncode == 7, f'rc={r.returncode} {r.stderr[-200:]} diff: ' +
            ' | '.join(x for x in r.stdout.splitlines() if x + '\n' not in want)[:300])
    # the Intel slice of the same lift, run here under Rosetta: proves the x86-64 compile, not an Intel Mac
    if host == 'arm64' and subprocess.run(['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0:
        with contextlib.redirect_stdout(io.StringIO()):
            exe = build_a64(os.path.join(pd, 'a64probe'), os.path.join(pd, 'o-x86'), 'probe', 'x86_64')
        r = subprocess.run(['arch', '-x86_64', exe], capture_output=True, text=True, timeout=60)
        arm('the same probe lifted for x86_64 (run under Rosetta here) prints the same and exits 7',
            r.stdout == want and r.returncode == 7, f'rc={r.returncode} {r.stderr[-200:]}')
    else:
        print('UNKNOWN the x86_64 slice of the arm64 proof did not run here (no Rosetta); run the selftest on an Intel Mac')
    a64_dyn_arms(arm, d, host)
    a64_sig_arms(arm, pd, host)


def _run_bounded(cmd, secs, cwd=None):
    """(returncode or None when it was still running after secs, stdout, stderr)"""
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=secs, cwd=cwd)
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired as ex:
        return None, (ex.stdout or b'').decode(errors='replace') if isinstance(ex.stdout, bytes) else (ex.stdout or ''), ''


def a64_sig_arms(arm, pd, host):
    """signals in the arm64 route (tests/linux-a64/sigprobe.c): the sigaltstack, a precise SIGSEGV frame, a brk
    handler, a signal taken inside a call-free loop, a blocking read restarted (SA_RESTART) or cut short (-EINTR); and
    the negative controls: each mechanism switched off once shows the arm that needs it fail"""
    import contextlib
    sys.path.insert(0, os.path.join(H, 'tools', 'a64lift'))
    import la64
    # what the lift adds, on a tiny instruction list: a flush and pc before a load, entries at and after it and at an
    # svc, a check on a loop's back-edge
    prog = [(0x7000, 'mov', ['x19', '#0x5']), (0x7004, 'ldr', ['x0', '[x1]']), (0x7008, 'svc', ['#0']),
            (0x700c, 'subs', ['x19', 'x19', '#0x1']), (0x7010, 'b.ne', ['0x700c']), (0x7014, 'ret', [])]
    mods, info = la64.lift(prog, set(), 0x7000, 'arm64')
    ir, tab = mods[0][1], mods[-1][1]
    pre = ir[:ir.index('= load i64, ptr %t') if '= load i64, ptr %t' in ir else len(ir)]
    arm('before a load the lift stores the registers written since the last fault point and the load\'s own pc',
        'store i64 28676, ptr' in ir and re.search(r'%f\d+_x19 = load i64, ptr %x19', ir) is not None, '')
    arm('a fault point, the instruction after it and an svc are entry points (a handler resumes there; SA_RESTART reruns the svc)',
        all(f'i64 {x}, ptr @R_7000' in tab for x in (0x7004, 0x7008, 0x700c)), '')
    arm('a loop\'s back-edge checks lx_sig_flag and leaves through la_go when a signal waits',
        '@lx_sig_flag' in ir and 'store i64 28684, ptr' in ir, '')
    t = os.path.join(H, 'tests', 'linux-a64'); want = open(os.path.join(t, 'sigprobe.expect')).read()
    exe_of = {}
    slices = [host] + (['x86_64'] if host == 'arm64' and subprocess.run(['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0 else [])
    for a in slices:
        with contextlib.redirect_stdout(io.StringIO()):
            exe_of[a] = build_a64(os.path.join(pd, 'sigprobe'), os.path.join(pd, 'o-sig-' + a), 'sigprobe', a)
        rc, out, err = _run_bounded((['arch', '-x86_64'] if a != host else []) + [exe_of[a]], 30)
        arm(f'signals for {a}' + (' (under Rosetta)' if a != host else '') + ': sigaltstack, a precise SIGSEGV frame resumed past the load, '
            'brk, a signal taken in a call-free loop, a read restarted by SA_RESTART and cut short without it',
            rc == 3 and out == want, f'rc={rc} {err[-200:]} diff: ' + ' | '.join(x for x in out.splitlines() if x + '\n' not in want)[:300])
    rc, out, err = _run_bounded([exe_of[host], 'x'], 30)
    arm('a fault with no handler stops the program by name, exit 139 (negative control)',
        rc == 139 and 'segmentation fault' in err, f'rc={rc} {err[-200:]}')
    # the negative controls: each mechanism off once, the arm that needs it fails
    for flag, what, check in (('BACKEDGE', 'without the loop check the spinning loop never takes the signal',
                               lambda rc, out: rc is None and 'loop_signal_taken' not in out),
                              ('PRECISE', 'without the flush the SIGSEGV frame is not the program\'s state at the load',
                               lambda rc, out: 'segv_x19 4660' not in out or 'segv_pc_is_the_load 1' not in out)):
        setattr(la64, flag, False)
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                e_ = build_a64(os.path.join(pd, 'sigprobe'), os.path.join(pd, 'o-sig-no' + flag), 'sigprobe', host, cache=False)
        finally:
            setattr(la64, flag, True)
        rc, out, err = _run_bounded([e_], 8)
        arm(what + ' (negative control)', check(rc, out), f'rc={rc} out: {out[-300:]}')


def a64_dyn_arms(arm, d, host):
    """the dynamic arm64 route: tests/linux-a64/dyn (no glibc: the build-time linker, TLS variant I, a TLS descriptor,
    an ifunc, an init, and a bridged library on the Mac's conventions), the feature list against this Mac's processor
    (tests/linux-a64/featdiff.py), and the glibc proof (tests/linux-a64/glibc) when asked for (DAISY_A64_GLIBC_PROOF=1)"""
    import contextlib
    sys.path.insert(0, os.path.join(H, 'tools', 'a64lift'))
    import la64
    t = os.path.join(H, 'tests', 'linux-a64'); dd = os.path.join(d, 'a64dyn')
    r = subprocess.run(['sh', os.path.join(t, 'dyn', 'build.sh'), dd], capture_output=True, text=True)
    if r.returncode:
        print('UNKNOWN the arm64 dynamic proof did not build: ' + (r.stderr.strip().splitlines() or ['?'])[-1][:200]); return
    BRIDGES['libdaisybr.so.1'] = dict(name='daisytest', headers=['usr/include/daisybr.h'], export=r'br_\w+')
    try:
        L = Link(os.path.join(dd, 'dynprog'), dd, work=os.path.join(dd, 'w'))
        exe_, lib_ = L.mods[0], next(m for m in L.mods if m.name == 'libdyn.so')
        T = MACH['arm64']['rel']
        desc = [(off + lib_.bias) for off, ty, si, add in lib_.rela() if ty == T['TLSDESC']]
        dv = [struct.unpack_from('<QQ', L.img, a - L.base) for a in desc]
        arm('arm64 TLS variant I: the program\'s block right above the 16-byte TCB, the library\'s after it',
            exe_.tpoff == 16 and lib_.tpoff >= 16 + exe_.tls['memsz'] and L.tls_size == lib_.tpoff + lib_.tls['memsz'], (exe_.tpoff, lib_.tpoff, L.tls_size))
        arm('a TLS descriptor is the runtime\'s static resolver and the variable\'s offset from tp',
            len(dv) == 1 and dv[0][0] == LX_STUB_BASE + 16 * LX_STUB_TLSDESC and dv[0][1] == lib_.tpoff, [tuple(map(hex, x)) for x in dv])
        arm('the ifunc the program calls through its PLT is an IRELATIVE pair, the init array is one start-up function, nothing unresolved',
            len(L.irel) == 1 and len(L.inits) == 1 and not L.problems and not L.ldso, (L.irel, L.inits, L.problems))
        want = open(os.path.join(t, 'dyn', 'dynprog.expect')).read()
        slices = [host] + (['x86_64'] if host == 'arm64' and subprocess.run(['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0 else [])
        for a in slices:
            lib = os.path.join(dd, f'libdaisybr_{a}.dylib')
            subprocess.run(['clang', '-arch', a, '-dynamiclib', '-O1', '-I', os.path.join(t, 'dyn'), os.path.join(t, 'dyn', 'daisybr_mac.c'), '-o', lib], check=True)
            with contextlib.redirect_stdout(io.StringIO()):
                exe = build_a64(os.path.join(dd, 'dynprog'), os.path.join(dd, 'o-' + a), 'dynprog', a, root=dd)
            r = subprocess.run((['arch', '-x86_64'] if a != host else []) + [exe], capture_output=True, text=True, timeout=60,
                               env=dict(os.environ, DAISY_TESTLIB=lib))
            arm(f'a dynamic arm64 program with its own library and a bridged one, lifted for {a}' + (' (under Rosetta)' if a != host else '')
                + ', prints what it prints on Linux and exits 9',
                r.stdout == want and r.returncode == 9, f'rc={r.returncode} {r.stderr[-200:]} diff: ' +
                ' | '.join(x for x in r.stdout.splitlines() if x + '\n' not in want)[:300])
    finally:
        BRIDGES.pop('libdaisybr.so.1', None)
    # the feature list: every capability la64 offers was proved against this Mac's processor; one it does not offer
    # because it differs is caught (the guard measured both ways)
    if host == 'arm64':
        sys.path.insert(0, t)
        import featdiff
        rosetta = subprocess.run(['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0
        res = {x['feature']: x for x in featdiff.run(os.path.join(d, 'featdiff'), ['arm64'] + (['x86_64'] if rosetta else []))}
        on = list(la64.HWCAP_ON[2:]) + ['H2:' + n for n in la64.HWCAP2_ON if n != 'RNG']    # FP and ASIMD: every arm above
        bad = [f for f in on if not res.get(f, {}).get('native') or not res[f]['same'] or (rosetta and not res[f]['x86_same'])]
        arm('every feature offered in AT_HWCAP/AT_HWCAP2 gives this processor\'s results on both slices (featdiff)', not bad,
            {f: res.get(f, {}).get('why', 'no probe')[:120] for f in bad})
        arm('FCMA, which differs from the processor in its NaN cases, is caught and not offered (negative control)',
            res['FCMA']['same'] is False and 'FCMA' not in la64.HWCAP_ON, res['FCMA'].get('why', '')[:120])
    else:
        print('UNKNOWN the feature list was not proved here (not an arm64 Mac): run tests/linux-a64/featdiff.py on one')
    # the glibc program: Debian's ld.so, libc and libm lifted (minutes and about a gigabyte: asked for, not by default)
    if os.environ.get('DAISY_A64_GLIBC_PROOF') != '1':
        print('UNKNOWN the arm64 glibc proof did not run (lifting Debian\'s arm64 libc takes minutes and memory): '
              'tests/linux-a64/glibc/proof.sh on a build Mac, or DAISY_A64_GLIBC_PROOF=1 python3 tools/elf2mac.py --selftest')
        return
    root = a64_sysroot(); gd = os.path.join(d, 'a64glibc')
    r = subprocess.run(['sh', os.path.join(t, 'glibc', 'build.sh'), root, gd], capture_output=True, text=True)
    if r.returncode: arm('the arm64 glibc proof program builds', False, r.stderr[-300:]); return
    want = open(os.path.join(t, 'glibc', 'gprog.expect')).read()
    exe = build_a64(os.path.join(gd, 'usr', 'bin', 'gprog'), os.path.join(gd, 'o'), 'gprog', host, root=gd, kit=root)
    r = subprocess.run([exe], capture_output=True, text=True, timeout=300, cwd=gd)
    arm(f'a glibc arm64 program (libc, libm, two pthreads with TLS, dlopen) lifted for {host} prints what it prints on Linux and exits 5',
        r.stdout == want and r.returncode == 5, f'rc={r.returncode} {r.stderr[-300:]} out: {r.stdout[-300:]}')

# ================================================================ selftest
def _elf(machine=62, cls=64, etype=2, interp=None, needed=(), soname=None, pie=False, versions=None, payload=b'', ident8=b''):
    """a tiny but well-formed ELF: one PT_LOAD over the whole file, optional PT_INTERP and PT_DYNAMIC
    (strtab, DT_NEEDED, DT_SONAME, DT_FLAGS_1, .gnu.version_r), section headers (none but the null one)"""
    if cls == 32:
        b = bytearray(b'\x7fELF\x01\x01\x01\x00' + b'\0' * 8)
        b += struct.pack('<HHIIIIIHHHHHH', etype, machine, 1, 0x8048000 + 52 + 32, 52, 0, 0, 52, 32, 1, 40, 0, 0)
        b += struct.pack('<IIIIIIII', PT_LOAD, 0, 0x8048000, 0x8048000, 52 + 32, 52 + 32, 5, 0x1000)
        return bytes(b)
    strtab = bytearray(b'\0')
    def s(x):
        o = len(strtab); strtab.extend(x.encode() + b'\0'); return o
    ip = (interp.encode() + b'\0') if interp else b''
    dyn = [(DT_NEEDED, s(n)) for n in needed]
    if soname: dyn.append((DT_SONAME, s(soname)))
    if pie: dyn.append((DT_FLAGS_1, 0x08000000))
    vr = b''
    if versions:
        lib, names = versions
        lf = s(lib); aux = b''
        for k, n in enumerate(names):
            aux += struct.pack('<IHHII', 0, 0, 2 + k, s(n), 16 if k + 1 < len(names) else 0)
        vr = struct.pack('<HHIII', 1, len(names), lf, 16, 0) + aux
    nph = 1 + bool(ip) + 1
    hdr = 64 + 56 * nph
    o_ip = hdr; o_str = o_ip + len(ip); o_vr = (o_str + len(strtab) + 7) & ~7; o_dyn = (o_vr + len(vr) + 7) & ~7
    if vr: dyn += [(DT_VERNEED, o_vr), (DT_VERNEEDNUM, 1)]
    dyn = [(DT_STRTAB, o_str)] + dyn + [(0, 0)]
    dynb = b''.join(struct.pack('<qQ', t, v) for t, v in dyn)
    end = o_dyn + len(dynb)
    ph = struct.pack('<IIQQQQQQ', PT_LOAD, 5, 0, 0, 0, end + len(payload), end + len(payload), 0x1000)
    if ip: ph += struct.pack('<IIQQQQQQ', PT_INTERP, 4, o_ip, o_ip, o_ip, len(ip), len(ip), 1)
    ph += struct.pack('<IIQQQQQQ', PT_DYNAMIC, 6, o_dyn, o_dyn, o_dyn, len(dynb), len(dynb), 8)
    eh = b'\x7fELF\x02\x01\x01\x00' + (ident8 or b'\0' * 8)
    eh += struct.pack('<HHIQQQIHHHHHH', etype, machine, 1, 0x1000 if etype != 3 or pie else 0, 64, 0, 0, 64, 56, nph, 64, 0, 0)
    b = bytearray(eh + ph + ip + strtab)
    b += b'\0' * (o_vr - len(b)) + vr; b += b'\0' * (o_dyn - len(b)) + dynb
    return bytes(b) + payload


def _elf32(etype=2, vaddr=0x8048000, code=b'', data=b'', syms=(), rels=(), needed=(), soname=None, interp=None, machine=3, entry=0):
    """a small i386 ELF for the i386 route's arms: one PT_LOAD over the whole file at vaddr, optional PT_INTERP and
    PT_DYNAMIC (DT_STRTAB, DT_NEEDED, DT_SONAME, DT_REL), and sections: .text (code, executable), .data, .symtab.
    syms: (name, offset in .text, size, type); rels: (offset in .data, type, symbol index); entry: offset in .text"""
    dstr = bytearray(b'\0')
    def ds(x):
        o = len(dstr); dstr.extend(x.encode() + b'\0'); return o
    ip = (interp.encode() + b'\0') if interp else b''
    dyn = [(DT_NEEDED, ds(n)) for n in needed] + ([(DT_SONAME, ds(soname))] if soname else [])
    have_dyn = bool(interp or needed or soname or rels)
    nph = 1 + bool(ip) + have_dyn
    o = 52 + 32 * nph
    o_ip = o; o += len(ip)
    o_text = (o + 15) & ~15; o = o_text + len(code)
    o_data = (o + 15) & ~15; o = o_data + len(data)
    o_rel = (o + 3) & ~3; relb = b''.join(struct.pack('<II', vaddr + o_data + off, si << 8 | t) for off, t, si in rels); o = o_rel + len(relb)
    o_dstr = o; o += len(dstr) + 64
    if rels: dyn += [(DT_REL, vaddr + o_rel), (DT_RELSZ, len(relb))]
    dyn = [(DT_STRTAB, vaddr + o_dstr)] + dyn + [(0, 0)]
    o_dyn = (o + 3) & ~3; dynb = b''.join(struct.pack('<iI', t, v) for t, v in dyn) if have_dyn else b''; o = o_dyn + len(dynb)
    st = bytearray(b'\0'); sym = bytes(16)
    for nm, off, sz, typ in syms:
        k = len(st); st.extend(nm.encode() + b'\0'); sym += struct.pack('<IIIBBH', k, vaddr + o_text + off, sz, 1 << 4 | typ, 0, 1)
    o_sym = (o + 3) & ~3; o = o_sym + len(sym); o_st = o; o += len(st)
    sh = b'\0.text\0.data\0.symtab\0.strtab\0.shstrtab\0'; o_sh = o; o += len(sh)
    o_shdr = (o + 3) & ~3
    end = o_shdr + 40 * 6
    b = bytearray(end)
    b[0:52] = b'\x7fELF\x01\x01\x01\x00' + bytes(8) + struct.pack('<HHIIIIIHHHHHH', etype, machine, 1, vaddr + o_text + entry, 52, o_shdr, 0, 52, 32, nph, 40, 6, 5)
    ph = struct.pack('<IIIIIIII', PT_LOAD, 0, vaddr, vaddr, end, end, 7, 0x1000)
    if ip: ph += struct.pack('<IIIIIIII', PT_INTERP, o_ip, vaddr + o_ip, vaddr + o_ip, len(ip), len(ip), 4, 1)
    if have_dyn: ph += struct.pack('<IIIIIIII', PT_DYNAMIC, o_dyn, vaddr + o_dyn, vaddr + o_dyn, len(dynb), len(dynb), 6, 4)
    b[52:52 + len(ph)] = ph
    b[o_ip:o_ip + len(ip)] = ip; b[o_text:o_text + len(code)] = code; b[o_data:o_data + len(data)] = data
    b[o_rel:o_rel + len(relb)] = relb; b[o_dstr:o_dstr + len(dstr)] = dstr; b[o_dyn:o_dyn + len(dynb)] = dynb
    b[o_sym:o_sym + len(sym)] = sym; b[o_st:o_st + len(st)] = st; b[o_sh:o_sh + len(sh)] = sh
    shdrs = [bytes(40),
             struct.pack('<IIIIIIIIII', 1, 1, 6, vaddr + o_text, o_text, len(code), 0, 0, 16, 0),
             struct.pack('<IIIIIIIIII', 7, 1, 3, vaddr + o_data, o_data, len(data), 0, 0, 4, 0),
             struct.pack('<IIIIIIIIII', 13, 2, 0, 0, o_sym, len(sym), 4, 1, 4, 16),
             struct.pack('<IIIIIIIIII', 21, 3, 0, 0, o_st, len(st), 0, 0, 1, 0),
             struct.pack('<IIIIIIIIII', 29, 3, 0, 0, o_sh, len(sh), 0, 0, 1, 0)]
    b[o_shdr:end] = b''.join(shdrs)
    return bytes(b), vaddr + o_text, vaddr + o_data


def _ar_pack(members):
    out = b'!<arch>\n'
    for n, d in members:
        out += f'{n:<16}{0:<12}{0:<6}{0:<6}{"100644":<8}{len(d):<10}`\n'.encode() + d + (b'\n' if len(d) & 1 else b'')
    return out


def _tar_pack(files, comp=''):
    bio = io.BytesIO()
    with tarfile.open(fileobj=bio, mode='w:' + comp) as t:
        for n, d, mode in files:
            ti = tarfile.TarInfo(n); ti.size = len(d); ti.mode = mode; t.addfile(ti, io.BytesIO(d))
    return bio.getvalue()


def _cpio_pack(files):
    out = b''
    for k, (n, d, mode) in enumerate(files + [('TRAILER!!!', b'', 0)]):
        nb = n.encode() + b'\0'
        h = b'070701' + b''.join(b'%08X' % v for v in (k + 1, mode, 0, 0, 1, 0, len(d), 0, 0, 0, 0, len(nb), 0))
        out += h + nb + b'\0' * ((4 - (110 + len(nb)) % 4) % 4) + d + b'\0' * ((4 - len(d) % 4) % 4)
    return out


def _rpm_pack(files):
    def header(tags):
        idx, store = b'', b''
        for tag, val in tags:
            idx += struct.pack('>IIII', tag, 6, len(store), 1); store += val.encode() + b'\0'
        return b'\x8e\xad\xe8\x01\0\0\0\0' + struct.pack('>II', len(tags), len(store)) + idx + store
    sig = header([]); sig += b'\0' * ((8 - len(sig) % 8) % 8)
    main = header([(1000, 'tool'), (1001, '1.0'), (1022, 'x86_64'), (1124, 'cpio'), (1125, 'gzip')])
    lead = b'\xed\xab\xee\xdb\x03\x00' + b'\0' * 90
    return lead + sig + main + gzip.compress(_cpio_pack(files))


def _sqfs_pack(files):
    """a squashfs 4.0 image with nothing compressed (flags say so), for the AppImage and snap arms: files are
    (path, bytes | None for a folder | ('link', target), mode). One metadata block each for inodes and directories."""
    tree = {'': {}}
    for path, data, mode in files:
        parts = path.strip('/').split('/')
        for k in range(1, len(parts)):
            tree.setdefault('/'.join(parts[:k]), {})
        if data is None: tree.setdefault('/'.join(parts), {})
        else: tree['/'.join(parts)] = (data, mode)
    kids = {}
    for p in tree:
        if p: kids.setdefault(p.rsplit('/', 1)[0] if '/' in p else '', []).append(p)
    order = sorted((p for p in tree if p), key=lambda p: (p.count('/'), p)) + ['']   # the root last, numbered highest
    num = {p: k + 1 for k, p in enumerate(order)}
    BS = 131072
    body = bytearray(96)
    blocks = {}
    for p in order:
        v = tree[p]
        if isinstance(v, tuple) and isinstance(v[0], (bytes, bytearray)):
            blocks[p] = (len(body), [len(v[0][k:k + BS]) for k in range(0, len(v[0]), BS)]); body += v[0]
    # inode sizes first (they fix every inode's offset), then directory listings (they fix each folder's offset)
    def isz(p):
        v = tree[p]
        if isinstance(v, dict): return 32
        if isinstance(v[0], tuple): return 24 + len(v[0][1].encode())
        return 32 + 4 * len(blocks[p][1])
    ioff, o = {}, 0
    for p in order: ioff[p] = o; o += isz(p)
    def listing(p):
        ch = sorted(kids.get(p, []), key=lambda c: c.rsplit('/', 1)[-1].encode())
        if not ch: return b''
        out = struct.pack('<III', len(ch) - 1, 0, num[ch[0]])
        for c in ch:
            v = tree[c]; t = 1 if isinstance(v, dict) else 3 if isinstance(v[0], tuple) else 2
            nm = c.rsplit('/', 1)[-1].encode()
            out += struct.pack('<HhHH', ioff[c], num[c] - num[ch[0]], t, len(nm) - 1) + nm
        return out
    doff, dtab = {}, b''
    for p in order:
        if isinstance(tree[p], dict): doff[p] = len(dtab); dtab += listing(p)
    itab = b''
    for p in order:
        v = tree[p]; parent = (p.rsplit('/', 1)[0] if '/' in p else '') if p else None
        if isinstance(v, dict):
            nsub = sum(isinstance(tree[c], dict) for c in kids.get(p, []))
            itab += struct.pack('<HHHHII', 1, 0o755, 0, 0, 0, num[p])
            itab += struct.pack('<IIHHI', 0, 2 + nsub, len(listing(p)) + 3, doff[p], num[parent] if parent is not None else len(order) + 1)
        elif isinstance(v[0], tuple):
            t = v[0][1].encode()
            itab += struct.pack('<HHHHII', 3, 0o777, 0, 0, 0, num[p]) + struct.pack('<II', 1, len(t)) + t
        else:
            start, sizes = blocks[p]
            itab += struct.pack('<HHHHII', 2, v[1] & 0o7777, 0, 0, 0, num[p])
            itab += struct.pack('<IIII', start, 0xffffffff, 0, len(v[0])) + b''.join(struct.pack('<I', s | 1 << 24) for s in sizes)
    assert len(itab) <= 8192 and len(dtab) <= 8192
    it_start = len(body); body += struct.pack('<H', len(itab) | 0x8000) + itab
    dt_start = len(body); body += struct.pack('<H', len(dtab) | 0x8000) + dtab
    ids = len(body); body += struct.pack('<H', 4 | 0x8000) + struct.pack('<I', 0)
    idt = len(body); body += struct.pack('<Q', ids)
    flags = 0x1 | 0x2 | 0x8 | 0x10 | 0x200 | 0x800
    # the fragment table field points where that (empty) table would start: readers take the directory table as
    # the bytes between the two, as mksquashfs lays them out
    sb = struct.pack('<IIIIIHHHHHHQQQQQQQQ', 0x73717368, len(order), 0, BS, 0, 1, 17, flags, 1, 4, 0,
                     ioff[''], len(body), idt, 2 ** 64 - 1, it_start, dt_start, ids, 2 ** 64 - 1)
    body[:96] = sb
    return bytes(body) + b'\0' * (-len(body) % 4096)



def _raises(fn):
    try: fn()
    except SystemExit: return True
    return False


def selftest():
    fails = []
    def arm(name, ok, got=''):
        print(('ok    ' if ok else 'FAIL  ') + name + (f'   [{got}]' if not ok else ''))
        if not ok: fails.append(name)
    d = tempfile.mkdtemp(prefix='elf2mac-')
    # the userland kit: a download that is not the pinned file stops with both addresses named, and nothing is marked done
    kd = os.path.join(d, 'kit'); asked = []
    try: userland_kit(kd, fetch=lambda u: asked.append(u) or b'not a deb'); kerr = ''
    except SystemExit as ex: kerr = str(ex)
    pd = os.path.join(d, 'plugs'); os.makedirs(pd)
    elfso = lambda extra: b'\x7fELF\x02\x01\x01' + bytes(9) + struct.pack('<HH', 3, 62) + bytes(40) + extra
    open(os.path.join(pd, 'Verb.so'), 'wb').write(elfso(b'\x00VSTPluginMain\x00'))
    open(os.path.join(pd, 'libz.so.1'), 'wb').write(elfso(b'\x00inflate\x00'))
    open(os.path.join(pd, 'Win.dll'), 'wb').write(b'MZ' + b'\x00VSTPluginMain\x00')
    arm('a Linux VST plug-in is found by its VSTPluginMain; a plain library and a Windows one are not',
        [os.path.basename(x) for x in plugscan(pd)] == ['Verb.so'], plugscan(pd))
    hp = os.path.join(pd, 'lxplug'); open(hp, 'wb').write(b'\x7fELF' + b'x' * 64 + b'DAISY-LXPLUG-SLOT\x00' + bytes(256 - 18) + b'tail')
    plugslot(hp, 'Verb.so', hp + '.v'); hb = open(hp + '.v', 'rb').read()
    try: plugslot(hp, 'x' * 300 + '.so', hp + '.w'); long_ok = False
    except SystemExit: long_ok = True
    arm("the plug-in's file name goes into the helper's slot, same size, and one too long for it is refused",
        b'Verb.so\x00' in hb and len(hb) == os.path.getsize(hp) and hb.endswith(b'tail') and long_ok, (len(hb), long_ok))
    arm('a userland kit download that is not the pinned file is refused, from Debian and from the snapshot archive',
        'SHA-256 differs' in kerr and len(asked) == 2 and 'snapshot.debian.org/file/' in asked[1] and not os.path.exists(os.path.join(kd, '.daisy-kit')), kerr or asked)
    def put(n, b):
        p = os.path.join(d, n); open(p, 'wb').write(b); return p
    try:
        static = _elf(etype=2, payload=b'\x90' * 32)
        dyn = _elf(etype=3, interp='/lib64/ld-linux-x86-64.so.2', needed=['libSDL2-2.0.so.0', 'libGL.so.1', 'libc.so.6'],
                   pie=True, versions=('libc.so.6', ['GLIBC_2.2.5', 'GLIBC_2.34', 'GLIBC_2.17']))
        spie = _elf(etype=3, pie=True)
        so = _elf(etype=3, soname='libfoo.so.1', needed=['libc.so.6'])
        a64 = _elf(machine=183, etype=3, interp='/lib/ld-linux-aarch64.so.1', needed=['libc.so.6'], pie=True)
        i386 = _elf(cls=32, machine=3)
        musl = _elf(etype=3, interp='/lib/ld-musl-x86_64.so.1', needed=['libc.so'], pie=True)

        f = identify(put('static', static))
        arm('a static x86-64 ELF reads static, x86_64, route lift-x86_64',
            f['kind'] == 'elf' and f['type'] == 'static' and f['machine'] == 'x86_64' and f['route'] == 'lift-x86_64', f.get('type'))
        f = identify(put('game', dyn))
        arm('a dynamic PIE names its interpreter, DT_NEEDED in order, and needs sdl2+gl',
            f['type'] == 'pie' and f['interp'] == '/lib64/ld-linux-x86-64.so.2' and f['needed'] == ['libSDL2-2.0.so.0', 'libGL.so.1', 'libc.so.6']
            and f['needs'] == ['gl', 'sdl2'], f'{f["type"]} {f["needed"]} {f["needs"]}')
        arm('the newest glibc symbol version it asks for is GLIBC_2.34 (version order, not text order)',
            f.get('glibc_min') == 'GLIBC_2.34' and f.get('libc') == 'glibc', f.get('glibc_min'))
        f = identify(put('spie', spie))
        arm('a static-pie (ET_DYN, no interpreter, DF_1_PIE) reads static-pie', f['type'] == 'static-pie' and f['route'] == 'lift-x86_64', f['type'])
        f = identify(put('libfoo.so.1', so))
        arm('a shared library reads shared-library with its soname', f['type'] == 'shared-library' and f['soname'] == 'libfoo.so.1', f['type'])
        f = identify(put('a64', a64))
        arm('a dynamic arm64 ELF takes its own route name (linked at build time, then lifted)',
            f['machine'] == 'arm64' and f['route'] == 'lift-arm64-dynamic', f['route'])
        f = identify(put('a64s', _elf(machine=183, etype=2, payload=b'\x1f\x20\x03\xd5' * 8)))
        arm('a static arm64 ELF takes the arm64 lift route, never a re-link', f['machine'] == 'arm64' and f['route'] == 'lift-arm64', f['route'])
        f = identify(put('i386', i386))
        arm('a 32-bit x86 ELF takes the 32-bit lifter route', f['cls'] == 32 and f['machine'] == 'i386' and f['route'] == 'lift-i386', f['route'])
        f = identify(put('m', musl))
        arm('a musl program reads libc musl', f.get('libc') == 'musl', f.get('libc'))
        arm('a file that is not ELF is not called ELF', identify(put('txt', b'hello world, not a program' * 4))['kind'] == 'unknown')
        # ranking (review 12-07): java -jar, helper words inside names, 64-bit pairs
        def tree(name, files):
            r0 = os.path.join(d, name)
            for rel, data in files:
                q = os.path.join(r0, rel); os.makedirs(os.path.dirname(q), exist_ok=True); open(q, 'wb').write(data); os.chmod(q, 0o755)
            return r0
        big = _elf(etype=2, payload=b'\x90' * 400000)
        jr = rank(tree('JGame', [('jre/bin/java', big), ('game.jar', b'PK\3\4'),
                                 ('jgame.desktop', b'[Desktop Entry]\nType=Application\nName=JGame\nExec=jre/bin/java -jar game.jar\n')]), 'jgame')
        arm('Exec=java -jar: the jar is recorded and the bundled java is not the program', jr['java'] == ['game.jar'] and jr['candidates'][0]['score'] < 0, json.dumps(jr)[:300])
        cr = rank(tree('Contest', [('contest', static), ('bin/levelpack', big), ('bin/crash_reporter', big)]), 'contest')
        arm('a program named "contest" is not a "test" helper (a bigger tool beside it loses); crash_reporter still is',
            cr['program'] == 'contest' and 'helper' in cr['candidates'][-1]['why'], json.dumps(cr['candidates'])[:300])
        pr = rank(tree('Pair', [('pair.x86', _elf(machine=3, cls=32) + b'\0' * 400000), ('pair.x86_64', static)]), 'pair')
        sr = rank(tree('Mind', [('jre/bin/java', big), ('jre/lib/libjvm.so', big), ('desktop.jar', b'PK\3\4'),
                                ('Mind', b'#!/bin/sh\ncd "$(dirname "$0")"\n./jre/bin/java -Xmx2g -jar desktop.jar "$@"\n')]), 'mind')
        arm('a start script running "java -jar desktop.jar" records the jar, the bundled java is not the program', sr['java'] == ['desktop.jar'] and sr['candidates'][0]['score'] < 0, json.dumps(sr)[:300])
        arm('the 64-bit build of a pair wins over a bigger 32-bit one', pr['program'] == 'pair.x86_64', json.dumps(pr['candidates'])[:300])

        # AppImage type 2: the runtime is an ELF marked AI\x02, the squashfs starts where the ELF ends
        sq = b'hsqs' + struct.pack('<IIIIHHHHHH', 1, 0, 131072, 0, 4, 17, 0, 0, 0, 0) + b'\0' * 64
        rt = _elf(etype=2, ident8=b'AI\x02\0\0\0\0\0')
        f = identify(put('Game.AppImage', rt + sq))
        arm('an AppImage (type 2) is found, its squashfs at the ELF end, xz compression read',
            f['kind'] == 'appimage' and f['fs_offset'] == len(rt) and f['fs_compression'] == 'xz', f'{f.get("kind")} {f.get("fs_offset")} {len(rt)}')
        rt2 = _elf(etype=2)
        f = identify(put('Unmarked.AppImage', rt2 + sq))
        arm('an AppImage without the AI mark is still found by the squashfs after the ELF', f['kind'] == 'appimage', f['kind'])
        prog = _elf(etype=3, interp='/lib64/ld-linux-x86-64.so.2', needed=['libSDL2-2.0.so.0', 'libc.so.6'], pie=True)
        desk = b'[Desktop Entry]\nExec=game\n'
        data = _tar_pack([('./usr/games/game', prog, 0o755), ('./usr/lib/x86_64-linux-gnu/libgame.so.1', so, 0o644),
                          ('./usr/share/applications/game.desktop', desk, 0o644)], 'xz')
        ctrl = _tar_pack([('./control', b'Package: game\nVersion: 1.0\nArchitecture: amd64\nDepends: libsdl2-2.0-0\n', 0o644)], 'gz')
        f = identify(put('game_1.0_amd64.deb', _ar_pack([('debian-binary', b'2.0\n'), ('control.tar.gz', ctrl), ('data.tar.xz', data)])))
        arm('a .deb: control fields, data.tar.xz listed, the program ranked before the library, the .desktop found',
            f['kind'] == 'deb' and f.get('package') == 'game' and f.get('architecture') == 'amd64' and f['candidates'][0]['path'] == 'usr/games/game'
            and f['desktop'] == ['usr/share/applications/game.desktop'], json.dumps(f.get('candidates')))
        # a .deb's dependencies from a (planted) pinned index: the data package and a library come along, glibc's set and
        # a bridged library do not, an alternative takes the first the index has, a virtual name its provider; a file
        # that is not the one the index names is refused
        import lzma as _lz
        mk = lambda nm, fs: _ar_pack([('debian-binary', b'2.0\n'), ('control.tar.gz', _tar_pack([('./control', f'Package: {nm}\n'.encode(), 0o644)], 'gz')),
                                     ('data.tar.xz', _tar_pack(fs, 'xz'))])
        dd = {'game-data': mk('game-data', [('./usr/share/games/game/level1', b'L1', 0o644)]),
              'libpng16-16t64': mk('libpng16-16t64', [('./usr/lib/x86_64-linux-gnu/libpng16.so.16', so, 0o644)]),
              'libz-new': mk('libz-new', [('./usr/lib/x86_64-linux-gnu/libz.so.1', so, 0o644)])}
        stanza = lambda nm, dep, prov='': (f'Package: {nm}\nVersion: 1\nFilename: pool/main/x/{nm}_1_amd64.deb\nSize: {len(dd[nm])}\n'
                                           f'SHA256: {hashlib.sha256(dd[nm]).hexdigest()}\n' + (f'Depends: {dep}\n' if dep else '') + (f'Provides: {prov}\n' if prov else ''))
        ix = _lz.compress(('\n'.join([stanza('game-data', ''), stanza('libpng16-16t64', 'libc6 (>= 2.2), zlib-virtual'),
                                        stanza('libz-new', 'libc6', 'zlib-virtual'), 'Package: libc6\nVersion: 2\nFilename: x\n',
                                        'Package: libsdl2-2.0-0\nVersion: 2\nFilename: y\n'])).encode())
        saved = dict(DEBIAN_INDEX); DEBIAN_INDEX['amd64'] = hashlib.sha256(ix).hexdigest()
        got_urls = []
        def dfetch(u, bad=False):
            got_urls.append(u)
            if u.endswith('Packages.xz'): return ix
            nm = u.rsplit('/', 1)[1].split('_')[0]
            return dd[nm] + (b'x' if bad and nm == 'libz-new' else b'')
        try:
            R_ = _Root(os.path.join(d, 'debdeps')); ri = dict(architecture='amd64', package='game',
                                                              depends='game-data (= 1), libc6 (>= 2.38), libsdl2-2.0-0, libpng-none | libpng16-16t64')
            got = deb_deps(ri, R_, fetch=dfetch, where=os.path.join(d, 'debidx'))
            okf = all(os.path.exists(os.path.join(R_.root, f_)) for f_ in ('usr/share/games/game/level1', 'usr/lib/x86_64-linux-gnu/libpng16.so.16',
                                                                         'usr/lib/x86_64-linux-gnu/libz.so.1'))
            arm('a .deb\'s Depends: its data package, a library (by the alternative the index has) and that library\'s virtual '
                'dependency (by its provider) are fetched from the pinned snapshot and unpacked; glibc\'s and the bridged SDL2 are not',
                sorted(got) == ['game-data 1', 'libpng16-16t64 1', 'libz-new 1'] and okf
                and all('snapshot.debian.org/archive/debian/' + DEBIAN_SNAPSHOT in u_ for u_ in got_urls), (got, got_urls[:2]))
            try: deb_deps(ri, _Root(os.path.join(d, 'debdeps2')), fetch=lambda u: dfetch(u, True), where=os.path.join(d, 'debidx')); bad_ = ''
            except SystemExit as ex: bad_ = str(ex)
            arm('negative control: a package whose bytes are not the ones the pinned index names is refused by name', 'libz-new' in bad_ and 'SHA-256' in bad_, bad_)
            try: deb_index('amd64', fetch=lambda u: ix + b'!', where=os.path.join(d, 'debidx3')); bi = ''
            except SystemExit as ex: bi = str(ex)
            arm('negative control: an index that is not the pinned one is refused', 'not the pinned one' in bi, bi)
            try: mac_libs({'sdl2'}, where=os.path.join(d, 'maclibs'), fetch=lambda u: b'not the release'); ml = ''
            except SystemExit as ex: ml = str(ex)
            arm('the Mac\'s SDL2 for a build outside DAISY.app is the pinned release: another file is refused by name, and the bridge '
                'looks in that cache', 'not the pinned file' in ml and 'Library/Caches/DAISY/mac-libs' in open(os.path.join(H, 'linux', 'lx_bridge.c')).read(), ml)
            nf = deb_fetch_named('amd64', os.path.join(d, 'named'), ['libpng16-16t64', 'zlib-virtual'], fetch=dfetch, where=os.path.join(d, 'debidx'))
            kd = deb_fetch_named('amd64', os.path.join(d, 'namedk'), ['game-data'], keep=True, fetch=dfetch, where=os.path.join(d, 'debidx'))
            try: deb_fetch_named('amd64', os.path.join(d, 'named2'), ['no-such-pkg'], fetch=dfetch, where=os.path.join(d, 'debidx')); nn = ''
            except SystemExit as ex: nn = str(ex)
            arm('debfetch: named packages only (no closure: libpng16-16t64\'s own Depends are not fetched), a virtual name by its '
                'provider, unpacked with lib -> usr/lib; --deb keeps the checked .deb itself; a name the index lacks stops by name',
                nf == ['libpng16-16t64 1', 'libz-new 1'] and os.path.islink(os.path.join(d, 'named', 'lib'))
                and os.path.exists(os.path.join(d, 'named', 'lib', 'x86_64-linux-gnu', 'libz.so.1'))
                and [os.path.basename(x) for x in kd] == ['game-data_1_amd64.deb'] and open(kd[0], 'rb').read() == dd['game-data']
                and 'no-such-pkg' in nn, (nf, kd, nn))
        finally:
            DEBIAN_INDEX.clear(); DEBIAN_INDEX.update(saved)
        # the program is the package's own, never a dependency's executable
        try:
            DEBIAN_INDEX['amd64'] = hashlib.sha256(ix).hexdigest()
            dd['libz-new'] = mk('libz-new', [('./usr/lib/x86_64-linux-gnu/libz.so.1', so, 0o644), ('./usr/bin/zhelper', prog, 0o755)])
            stz = stanza('libz-new', 'libc6', 'zlib-virtual')
            ix = _lz.compress(('\n'.join([stanza('game-data', ''), stanza('libpng16-16t64', 'libc6 (>= 2.2), zlib-virtual'), stz])).encode())
            DEBIAN_INDEX['amd64'] = hashlib.sha256(ix).hexdigest()
            main_ = put('game_1.0_amd64.deb', _ar_pack([('debian-binary', b'2.0\n'), ('control.tar.gz', _tar_pack([('./control',
                        b'Package: game\nVersion: 1.0\nArchitecture: amd64\nDepends: game-data, libpng16-16t64\n', 0o644)], 'gz')),
                        ('data.tar.xz', _tar_pack([('./usr/games/game', prog, 0o755)], 'xz'))]))
            os.environ['DAISY_DEB_INDEX_CACHE'] = os.path.join(d, 'debidx4')
            u_ = unpack(main_, os.path.join(d, 'debown'), deps=True, deb_fetch=dfetch)
            arm('a .deb with its dependencies: the program is the package\'s own (usr/games/game), never a dependency\'s executable '
                '(usr/bin/zhelper of libz-new), which stays in the folder as data', [c['path'] for c in u_['candidates']] == ['usr/games/game']
                and os.path.exists(os.path.join(u_['root'], 'usr/bin/zhelper')) and len(u_.get('deps') or []) == 3, (u_.get('candidates'), u_.get('deps'), u_.get('deps_error')))
        finally:
            os.environ.pop('DAISY_DEB_INDEX_CACHE', None)
            DEBIAN_INDEX.clear(); DEBIAN_INDEX.update(saved)
        # a program whose dynamic section's strings lie past its first 64 KB (Debian's /usr/games/blobwars: its section
        # headers sit at 297 KB) is still a program to rank (the whole file is read when 64 KB are not enough)
        bigp = put('bigprog', _elf(etype=3, interp='/lib64/ld-linux-x86-64.so.2', needed=['lib' + 'x' * 70000 + '.so.1', 'libc.so.6'], pie=True))
        try: Elf(open(bigp, 'rb').read(1 << 16), bigp); cut_ = 'parsed'
        except (ValueError, struct.error): cut_ = 'cut'
        arm('a program whose headers lie past 64 KB is found by its ELF header (the first 64 KB alone do not parse: '
            f'{cut_})', _elf_info(bigp) == ('x86_64', 'pie') and cut_ == 'cut', (_elf_info(bigp), cut_))
        arm('the x86-64 and arm64 userland kits carry the headers every bridge reads (each BRIDGES header under a pinned package)',
            all(any(f_.startswith(n_ + '_') for f_, *_ in USERLAND['x86_64']) and any(f_.startswith(n_ + '_') for f_, *_ in USERLAND['arm64'])
                for n_ in ('libsdl2-dev', 'libgl-dev', 'libegl-dev', 'mesa-common-dev', 'x11proto-dev', 'libx11-dev', 'libxcb1-dev',
                           'libasound2-dev', 'libpulse-dev', 'libvulkan-dev')), '')
        f = identify(put('tool-1.0.x86_64.rpm', _rpm_pack([('./usr/bin/tool', static, 0o100755), ('./usr/share/doc/tool/README', b'x', 0o100644)])))
        arm('an .rpm: header tags read, gzip cpio payload listed, the program found',
            f['kind'] == 'rpm' and f.get('name') == 'tool' and f.get('arch') == 'x86_64' and f.get('payload_format') == 'cpio'
            and [c['path'] for c in f['candidates']] == ['usr/bin/tool'], json.dumps(f))
        f = identify(put('game-linux.tar.gz', _tar_pack([('game/bin/game.x86_64', static, 0o755), ('game/data/pak0', b'data', 0o644)], 'gz')))
        arm('a .tar.gz: the program inside is found', f['kind'] == 'tar' and [c['path'] for c in f['candidates']] == ['game/bin/game.x86_64'], json.dumps(f))
        f = identify(put('plain.tar', _tar_pack([('a/run', static, 0o755)])))
        arm('a plain .tar (ustar) is found', f['kind'] == 'tar' and len(f['candidates']) == 1, f['kind'])
        arm('a snap (squashfs) is found', identify(put('app.snap', sq))['kind'] == 'snap')
        arm('a Flatpak bundle is found by name', identify(put('app.flatpak', b'\0' * 128))['kind'] == 'flatpak')
        arm('a makeself .run installer is found', identify(put('setup.run', b'#!/bin/sh\n# This script was generated using Makeself 2.4.5\n' + b'\0' * 64))['kind'] == 'makeself')
        # ---- D1: unpack each package kind to a folder and choose the program the package itself says to run
        exe_ = _elf(etype=3, interp='/lib64/ld-linux-x86-64.so.2', needed=['libc.so.6'], pie=True)
        big = lambda: exe_ + b'\0' * 300000          # a helper made bigger than the program: size alone must not win
        def un(name, blob):
            o = os.path.join(d, 'u-' + name); return unpack(put(name, blob), o), o
        sqa = _sqfs_pack([('AppRun', static, 0o755), ('game.desktop', b'[Desktop Entry]\nType=Application\nName=Game\nExec=game %U\n', 0o644),
                          ('usr/bin/game', exe_, 0o755), ('usr/lib/game/crashreporter', big(), 0o755),
                          ('usr/lib/libfoo.so.1', so, 0o644), ('usr/lib/libfoo.so', ('link', 'libfoo.so.1'), 0o777)])
        if os.path.exists(SEVENZ):
            f, o = un('Game-1.2-x86_64.AppImage', rt + sqa)
            c = f['candidates']
            arm('an AppImage (type 2) unpacks from its squashfs offset; the .desktop Exec= program is first, not the bigger crash reporter or the ELF AppRun',
                f['program'] == 'usr/bin/game' and '.desktop' in c[0]['why'] and os.path.islink(os.path.join(o, 'usr/lib/libfoo.so'))
                and [x['path'] for x in c][-2:] in (['AppRun', 'usr/lib/game/crashreporter'], ['usr/lib/game/crashreporter', 'AppRun']), json.dumps(c))
            sqb = _sqfs_pack([('AppRun', b'#!/bin/sh\nHERE="$(dirname "$(readlink -f "${0}")")"\nexport LD_LIBRARY_PATH="$HERE/usr/lib"\nexec "$HERE/usr/bin/real.bin" "$@"\n', 0o755),
                              ('usr/bin/real.bin', exe_, 0o755), ('usr/bin/zsync-helper', big(), 0o755)])
            f, o = un('Tool.AppImage', rt + sqb)
            arm('an AppImage with a script AppRun: the program its exec line names is first', f['program'] == 'usr/bin/real.bin' and 'AppRun' in f['candidates'][0]['why'], json.dumps(f['candidates']))
            f, o = un('tool.snap', _sqfs_pack([('meta/snap.yaml', b'name: tool\napps:\n  tool:\n    command: bin/tool\n', 0o644), ('bin/tool', exe_, 0o755)]))
            arm('a snap unpacks (squashfs) and its program is found', f['kind'] == 'snap' and f['program'] == 'bin/tool', json.dumps(f))
            iso_dir = os.path.join(d, 'isosrc'); os.makedirs(os.path.join(iso_dir, 'usr', 'bin'))
            open(os.path.join(iso_dir, 'AppRun'), 'w').write('#!/bin/sh\nexec "${APPDIR}/usr/bin/old" "$@"\n')
            open(os.path.join(iso_dir, 'usr', 'bin', 'old'), 'wb').write(exe_)
            r = subprocess.run(['hdiutil', 'makehybrid', '-iso', '-joliet', '-o', os.path.join(d, 'old.iso'), iso_dir], capture_output=True, text=True) \
                if shutil.which('hdiutil') else None
            if r is not None and r.returncode == 0:
                iso = bytearray(open(os.path.join(d, 'old.iso'), 'rb').read()); rt1 = _elf(etype=2, ident8=b'AI\x01\0\0\0\0\0')
                iso[:len(rt1)] = rt1   # a type 1 AppImage: the runtime ELF sits in the ISO's unused system area
                f, o = un('Old.AppImage', bytes(iso))
                arm('an AppImage type 1 (ISO 9660) unpacks and AppRun names its program', f['kind'] == 'appimage' and f['program'] == 'usr/bin/old', json.dumps(f))
            else:
                arm('an AppImage type 1 (ISO 9660) arm needs hdiutil to make the ISO', False, r.stderr if r else 'no hdiutil')
        else:
            arm('the AppImage and snap arms need 7zz (7-Zip)', False, SEVENZ)
        data = _tar_pack([('./usr/games/game', b'', 0o755), ('./opt/game/game.x86_64', exe_, 0o755), ('./opt/game/crash-handler', big(), 0o755),
                          ('./usr/share/applications/game.desktop', b'[Desktop Entry]\nExec=env SDL_X=1 /usr/games/game\n', 0o644)], 'xz')
        # tarfile cannot add a symlink through _tar_pack's TarInfo default: make the absolute link by hand
        bio = io.BytesIO()
        with tarfile.open(fileobj=bio, mode='w:xz') as t:
            for n, b_, m in [('./opt/game/game.x86_64', exe_, 0o755), ('./opt/game/crash-handler', big(), 0o755),
                             ('./usr/share/applications/game.desktop', b'[Desktop Entry]\nExec=env SDL_X=1 /usr/games/game\n', 0o644)]:
                ti = tarfile.TarInfo(n); ti.size = len(b_); ti.mode = m; t.addfile(ti, io.BytesIO(b_))
            ti = tarfile.TarInfo('./usr/games/game'); ti.type = tarfile.SYMTYPE; ti.linkname = '/opt/game/game.x86_64'; t.addfile(ti)
        f, o = un('game_1.0_amd64.deb', _ar_pack([('debian-binary', b'2.0\n'), ('control.tar.gz', ctrl), ('data.tar.xz', bio.getvalue())]))
        lk = os.path.join(o, 'usr/games/game')
        arm('a .deb unpacks data.tar.xz; an absolute link is re-aimed inside the folder; Exec=env ... /usr/games/game reaches the real program',
            f['program'] == 'opt/game/game.x86_64' and os.path.islink(lk) and not os.readlink(lk).startswith('/')
            and os.path.realpath(lk) == os.path.realpath(os.path.join(o, 'opt/game/game.x86_64')), json.dumps(f))
        f, o = un('tool-1.0.x86_64.rpm', _rpm_pack([('./usr/bin/tool', exe_, 0o100755), ('./usr/bin/tool-helper', big(), 0o100755), ('./usr/share/doc/tool/README', b'x', 0o100644)]))
        arm('an .rpm unpacks its gzip cpio; the program named like the package beats a bigger helper',
            f['program'] == 'usr/bin/tool' and f['files'] == 3 and 'named after the package' in f['candidates'][0]['why'], json.dumps(f))
        bio = io.BytesIO()
        with tarfile.open(fileobj=bio, mode='w:gz') as t:
            for n, b_, m in [('game/start.sh', b'#!/bin/bash\ncd "$(dirname "$0")"\n./bin/game.x86_64 "$@"\n', 0o755), ('game/bin/game.x86_64', exe_, 0o755),
                             ('game/bin/CrashReporter', big(), 0o755), ('../evil', b'x', 0o644), ('game/Data/a', b'1', 0o644), ('game/data/a', b'2', 0o644)]:
                ti = tarfile.TarInfo(n); ti.size = len(b_); ti.mode = m; t.addfile(ti, io.BytesIO(b_))
            ti = tarfile.TarInfo('game/escape'); ti.type = tarfile.SYMTYPE; ti.linkname = '../../../../../../tmp'; t.addfile(ti)
        f, o = un('game-linux-1.0.tar.gz', bio.getvalue())
        arm('a .tar.gz with a start script: the program it runs is first; a ../ member and a link out of the folder are refused and listed; a case collision is named',
            f['program'] == 'game/bin/game.x86_64' and 'start script' in f['candidates'][0]['why']
            and {s_[0] for s_ in f['skipped']} == {'../evil', 'game/escape'} and not os.path.exists(os.path.join(d, 'evil'))
            and f['collisions'] == [['game/data/a', 'game/Data/a']], json.dumps(f))
        try:
            _raw = _tar_pack([('tool/bin/tool', exe_, 0o755)])
            try:
                from compression import zstd as _z; _zb = _z.compress(_raw); _how = 'Python 3.14 zstd'
            except ImportError:   # the zstd program DAISY ships (Python before 3.14)
                if not ZSTD: raise
                _zb = subprocess.run([ZSTD, '-q', '-c'], input=_raw, capture_output=True).stdout; _how = 'the zstd program'
            f, o = un('tool.tar.zst', _zb)
            arm(f'a .tar.zst unpacks ({_how})', f['program'] == 'tool/bin/tool', json.dumps(f))
        except ImportError:
            arm('a .tar.zst arm needs Python 3.14 or the zstd program', False)
        payload = _tar_pack([('./installer/game', exe_, 0o755), ('./installer/uninstall', big(), 0o755)], 'gz')
        head_ = b'#!/bin/sh\n# This script was generated using Makeself 2.4.5\nskip="5"\noffset=`head -n "$skip" "$0" | wc -c`\nexit 0\n'
        f, o = un('game-setup.run', head_ + payload)
        arm('a makeself .run unpacks from the line count its script gives (skip="5"); the uninstaller is not the program',
            f['kind'] == 'makeself' and f['program'] == 'installer/game' and f['candidates'][-1]['path'] == 'installer/uninstall', json.dumps(f))
        import io as _io, zipfile as _zf
        _zb = _io.BytesIO()
        with _zf.ZipFile(_zb, 'w') as z:
            zi = _zf.ZipInfo('data/noarch/game/questgame.x86_64'); zi.external_attr = 0o755 << 16; z.writestr(zi, exe_)
            zi = _zf.ZipInfo('data/noarch/start.sh'); zi.external_attr = 0o755 << 16
            z.writestr(zi, b'#!/bin/bash\ncd "$(dirname "$0")/game"\nexec ./questgame.x86_64 "$@"\n')
            z.writestr('scripts/config.lua', b'-- mojosetup')
        gpay = _tar_pack([('./startmojo.sh', b'#!/bin/sh\nexec ./bin/linux/x86_64/mojosetup "$@"\n', 0o755),
                          ('./bin/linux/x86_64/mojosetup', big(), 0o755)], 'gz')
        ghead = head_.replace(b'skip="5"\n', b'skip="6"\nfilesizes="%d"\n' % len(gpay))
        f, o = un('gog_quest_1.0.sh', ghead + gpay + _zb.getvalue())
        arm('a GOG Linux .sh: the zip appended after the installer is unpacked into game/ and its program is first, not mojosetup',
            f['program'] == 'game/game/questgame.x86_64', json.dumps(f['candidates'])[:400])
        arm('unpack refuses a folder that is not empty (never writes over files)', _raises(lambda: unpack(put('again.tar', _tar_pack([('x', exe_, 0o755)])), o)))
        os.makedirs(os.path.join(d, 'folder', 'bin')); open(os.path.join(d, 'folder', 'bin', 'game'), 'wb').write(static)
        os.chmod(os.path.join(d, 'folder', 'bin', 'game'), 0o755)
        f = identify(os.path.join(d, 'folder'))
        arm('a folder: the ELF program inside is a candidate', f['kind'] == 'folder' and [c['path'] for c in f['candidates']] == ['bin/game'], json.dumps(f))

        # the system call table
        by = {n: (x, a, how, done) for n, x, a, how, done in SYSCALLS}
        xs = [x for _, x, _, _, _ in SYSCALLS]; as_ = [a for _, _, a, _, _ in SYSCALLS if a is not None]
        arm('every x86-64 number appears once and every arm64 number once', len(xs) == len(set(xs)) and len(as_) == len(set(as_)))
        known = {'read': (0, 63), 'write': (1, 64), 'close': (3, 57), 'mmap': (9, 222), 'brk': (12, 214), 'exit': (60, 93),
                 'exit_group': (231, 94), 'openat': (257, 56), 'futex': (202, 98), 'clock_gettime': (228, 113), 'arch_prctl': (158, None)}
        arm('the core numbers are Linux\'s (read 0/63, write 1/64, mmap 9/222, exit_group 231/94, openat 257/56, ...)',
            all(by[n][:2] == v for n, v in known.items()), str({n: by[n][:2] for n in known if by[n][:2] != known[n]}))
        arm('every core call a static program makes is implemented', all(by[n][3] for n in CORE), str([n for n in CORE if not by[n][3]]))
        csrc = open(os.path.join(H, 'linux', 'lx_sys.c')).read()
        import re
        cases = set(re.findall(r'case LX_([a-z0-9_]+):', csrc))
        done = {n for n, *_, dn in SYSCALLS if dn}
        arm('every call the table marks implemented has a case in linux/lx_sys.c, and no case is unmarked',
            cases == done, f'missing {sorted(done - cases)} unmarked {sorted(cases - done)}')
        hp = os.path.join(H, 'linux', 'lx_sysnr.h')
        arm('linux/lx_sysnr.h is the header this table makes (gen-header)', os.path.exists(hp) and open(hp).read() == gen_header())
        # a guard measured both ways: the case check must catch a case that is missing
        arm('the case check catches a missing case (negative control)', done != (cases - {'write'}))
        # ---------------------------------------------------------------- the i386 route (docs/LINUX.md 8b)
        b32, t32, d32 = _elf32(code=b'\x55\x89\xe5\x5d\xc3' + b'\x90' * 11 + b'\xc3', syms=[('main', 0, 5, 2), ('leaf', 16, 1, 2), ('table', 0, 0, 1)], entry=0)
        e32 = Elf(b32, 'e32')
        fs32 = [(n, v, sz, t) for n, v, sz, t, _, _ in e32.symbols('.symtab') if n]
        arm('an Elf32 symbol table reads back: each function\'s name, address, size and type (16-byte entries)',
            fs32 == [('main', t32, 5, 2), ('leaf', t32 + 16, 1, 2), ('table', t32, 0, 1)], fs32)
        im = ElfImage32(put('s32', b32))
        arm('a fixed-address i386 program stays where it was linked (no pointer in it moves); its entry and function symbols are seeds',
            im.bias == 0 and im.chunks[0][0] == 0x8048000 and {t32, t32 + 16} <= im.seeds and (t32, t32 + 5) in im.funcs and im.entry == t32,
            (hex(im.bias), sorted(map(hex, im.seeds))))
        pb, pt, pd_ = _elf32(etype=3, vaddr=0, code=b'\x90\xc3', data=struct.pack('<I', 0) + struct.pack('<I', 0), rels=[(4, R_386_RELATIVE, 0)], entry=0)
        pb = bytearray(pb); po = pd_ + 4; pb[po:po + 4] = struct.pack('<I', pt)     # the RELATIVE word: the link-time address of the code
        im = ElfImage32(put('p32', bytes(pb)))
        word = struct.unpack_from('<I', im.chunks[0][1], po)[0]
        arm('a static-pie i386 program goes to 0x56555000; its REL words stay as linked (its own start-up adds the load address) and each one + the bias is a seed',
            im.bias == I386_PIE_AT and word == pt and pt + I386_PIE_AT in im.seeds and im.entry == pt + I386_PIE_AT, (hex(im.bias), hex(word), sorted(map(hex, im.seeds))))
        rl = Module(put('p32b', bytes(pb)), bytes(pb)).rela()
        arm('an i386 module\'s relocations read as REL (8 bytes; type in the low byte, symbol above it), the addend left in place',
            rl == [(po, R_386_RELATIVE, 0, None)], rl)
        hb, _, _ = _elf32(vaddr=0xf8000000, code=b'\xc3')
        try: ElfImage32(put('high32', hb)); herr = ''
        except SystemExit as ex: herr = str(ex)
        arm('an i386 program linked above the window\'s ceiling is refused, by name (negative control)', 'outside the 32-bit window' in herr, herr)
        try: ElfImage32(put('x64', static)); xerr = ''
        except SystemExit as ex: xerr = str(ex)
        arm('an x86-64 file is never taken for an i386 one', 'not an i386 ELF' in xerr, xerr)
        # a glibc set, from files laid out as Debian's i386 packages lay them out (and an x86-64 libc beside them)
        root32 = os.path.join(d, 'root32'); kit32 = os.path.join(d, 'kit32')
        for r_, sub in ((root32, 'usr/bin'), (kit32, 'usr/lib/i386-linux-gnu'), (kit32, 'usr/lib64')): os.makedirs(os.path.join(r_, sub), exist_ok=True)
        pg, _, _ = _elf32(interp='/lib/ld-linux.so.2', needed=['libc.so.6'], code=b'\xc3')
        open(os.path.join(root32, 'usr/bin/game32'), 'wb').write(pg)
        open(os.path.join(kit32, 'usr/lib/i386-linux-gnu/libc.so.6'), 'wb').write(_elf32(etype=3, vaddr=0, soname='libc.so.6', needed=['ld-linux.so.2'], code=b'\xc3')[0])
        open(os.path.join(kit32, 'usr/lib/i386-linux-gnu/ld-linux.so.2'), 'wb').write(_elf32(etype=3, vaddr=0, soname='ld-linux.so.2', code=b'\xc3', entry=0)[0])
        open(os.path.join(kit32, 'usr/lib64/libc.so.6'), 'wb').write(so)
        try: Link32(os.path.join(root32, 'usr/bin/game32'), root32, work=os.path.join(d, 'w32')); lerr = ''
        except SystemExit as ex: lerr = str(ex)
        arm('an i386 program whose package lacks its libc stops and says the userland kit has it', 'libc.so.6 (for game32)' in lerr and 'userland kit' in lerr, lerr)
        L32 = Link32(os.path.join(root32, 'usr/bin/game32'), root32, kit32, work=os.path.join(d, 'w32'))
        pos = {m.name: m.lo + m.bias for m in L32.mods}
        arm('an i386 glibc set: the program at its own address, libc and ld.so in their kit slots, ld.so\'s entry first, the 64-bit libc beside them passed over',
            pos.get('game32') == 0x8048000 and pos.get('libc.so.6') == I386_KIT_AT + (1 << 20) and pos.get('ld-linux.so.2') == I386_KIT_AT
            and L32.start == pos['ld-linux.so.2'] + L32.ldso.e.entry and all(m.e.cls == 32 for m in L32.mods)
            and [m.name for m in L32.mods if L32.shipped(m)] == ['libc.so.6'], {k: hex(v) for k, v in pos.items()})
        sg, _, _ = _elf32(interp='/lib/ld-linux.so.2', needed=['libSDL2-2.0.so.0', 'libc.so.6'], code=b'\xc3')
        open(os.path.join(root32, 'usr/bin/sdl32'), 'wb').write(sg)
        try: Link32(os.path.join(root32, 'usr/bin/sdl32'), root32, kit32, work=os.path.join(d, 'w32')); serr = ''
        except SystemExit as ex: serr = str(ex)
        arm('an i386 program that needs a library only the Mac answers (SDL2) stops with the reason, not a missing file',
            'libSDL2-2.0.so.0' in serr and 'cannot hold the pointers' in serr, serr)
        # the i386 userland kit: pinned like the x86-64 one, in its own folder
        kd32 = os.path.join(d, 'kit-i386'); asked32 = []
        try: userland_kit(kd32, fetch=lambda u: asked32.append(u) or b'not a deb', pkgs=USERLAND32); k32err = ''
        except SystemExit as ex: k32err = str(ex)
        arm('an i386 userland kit download that is not the pinned file is refused; it asks for the i386 packages, kept apart from the x86-64 kit',
            'SHA-256 differs' in k32err and asked32 and asked32[0].endswith('_i386.deb') and KIT_DIR32 != KIT_DIR
            and all(f.endswith('_i386.deb') and len(h2) == 64 and len(h1) == 40 for f, _, h2, h1 in USERLAND32), k32err or asked32)
        # the i386 system call table, its header, and the layer's cases, held to each other both ways
        hp32 = os.path.join(H, 'linux', 'lx32_sysnr.h')
        arm('linux/lx32_sysnr.h is the header I386_SYSCALLS makes (gen-header32)', os.path.exists(hp32) and open(hp32).read() == gen_header32())
        nums = {n: k for n, k, _ in I386_SYSCALLS}
        arm('the i386 table holds i386 numbers, not x86-64 ones (write 4, mmap2 192, set_thread_area 243, exit_group 252, clock_gettime64 403)',
            (nums['write'], nums['mmap2'], nums['set_thread_area'], nums['exit_group'], nums['clock_gettime64']) == (4, 192, 243, 252, 403)
            and len(nums) == len(set(nums.values())), nums.get('write'))
        cases32 = set()
        for f_ in ('lx32_sys.c', 'lx32_sig.c'):
            cases32 |= set(re.findall(r'case LX32_(\w+):', open(os.path.join(H, 'linux', f_)).read()))
        done32 = {n for n, _, ok in I386_SYSCALLS if ok}
        arm('every i386 call the table marks answered has a case in lx32_sys.c or lx32_sig.c, and no case is unmarked',
            cases32 == done32, f'missing {sorted(done32 - cases32)} unmarked {sorted(cases32 - done32)}')
        arm('the i386 case check catches a missing case (negative control)', done32 != (cases32 - {'set_thread_area'}))
        cpu32 = open(os.path.join(H, 'linux', 'lx32_rt.c')).read()
        cpuid = cpu32[cpu32.index('void a64_cpuid'):cpu32.index('uint64_t a64_rdtsc')]
        arm('the i386 cpuid offers no RTM/HLE or PKU (leaf 7 is not answered), so glibc never picks xbegin or rdpkru',
            'leaf == 7' not in cpuid and 'leaf == 0) { a = 7' in cpuid and '1u << 11' not in cpuid, cpuid[:120])
        # the X11 layer's selections, clipboard and drag and drop (tests/linux/x11sel): always the real layer - run.sh
        # fetches Debian's pinned X11 headers when this Mac has none and compiles lx_x11.c with LX_X11_REQUIRE, so a
        # missing header is a FAIL here, never a layer compiled to nothing; hidden windows, a private pasteboard
        # its work folder is DAISY's cache, not the selftest's temporary one: preflight refuses a folder under /tmp, and
        # without TMPDIR (an ssh shell, launchd) Python's temporary folder is /tmp. The Python running this fetches the
        # headers too (the app's own, which has what elf2mac needs)
        if not os.path.exists(os.path.join(H, 'tests', 'linux', 'x11sel', 'run.sh')):
            print('UNKNOWN the X11 layer selftest: tests/linux/x11sel is not in this copy (DAISY.app\'s kit ships no tests)')
        xw = os.path.join(os.path.expanduser('~/Library/Caches/DAISY/selftest'), f'x11sel-{os.getpid()}')
        shutil.rmtree(xw, ignore_errors=True)
        has_x11sel = os.path.exists(os.path.join(H, 'tests', 'linux', 'x11sel', 'run.sh'))
        r = subprocess.run(['sh', os.path.join(H, 'tests', 'linux', 'x11sel', 'run.sh'), xw] if has_x11sel else ['true'], capture_output=True,
                           text=True, timeout=600, env=dict(os.environ, DAISY_PY=sys.executable))
        shutil.rmtree(xw, ignore_errors=True)
        if has_x11sel: arm('the X11 layer, built from its real code: clipboard kinds and INCR both ways with the Mac pasteboard, MULTIPLE, TIMESTAMP, '
            'PRIMARY kept apart, XDND in (motion, Status, Drop) and out; without headers its compile stops',
            r.returncode == 0 and 'x11sel: PASS' in r.stdout and sum(ln.startswith('ok') for ln in r.stdout.splitlines()) >= 29, [ln for ln in r.stdout.splitlines() if 'FAIL' in ln or 'preflight: NO' in ln] or r.stdout[-300:] + r.stderr[-300:])
        # the shared layer (linux/lx_common.c): its own C selftest, built and run here (a small host compile)
        cbin = os.path.join(d, 'lxc_selftest')
        r = subprocess.run(['clang', '-O1', '-DLXC_SELFTEST', os.path.join(H, 'linux', 'lx_common.c'), '-o', cbin], capture_output=True, text=True)
        if r.returncode: arm('linux/lx_common.c builds for its selftest', False, r.stderr[-400:])
        else:
            r = subprocess.run([cbin], capture_output=True, text=True, timeout=60, env=dict(os.environ, TMPDIR=d))
            bad = [ln for ln in r.stdout.splitlines() if ln.startswith('FAIL')]
            arm('linux/lx_common.c passes its own arms: futex WAKE_OP signs, termios both ways, sockaddr/sockopt/SCM_RIGHTS, exec targets, timers, timerfd',
                r.returncode == 0 and r.stdout.strip().endswith('PASS: 0 failed') and r.stdout.count('\nok') >= 30, bad or r.stdout[-300:])
        lsys = open(os.path.join(H, 'linux', 'lx_sys.c')).read(); l32 = open(os.path.join(H, 'linux', 'lx32_sys.c')).read()
        lsig = open(os.path.join(H, 'linux', 'lx_sig.c')).read(); l32s = open(os.path.join(H, 'linux', 'lx32_sig.c')).read()
        lart = open(os.path.join(H, 'linux', 'la_rt.c')).read()
        arm('every layer answers futex, the terminal ioctls, sockets, execve and timers through the shared code (no second copy left)',
            all(f in lsys and f in l32 for f in ('lxc_futex(', 'lxc_tty_ioctl(', 'lxc_bind(', 'lxc_execve(', 'lxc_timer_create(', 'lxc_timerfd_read('))
            and not any(f in t for f in ('os_sync_wait_on_address', 'tcgetattr') for t in (lsys, l32)),
            [f for f in ('os_sync_wait_on_address', 'tcgetattr') for t in (lsys, l32) if f in t])
        arm('i386 sockets: socketcall (102) and each direct call (359-373) reach the shared socket code',
            'case LX32_socketcall:' in l32 and all(f'case LX32_{n}:' in l32 for n in ('socket', 'bind', 'connect', 'accept4', 'sendmsg', 'recvmsg', 'shutdown')), '')
        arm('a vfork-style clone (CLONE_VM | CLONE_VFORK, glibc posix_spawn: system, popen) is a fork in every layer, never a thread',
            '(fl & CLONE_VFORK_) && !(fl & CLONE_THREAD_)' in lsig and '(flags & CL_VFORK) && !(flags & CL_THREAD)' in lart and '|| (fl & CLONE_VFORK_L))' in l32s, '')
        arm('rt_sigtimedwait is answered by every layer and a timer signal carries SI_TIMER with its value',
            'case LX_rt_sigtimedwait:' in lsig and 'case LX_rt_sigtimedwait:' in lart and 'case LX32_rt_sigtimedwait:' in l32s
            and all('lxc_set_post(timer_post)' in t for t in (lsig, lart, l32s)), '')
        # convert.sh: app/ in a checkout, Resources/ (beside kit/) inside DAISY.app
        cvp = next((p_ for p_ in (os.path.join(H, 'app', 'convert.sh'), os.path.join(os.path.dirname(H), 'convert.sh')) if os.path.isfile(p_)), None)
        if cvp:
            cv = open(cvp).read()
            arm('convert.sh hands an i386 Linux program (route lift-i386) to elf2mac like an x86-64 one',
                re.search(r'case "\$lroute" in\s+[^)]*lift-i386[^)]*\)', cv) is not None, 'no lift-i386 in the route case')
        else: print('UNKNOWN convert.sh\'s routes: no convert.sh in this copy')
        try:
            import capstone  # noqa: F401
            have_cs = True
        except ImportError:
            have_cs = False
        # every tool parses on the system Python (macOS's 3.9: build_app.sh and a build Mac without DAISY's own run them
        # there); a 3.12-only f-string once stopped DAISY.app's build. A planted one must be found (negative control)
        if os.path.exists('/usr/bin/python3'):
            chk = 'import sys\nfor p in sys.argv[1:]:\n    try: compile(open(p).read(), p, "exec")\n    except SyntaxError as e: print(f"{p}:{e.lineno}: {e.msg}")'
            files = sorted(glob.glob(os.path.join(H, 'tools', '*.py')) + glob.glob(os.path.join(H, 'pe2mac', '*.py')))
            r = subprocess.run(['/usr/bin/python3', '-c', chk] + files, capture_output=True, text=True)
            planted = os.path.join(d, 'nested.py'); open(planted, 'w').write('x = 1\ny = f"{ {"a": x}["a"] }"\n')
            r2 = subprocess.run(['/usr/bin/python3', '-c', chk, planted], capture_output=True, text=True)
            vr = subprocess.run(['/usr/bin/python3', '-V'], capture_output=True, text=True).stdout.strip()
            old = tuple(map(int, vr.split()[1].split('.')[:2])) < (3, 12) if vr else False
            arm(f'every tools/*.py and pe2mac/*.py ({len(files)}) parses on the system Python ({vr})'
                + (', and a planted 3.12-only f-string is caught there' if old else ''),
                not r.stdout.strip() and r.returncode == 0 and (not old or 'nested.py' in r2.stdout), (r.stdout or r.stderr)[-400:] or r2.stdout)
        else: print('UNKNOWN the system Python parse check: no /usr/bin/python3')
        if have_cs: hoisted_table_arm(arm)
        else: print('UNKNOWN  the hoisted jump-table arm: capstone is not installed in this Python')
        if not have_cs:
            print('UNKNOWN  the i386 lifter arms (jump tables, int 0x80, gs:): capstone is not installed in this Python')
        else:
            # PIC code as gcc writes it: call the pc thunk, add ebx (the GOT), a GOT-relative table, two cases
            code = (b'\xe8\x1d\x00\x00\x00'            # 00 call thunk (0x22)
                    b'\x81\xc3' + b'GGGG' +           # 05 add ebx, GOT - 0x05
                    b'\x8b\x84\x8b' + b'DDDD' +       # 0b mov eax, [ebx + ecx*4 + D]
                    b'\x01\xd8\xff\xe0' +            # 12 add eax, ebx; jmp eax
                    b'\xb8\x01\x00\x00\x00\xc3' +  # 16 case 0
                    b'\xb8\x02\x00\x00\x00\xc3' +  # 1c case 1
                    b'\x8b\x1c\x24\xc3' +            # 22 thunk: mov ebx, [esp]; ret
                    b'\xcd\x80\x65\xa1\x10\x00\x00\x00\x8c\xe8\xc3')   # 26 int 0x80; mov eax, gs:[0x10]; mov eax, gs; ret
            jb, jt, jd = _elf32(code=code + bytes(16), data=bytes(16), syms=[('f', 0, 0x22, 2), ('thunk', 0x22, 4, 2), ('g', 0x26, 11, 2)])
            got = jd; jb = bytearray(jb); to = jt - 0x8048000
            jb[to + 7:to + 11] = struct.pack('<I', (got - (jt + 5)) & 0xffffffff)
            jb[to + 14:to + 18] = struct.pack('<i', 0)                                # the table at the GOT itself
            do = jd - 0x8048000
            jb[do:do + 12] = struct.pack('<iii', jt + 0x16 - got, jt + 0x1c - got, jt + 0x26 - got)   # a third word past the table
            Disc32, Lifter32 = lift_classes32()
            rw = Disc32(ElfImage32(put('j32', bytes(jb)))); rw.discover()
            arm('Disc32 reads a GOT-relative jump table (the GOT taken from the code\'s pc thunk): both cases are entries, and the word '
                'after the table (code of another function) is not taken for a case',
                {jt + 0x16, jt + 0x1c} <= rw.cases and {jt + 0x16, jt + 0x1c} <= rw.entries and jt + 0x26 not in rw.cases, sorted(map(hex, rw.cases)))
            lf = Lifter32(rw); ld_ = os.path.join(d, 'lift32'); lf.emit('lxt', ld_)
            txt = ''.join(open(os.path.join(ld_, f_)).read() for f_ in os.listdir(ld_) if f_.endswith('.c'))
            arm('Lifter32: int 0x80 calls the i386 layer, gs: reads through the thread pointer, reading %gs gives the selector, and the address after int 0x80 starts a block',
                'lx32_int80(c, ' in txt and 'c->fsbase' in txt and 'LX32_GS_SEL' in txt and f'lxt_B{jt + 0x28:08x}' in txt and not lf.unimpl,
                (dict(lf.unimpl), 'lx32_int80' in txt, 'c->fsbase' in txt))
            # MMX (glibc's i386 string functions) and a computed goto (vfprintf: a label kept in a stack slot)
            mcode = (b'\x0f\xfc\xc1'                 # 00 paddb mm0, mm1
                     b'\x0f\x68\x03'                 # 03 punpckhbw mm0, [ebx]
                     b'\x0f\x6b\xc1'                 # 06 packssdw mm0, mm1
                     b'\x0f\xd7\xc0'                 # 09 pmovmskb eax, mm0
                     b'\x0f\x7f\x03'                 # 0c movq [ebx], mm0
                     b'\x0f\x6e\xc8'                 # 0f movd mm1, eax
                     b'\x0f\x77'                      # 12 emms
                     b'\x8b\x04\x24\xff\xe0'        # 14 mov eax, [esp]; jmp eax (no table explains it)
                     b'\x40\x40\xc3')                # 19 inc eax; inc eax; ret
            mb_, mt, _ = _elf32(code=mcode, syms=[('m', 0, len(mcode), 2)])
            rw = Disc32(ElfImage32(put('m32', mb_))); rw.discover()
            lf = Lifter32(rw); ld_ = os.path.join(d, 'lift32m'); lf.emit('lxm', ld_)
            txt = ''.join(open(os.path.join(ld_, f_)).read() for f_ in os.listdir(ld_) if f_.endswith('.c'))
            arm('Lifter32 lifts MMX (paddb, punpckhbw from memory, packssdw, pmovmskb, movq/movd, emms) onto c->mm[], nothing left unlifted',
                not lf.unimpl and 'c->mm[0] = mx0_.q[1]' in txt and 'mx0_.q[1] = mx1_.q[0]' in txt
                and re.search(r'ST64o?\(M, [^;]*c->mm\[0\]', txt) is not None,   # (an ordered store, ST64o, under the default TSO order)
                (dict(lf.unimpl), 'c->mm[0] = mx0_.q[1]' in txt, 'mx0_.q[1] = mx1_.q[0]' in txt, re.findall(r'ST64o?\(M, [^;]*;', txt)[:2]))
            arm('a jmp through a register no table explains makes every instruction of its function a block start (computed goto)',
                rw.stats['computed'] == 1 and {mt + 0x19, mt + 0x1a} <= rw.entries, (rw.stats, sorted(map(hex, rw.entries))))
            # safepoints (the 32-bit Windows route turns them on; Linux keeps them off): a one-block loop and a backward
            # jump to another block poll c->poll, a forward branch does not
            lcode = (b'\x31\xc0' b'\x40' b'\x83\xf8\x0a' b'\x75\xfa'        # 0 xor eax; 2 inc eax; cmp eax, 10; jne 2 (a one-block loop)
                     b'\x41' b'\x83\xf9\x05' b'\x74\x03'                 # 8 inc ecx; cmp ecx, 5; je 11 (forward)
                     b'\x4a' b'\xeb\xf7' b'\xc3')                          # e dec edx; jmp 8 (backward); 11 ret
            lb_, lt_, _ = _elf32(code=lcode, syms=[('lp', 0, len(lcode), 2)])
            sp_txt = {}
            for on in (False, True):
                rw = Disc32(ElfImage32(put(f'sp32{on}', lb_))); rw.discover()
                lf = Lifter32(rw); lf.safepoints = on; ld_ = os.path.join(d, f'lift32sp{on}'); lf.emit('lxs', ld_)
                sp_txt[on] = ''.join(open(os.path.join(ld_, f_)).read() for f_ in os.listdir(ld_) if f_.endswith('.c'))
            arm('safepoints on: the one-block loop and the backward jump each poll and park (2), with the registers stored first; '
                'off (Linux): none', sp_txt[True].count('a64_safepoint(c)') == 2 and sp_txt[False].count('a64_safepoint') == 0
                and re.search(r'c->poll[^;]*\) \{ c->r\[0\] = eax;', sp_txt[True]) is not None,
                (sp_txt[True].count('a64_safepoint(c)'), sp_txt[False].count('a64_safepoint')))
        # the image adapter on a real layout: a fixed-address and a position-independent program
        e = Elf(static, 'static')
        arm('ElfImage-style facts: entry and loads read back', e.entry == 0x1000 and e.phdrs[0]['type'] == PT_LOAD)
        # the groups that read tests/ (prebuilt probes, test sources): DAISY.app's kit ships no tests/, so there they
        # are UNKNOWN by name, never a crash of the whole selftest
        have_tests = os.path.isdir(os.path.join(H, 'tests'))
        def with_tests(fn, *a):
            if have_tests: fn(*a)
            else: print(f'UNKNOWN {fn.__name__}: tests/ is not in this copy (DAISY.app\'s kit ships no tests)')
        host_ = 'arm64' if os.uname().machine == 'arm64' else 'x86_64'
        with_tests(a64_arms, arm, d)
        with_tests(arm32_arms, arm, d)
        with_tests(glift_arms, arm, d)
        with_tests(glift_bridge_arms, arm, d, host_)
        with_tests(glift_mips_arms, arm, d, host_)
        with_tests(glift_reach_arms, arm, d)
        stub_arms(arm, d)
        gtk_arms(arm, d)
        with_tests(glift_mipsel_arms, arm, d, host_)
        with_tests(mmx_layout_arm, arm, d)
        with_tests(mmx_lifted_arm, arm, d)
        with_tests(x86_bridge_arms, arm, d)
        with_tests(flatpak_arms, arm, d)
        absent_arms(arm, d)
        hostile_package_arms(arm, d)
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print(f'{"PASS" if not fails else "FAIL"}: {len(fails)} failed')
    return 1 if fails else 0


def main():
    a = sys.argv[1:]
    if not a or a[0] in ('-h', '--help'): print(__doc__); return 0
    if a[0] == '--selftest': return selftest()
    if a[0] == 'gen-header':
        open(os.path.join(H, 'linux', 'lx_sysnr.h'), 'w').write(gen_header()); print('wrote linux/lx_sysnr.h')
        sys.path.insert(0, os.path.join(H, 'tools', 'glift')); import ppc64 as _pp
        open(os.path.join(H, 'linux', 'pp_vec_ops.h'), 'w').write(_pp.ops_header()); print('wrote linux/pp_vec_ops.h'); return 0
    if a[0] == 'gen-header32':
        open(os.path.join(H, 'linux', 'lx32_sysnr.h'), 'w').write(gen_header32()); print('wrote linux/lx32_sysnr.h'); return 0
    if a[0] == 'gen-header-arm':
        open(os.path.join(H, 'linux', 'lr32_sysnr.h'), 'w').write(gen_header_arm()); print('wrote linux/lr32_sysnr.h'); return 0
    if a[0] == 'gen-header-mips':
        open(os.path.join(H, 'linux', 'lm32_sysnr.h'), 'w').write(gen_header_mips()); print('wrote linux/lm32_sysnr.h'); return 0
    if a[0] == 'unpack' and len(a) == 3:
        print(json.dumps(unpack(a[1], a[2], deps=True))); return 0
    if a[0] == 'debfetch' and len(a) >= 4:   # debfetch <amd64|arm64> <out> [--deb] <package> ...
        keep = '--deb' in a; names = [x for x in a[3:] if x != '--deb']
        for x in deb_fetch_named(a[1], a[2], names, keep): print(x)
        return 0
    if a[0] == 'rank' and len(a) >= 2:
        print(json.dumps(rank(a[1], a[2] if len(a) > 2 else ''))); return 0
    if a[0] == 'identify' and len(a) == 2:
        print(json.dumps(identify(a[1]))); return 0
    if a[0] == 'plugscan' and len(a) >= 2:
        for p in plugscan(a[1]): print(p)
        return 0
    if a[0] == 'plugslot' and len(a) >= 4:
        plugslot(a[1], a[2], a[3]); return 0
    if a[0] == 'build' and len(a) >= 3:
        opt = lambda k, dflt=None: a[a.index(k) + 1] if k in a else dflt
        build(a[1], a[2], opt('--name'), opt('--arch', 'arm64'), opt('--root'), opt('--kit'),
              [n for n in (opt('--dlopen') or '').split(',') if n], '--no-cache' not in a); return 0
    print(__doc__); return 2


if __name__ == '__main__':
    sys.exit(main())
