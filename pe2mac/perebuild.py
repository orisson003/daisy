#!/usr/bin/env python3
"""perebuild.py --selftest | <exe>: a Windows program rebuilt from what a static unpacker recovers, the step every
unpacker in DAISY shares (docs/SECURITY.md: DAISY never runs a packed program; a compression-only packer is decoded
from its format, then the program is written back as the PE its author built).

What an unpacker gives (Unpacked): the image base and whether it is PE32+, the entry point, the sections as they are in
memory (name, RVA, contents, characteristics), the imports (each DLL's names or ordinals and the RVA of the IAT slot
the code calls through), the base relocations (RVAs), and the data directories it kept (resources, exceptions, TLS,
load configuration). rebuild() writes a PE from that: the sections with their memory contents (file-aligned, trailing
zeros left to the virtual size), a new .idata with the import descriptors, lookup tables and names, the IAT slots where
the code expects them (filled with the hint/name RVAs, as a linker leaves them), a new .reloc, and headers computed
from the sections. read() parses a PE into the same Unpacked (the tests: a program built here, read as if unpacked,
written back, read again and by llvm-readobj).
"""
import struct
import sys

IMAGE_SCN_CNT_CODE, IMAGE_SCN_INITIALIZED, IMAGE_SCN_UNINITIALIZED = 0x20, 0x40, 0x80
IMAGE_SCN_EXEC, IMAGE_SCN_READ, IMAGE_SCN_WRITE = 0x20000000, 0x40000000, 0x80000000
DIR_IMPORT, DIR_RESOURCE, DIR_EXCEPTION, DIR_BASERELOC, DIR_TLS, DIR_LOADCONFIG, DIR_IAT = 1, 2, 3, 5, 9, 10, 12
FALIGN, SALIGN = 0x200, 0x1000


class Bad(Exception):
    pass


class Unpacked:
    def __init__(self, base, is64, entry, sections, imports, relocs, dirs=None, subsystem=3, dll=False, machine=None):
        self.base, self.is64, self.entry = base, is64, entry
        self.sections = sections            # [(name, rva, bytes of its memory (virtual size long), characteristics)]
        self.imports = imports              # [(dll, [(name or int ordinal, iat slot RVA)])]
        self.relocs = sorted(set(relocs))   # RVAs of absolute addresses
        self.dirs = dict(dirs or {})        # {directory index: (rva, size)} kept as they are (resources, TLS, ...)
        self.subsystem, self.dll = subsystem, dll
        self.machine = machine or (0x8664 if is64 else 0x14c)


al = lambda v, a: (v + a - 1) // a * a


def read(b):
    """a PE file -> Unpacked (its sections loaded as in memory)"""
    if b[:2] != b'MZ': raise Bad('not an MZ file')
    pe = struct.unpack_from('<I', b, 0x3c)[0]
    if b[pe:pe + 4] != b'PE\0\0': raise Bad('no PE header')
    machine, nsec, _, _, _, osz, ch = struct.unpack_from('<HHIIIHH', b, pe + 4)
    o = pe + 24; magic = struct.unpack_from('<H', b, o)[0]
    is64 = magic == 0x20b
    if magic not in (0x10b, 0x20b): raise Bad(f'optional header magic {magic:#x}')
    entry = struct.unpack_from('<I', b, o + 16)[0]
    base = struct.unpack_from('<Q', b, o + 24)[0] if is64 else struct.unpack_from('<I', b, o + 28)[0]
    subsystem = struct.unpack_from('<H', b, o + 68)[0]
    nd_off = o + (108 if is64 else 92); nd = struct.unpack_from('<I', b, nd_off)[0]
    dirs = {k: struct.unpack_from('<II', b, nd_off + 4 + 8 * k) for k in range(min(nd, 16))}
    sh = o + osz; secs = []
    for k in range(nsec):
        name, vsz, va, rsz, rp = struct.unpack_from('<8sIIII', b, sh + 40 * k)
        chs = struct.unpack_from('<I', b, sh + 40 * k + 36)[0]
        raw = b[rp:rp + min(rsz, max(vsz, 1) if vsz else rsz)] if rp else b''
        mem = (raw + bytes(max(vsz, len(raw)) - len(raw)))[:max(vsz, len(raw))]
        secs.append((name.rstrip(b'\0').decode('latin-1'), va, mem, chs))

    def at(rva, n):
        for nm, va, mem, _ in secs:
            if va <= rva and rva + n <= va + len(mem): return mem[rva - va:rva - va + n]
        raise Bad(f'RVA {rva:#x} is in no section')

    def cstr(rva):
        out = bytearray()
        while True:
            c = at(rva + len(out), 1)[0]
            if not c: return out.decode('latin-1')
            out.append(c)
    imports = []
    ir, isz = dirs.get(DIR_IMPORT, (0, 0))
    if ir:
        k = 0
        while True:
            ilt, _, _, nm, iat = struct.unpack('<IIIII', at(ir + 20 * k, 20))
            if not (ilt or nm or iat): break
            w = 8 if is64 else 4; flag = 1 << (63 if is64 else 31); ents = []
            src = ilt or iat; j = 0
            while True:
                v = struct.unpack('<Q' if is64 else '<I', at(src + w * j, w))[0]
                if not v: break
                ents.append((v & 0xffff if v & flag else cstr((v & 0x7fffffff) + 2), iat + w * j)); j += 1
            imports.append((cstr(nm), ents)); k += 1
    relocs = []
    rr, rsz = dirs.get(DIR_BASERELOC, (0, 0)); p = rr
    while rr and p < rr + rsz:
        page, bs = struct.unpack('<II', at(p, 8))
        if bs < 8: break
        for j in range((bs - 8) // 2):
            e = struct.unpack('<H', at(p + 8 + 2 * j, 2))[0]
            if e >> 12 in (3, 10): relocs.append(page + (e & 0xfff))
        p += bs
    keep = {k: v for k, v in dirs.items() if v[0] and k not in (DIR_IMPORT, DIR_BASERELOC, DIR_IAT)}
    secs = [s for s in secs if s[0] not in ('.idata', '.reloc') or not any(s[1] <= dirs.get(d, (0, 0))[0] < s[1] + len(s[2]) for d in (DIR_IMPORT, DIR_BASERELOC))]
    return Unpacked(base, is64, entry, secs, imports, relocs, keep, subsystem, bool(ch & 0x2000), machine)


def rebuild(u):
    """Unpacked -> the bytes of a PE"""
    w = 8 if u.is64 else 4; flag = 1 << (63 if u.is64 else 31)
    secs = sorted(u.sections, key=lambda s: s[1])
    top = al(max(va + len(mem) for _, va, mem, _ in secs), SALIGN)
    # .idata: descriptors, then per DLL its lookup table, then hint/name entries and DLL names
    idata_rva = top
    nd = len(u.imports)
    desc = bytearray(20 * (nd + 1)); lookups = bytearray(); names = bytearray()
    lk_off = len(desc)
    lk_pos = []
    for dll, ents in u.imports:
        lk_pos.append(lk_off + len(lookups)); lookups += bytes(w * (len(ents) + 1))
    names_off = lk_off + len(lookups)
    iat_vals = {}
    for k, (dll, ents) in enumerate(u.imports):
        for j, (nm, slot) in enumerate(ents):
            if isinstance(nm, int): v = flag | nm
            else:
                if len(names) % 2: names.append(0)
                v = idata_rva + names_off + len(names); names += b'\0\0' + nm.encode() + b'\0'
            struct.pack_into('<Q' if u.is64 else '<I', lookups, lk_pos[k] - lk_off + w * j, v)
            iat_vals[slot] = v
        if len(names) % 2: names.append(0)
        dn = idata_rva + names_off + len(names); names += dll.encode() + b'\0'
        first = ents[0][1] if ents else 0
        struct.pack_into('<IIIII', desc, 20 * k, idata_rva + lk_pos[k], 0, 0, dn, first)
    idata = bytes(desc + lookups + names)
    # .reloc: one block per 4 KB page
    reloc_rva = al(idata_rva + len(idata), SALIGN)
    rb = bytearray(); pages = {}
    for r in u.relocs: pages.setdefault(r & ~0xfff, []).append(r & 0xfff)
    for pg in sorted(pages):
        es = [((10 if u.is64 else 3) << 12) | o for o in sorted(pages[pg])]
        if len(es) % 2: es.append(0)
        rb += struct.pack('<II', pg, 8 + 2 * len(es)) + struct.pack(f'<{len(es)}H', *es)
    relocs = bytes(rb)
    # the IAT slots written into the sections that hold them
    out_secs = []
    for name, va, mem, ch in secs:
        m = bytearray(mem)
        for slot, v in iat_vals.items():
            if va <= slot < va + len(m): struct.pack_into('<Q' if u.is64 else '<I', m, slot - va, v)
        for dll, ents in u.imports:                       # the slot after each DLL's last is its terminating zero
            if ents and va <= ents[-1][1] + w < va + len(m) and ents[-1][1] + w not in iat_vals:
                m[ents[-1][1] + w - va:ents[-1][1] + 2 * w - va] = bytes(w)
        out_secs.append((name, va, bytes(m), ch))
    rd = IMAGE_SCN_INITIALIZED | IMAGE_SCN_READ
    if idata: out_secs.append(('.idata', idata_rva, idata, rd | IMAGE_SCN_WRITE))
    if relocs: out_secs.append(('.reloc', reloc_rva, relocs, rd | 0x02000000))   # discardable
    n = len(out_secs)
    opt = 240 if u.is64 else 224
    hdr_size = al(0x40 + 4 + 20 + opt + 40 * n, FALIGN)
    image = al(max(va + len(mem) for _, va, mem, _ in out_secs), SALIGN)
    f = bytearray(hdr_size)
    f[0:2] = b'MZ'; struct.pack_into('<I', f, 0x3c, 0x40)
    f[0x40:0x44] = b'PE\0\0'
    chars = 0x0002 | (0x0020 if u.is64 else 0x0100) | (0x2000 if u.dll else 0)
    struct.pack_into('<HHIIIHH', f, 0x44, u.machine, n, 0, 0, 0, opt, chars)
    o = 0x58
    code = [s for s in out_secs if s[3] & IMAGE_SCN_CNT_CODE]
    size_code = sum(al(len(s[2]), FALIGN) for s in code)
    size_init = sum(al(len(s[2]), FALIGN) for s in out_secs if s[3] & IMAGE_SCN_INITIALIZED)
    base_code = code[0][1] if code else 0
    struct.pack_into('<HBBIIIII', f, o, 0x20b if u.is64 else 0x10b, 14, 0, size_code, size_init, 0, u.entry, base_code)
    if u.is64: struct.pack_into('<Q', f, o + 24, u.base)
    else:
        data = next((s[1] for s in out_secs if not s[3] & IMAGE_SCN_CNT_CODE), 0)
        struct.pack_into('<II', f, o + 24, data, u.base)
    struct.pack_into('<IIHHHHHHIIII', f, o + 32, SALIGN, FALIGN, 6, 0, 0, 0, 6, 0, 0, image, hdr_size, 0)
    dllch = 0x0100 | (0x0040 if u.relocs else 0) | (0x0020 if u.is64 and u.relocs else 0)   # NX, dynamic base, high entropy
    struct.pack_into('<HH', f, o + 68, u.subsystem, dllch)
    if u.is64: struct.pack_into('<QQQQII', f, o + 72, 0x100000, 0x1000, 0x100000, 0x1000, 0, 16)
    else: struct.pack_into('<IIIIII', f, o + 72, 0x100000, 0x1000, 0x100000, 0x1000, 0, 16)
    dd = o + (112 if u.is64 else 96)
    dirs = dict(u.dirs)
    if idata: dirs[DIR_IMPORT] = (idata_rva, 20 * (nd + 1))
    if relocs: dirs[DIR_BASERELOC] = (reloc_rva, len(relocs))
    slots = [s for _, es in u.imports for _, s in es]
    if slots: dirs[DIR_IAT] = (min(slots), max(slots) + 2 * w - min(slots))
    for k, (r, s) in dirs.items(): struct.pack_into('<II', f, dd + 8 * k, r, s)
    sh = o + opt; fo = hdr_size; body = bytearray()
    for k, (name, va, mem, ch) in enumerate(out_secs):
        raw = mem.rstrip(b'\0') if not ch & IMAGE_SCN_UNINITIALIZED else b''
        rsz = al(len(raw), FALIGN) if raw else 0
        struct.pack_into('<8sIIIIIIHHI', f, sh + 40 * k, name.encode()[:8], len(mem), va, rsz, fo if rsz else 0, 0, 0, 0, 0, ch)
        body += raw + bytes(rsz - len(raw)); fo += rsz
    return bytes(f + body)


def compare(a, b):
    """what differs between two Unpacked (the IAT slots' contents excepted: a rebuilt .idata places the names elsewhere)"""
    out = []
    if (a.base, a.is64, a.entry) != (b.base, b.is64, b.entry): out.append(f'header {(a.base, a.is64, a.entry)} != {(b.base, b.is64, b.entry)}')
    if a.imports != b.imports: out.append(f'imports {a.imports} != {b.imports}')
    if a.relocs != b.relocs: out.append(f'relocations {len(a.relocs)} != {len(b.relocs)}')
    slots = {s for _, es in a.imports for _, s in es}
    w = 8 if a.is64 else 4
    sa = {s[0]: s for s in a.sections}
    for name, va, mem, ch in b.sections:
        if name not in sa: continue
        m0 = bytearray(sa[name][2]); m1 = bytearray(mem)
        for s in slots:
            for m in (m0, m1):
                if va <= s < va + len(m): m[s - va:s - va + w] = bytes(w)
        if (sa[name][1], bytes(m0), sa[name][3]) != (va, bytes(m1), ch): out.append(f'section {name} differs')
    return out


def selftest():
    import os, subprocess, tempfile
    here = os.path.dirname(os.path.abspath(__file__))
    pre = os.path.join(os.path.dirname(here), 'tests', 'pe-packers', 'prebuilt')
    fails = []

    def arm(name, ok, got=''):
        print(('ok    ' if ok else 'FAIL  ') + name + ('' if ok else f'   [{got}]'))
        if not ok: fails.append(name)
    ro = next((p for p in ('/opt/homebrew/opt/llvm/bin/llvm-readobj', '/usr/local/opt/llvm/bin/llvm-readobj') if os.path.exists(p)), None)
    for bits in (32, 64):
        b = open(os.path.join(pre, f'target{bits}.exe'), 'rb').read()
        u = read(b)
        # as an unpacker leaves it: the IAT holds the addresses the loader would have resolved, not name RVAs
        for k, (dll, ents) in enumerate(u.imports):
            for j, (nm, slot) in enumerate(ents):
                for i, (sn, va, mem, ch) in enumerate(u.sections):
                    if va <= slot < va + len(mem):
                        m = bytearray(mem); struct.pack_into('<Q' if u.is64 else '<I', m, slot - va, 0x7ff00000 + 16 * j + k)
                        u.sections[i] = (sn, va, bytes(m), ch)
        out = rebuild(u)
        r = read(out)
        diff = compare(u, r)
        arm(f'PE{bits}: the target read as an unpacker would leave it (resolved IAT) and rebuilt reads back the same: entry, '
            f'{len(u.imports[0][1])} imports by name at their IAT slots, {len(u.relocs)} relocations, every section byte', not diff, diff)
        orig = read(b)
        arm(f'PE{bits}: and the same as the file the linker wrote (sections, imports, relocations, entry)', not compare(orig, r), compare(orig, r))
        if ro:
            with tempfile.NamedTemporaryFile(suffix='.exe', delete=False) as t: t.write(out)
            rr = subprocess.run([ro, '--coff-imports', '--coff-basereloc', '--file-headers', t.name], capture_output=True, text=True)
            os.unlink(t.name)
            syms = sorted(x.split()[1] for x in rr.stdout.splitlines() if x.strip().startswith('Symbol:'))
            arm(f'PE{bits}: llvm-readobj reads the rebuilt file without error: kernel32 imports and the relocations',
                rr.returncode == 0 and not rr.stderr and syms == sorted(nm for nm, _ in orig.imports[0][1])
                and rr.stdout.count('Type: DIR64') + rr.stdout.count('Type: HIGHLOW') == len(orig.relocs), (rr.returncode, rr.stderr[-200:], syms))
        bad = Unpacked(u.base, u.is64, u.entry, u.sections, u.imports, u.relocs[1:], u.dirs, u.subsystem, u.dll, u.machine)
        arm(f'PE{bits}: negative control: a relocation the unpacker missed is found by the comparison', bool(compare(orig, read(rebuild(bad)))), '')
    if not ro: print('UNKNOWN llvm-readobj not found: the rebuilt files were checked by this parser only')
    print(f'perebuild selftest: {"all passed" if not fails else f"{len(fails)} failed"}')
    return 1 if fails else 0


if __name__ == '__main__':
    if sys.argv[1:] == ['--selftest']: sys.exit(selftest())
    u = read(open(sys.argv[1], 'rb').read())
    print(f'PE{"32+" if u.is64 else "32"} base {u.base:#x} entry {u.entry:#x}; {len(u.sections)} sections; '
          f'{sum(len(e) for _, e in u.imports)} imports from {len(u.imports)} DLLs; {len(u.relocs)} relocations')
