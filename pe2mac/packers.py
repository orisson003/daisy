#!/usr/bin/env python3
"""packers.py <exe or dll>... | --selftest: names the packer or protector of a Windows program, from its bytes only.

A packed program keeps its real code compressed (or encrypted) and expands it in memory when it starts. DAISY never
runs a program to read it, so a packed program is either unpacked statically before the rewrite or stopped here with
the packer's name, never rewritten as the packer's stub (that gave "section is writable and executable" deep in the
rewrite, with no name).

Three answers:
  unpack     UPX: UPX's own unpacker (upx -d) restores the original file in a clone of the game folder (convert.sh).
  packer     a compressor DAISY cannot unpack statically yet (MPRESS, ASPack, PECompact, ...): stopped with its name.
             Each has an undocumented, version-specific stub and stream layout; a static decoder for one is added only
             with real samples to prove it on, never guessed.
  protector  copy protection or DRM (Themida, VMProtect, SteamStub, ...): stopped with its name. DAISY never removes
             or works around protection.

Signatures are section names (what each tool writes) and, for tools whose sections are often renamed, the first bytes
of the entry point. A writable and executable code section with high entropy and no known signature is reported as
an unknown packer.
"""
import math, os, re, struct, sys, collections

# section name (lowercase) -> (name, kind)
SECTIONS = {
    'upx0': ('UPX', 'unpack'), 'upx1': ('UPX', 'unpack'), 'upx2': ('UPX', 'unpack'), '.upx0': ('UPX', 'unpack'), '.upx1': ('UPX', 'unpack'),
    '.mpress1': ('MPRESS', 'packer'), '.mpress2': ('MPRESS', 'packer'),
    '.aspack': ('ASPack', 'packer'),
    'pec2': ('PECompact', 'packer'), 'pec2to': ('PECompact', 'packer'), 'pec2mo': ('PECompact', 'packer'), 'pecompact2': ('PECompact', 'packer'),
    '.petite': ('Petite', 'packer'), 'petite': ('Petite', 'packer'),
    '.nsp0': ('NsPack', 'packer'), '.nsp1': ('NsPack', 'packer'), '.nsp2': ('NsPack', 'packer'), 'nsp0': ('NsPack', 'packer'), 'nsp1': ('NsPack', 'packer'),
    'mew': ('MEW', 'packer'), '.upack': ('Upack', 'packer'), 'kkrunchy': ('kkrunchy', 'packer'), '.rlpack': ('RLPack', 'packer'),
    '.wwp32': ('WWPack32', 'packer'), '.pklstb': ('PKLITE32', 'packer'), '.yp': ("yoda's Crypter", 'packer'),
    '.themida': ('Themida', 'protector'), '.winlice': ('WinLicense', 'protector'),
    '.vmp0': ('VMProtect', 'protector'), '.vmp1': ('VMProtect', 'protector'), '.vmp2': ('VMProtect', 'protector'),
    '.enigma1': ('Enigma Protector', 'protector'), '.enigma2': ('Enigma Protector', 'protector'),
    '.bind': ('SteamStub', 'protector'), '.arch': ('Denuvo', 'protector'),
    '.securom': ('SecuROM', 'protector'), '.dsstext': ('SecuROM', 'protector'),
    'stxt774': ('SafeDisc', 'protector'), 'stxt371': ('SafeDisc', 'protector'),
    '.vlizer': ('Code Virtualizer', 'protector'),
    '.be0': ('BattlEye launcher', 'protector'), '.be1': ('BattlEye launcher', 'protector'),
}
# (name, kind, offset from the entry point, regex over the entry bytes): for stubs whose sections are often renamed
ENTRY = [
    ('UPX', 'unpack', re.compile(rb'\A\x60\xbe....\x8d\xbe', re.S)),                                    # pushad; mov esi; lea edi
    ('UPX', 'unpack', re.compile(rb'\A\x53\x56\x57\x55\x48\x8d\x35....\x48\x8d\xbe', re.S)),             # x64 stub
    ('MPRESS', 'packer', re.compile(rb'\A\x60\xe8\x00\x00\x00\x00\x58\x05..\x00\x00\x8b\x30\x03\xf0\x2b\xc0\x8b\xfe\x66\xad\xc1\xe0\x0c', re.S)),
    ('ASPack', 'packer', re.compile(rb'\A\x60\xe8\x03\x00\x00\x00\xe9\xeb\x04\x5d\x45\x55\xc3\xe8\x01', re.S)),
    ('PECompact', 'packer', re.compile(rb'\A.{0,48}PECompact2\x00', re.S)),
    ('FSG', 'packer', re.compile(rb'\A\x87\x25....\x61\x94\x55\xa4\xb6\x80\xff\x13', re.S)),
]

MESSAGE = {
    'unpack': '{f} is packed with {n}; it is unpacked with UPX\'s own unpacker (upx -d) before the rewrite',
    'packer': ('{f} is packed with {n}: its code is compressed and only expands when it runs. DAISY reads programs '
               'without running them and cannot unpack {n} yet (UPX it can). An unpacked copy of the program converts.'),
    'protector': ('{f} is protected with {n} (copy protection). DAISY never removes or works around copy protection, '
                  'so this program cannot be converted.'),
    'unknown': ('{f} looks packed by a tool DAISY does not know ({why}): its code is compressed or encrypted and only '
                'expands when it runs. An unpacked copy of the program converts.'),
    'unreadable': '{f}: {why}; DAISY cannot tell whether it is packed',
}


def entropy(d):
    n = len(d)
    return -sum(c / n * math.log2(c / n) for c in collections.Counter(d).values()) if n else 0.0


def parse(b):
    """(sections [(name, va, vsize, rawsize, rawptr, chars)], entry rva) of a PE image, or a string saying why not"""
    if len(b) < 0x40 or b[:2] != b'MZ': return 'not a Windows program'
    pe = struct.unpack_from('<I', b, 0x3c)[0]
    if pe + 24 > len(b) or b[pe:pe + 4] != b'PE\0\0': return 'no PE header (cut short?)'
    n, osz = struct.unpack_from('<H', b, pe + 6)[0], struct.unpack_from('<H', b, pe + 20)[0]
    o = pe + 24
    if o + 20 > len(b) or o + osz + 40 * n > len(b): return 'its headers run past the end of the file (cut short?)'
    entry = struct.unpack_from('<I', b, o + 16)[0]
    secs = []
    for i in range(n):
        q = o + osz + 40 * i; vs, va, rs, rp = struct.unpack_from('<IIII', b, q + 8)
        secs.append((b[q:q + 8].rstrip(b'\0').decode('latin-1'), va, vs, rs, rp, struct.unpack_from('<I', b, q + 36)[0]))
    return secs, entry


def entry_bytes(b, secs, entry, k=96):
    for nm, va, vs, rs, rp, ch in secs:
        if va <= entry < va + max(vs, rs) and entry - va < rs: return b[rp + entry - va: rp + min(rs, entry - va + k)]
    return b''


def identify(path, data=None):
    """[(kind, name, why)]: kind is unpack, packer, protector, unknown or unreadable; [] = no packer seen"""
    try: b = data if data is not None else open(path, 'rb').read()
    except OSError as e: return [('unreadable', '', f'cannot read it ({e.strerror})')]
    p = parse(b)
    if isinstance(p, str): return [] if p == 'not a Windows program' else [('unreadable', '', p)]
    secs, entry = p; found = {}
    for nm, *_ in secs:
        hit = SECTIONS.get(nm.lower())
        if hit: found.setdefault(hit, f'section {nm}')
    eb = entry_bytes(b, secs, entry)
    for n, k, rx in ENTRY:
        if rx.search(eb): found.setdefault((n, k), 'its entry code')
    # UPX's header magic sits in the first page; upx -d reads it, whatever the sections are called
    if not found and b'UPX!' in b[:4096]: found[('UPX', 'unpack')] = 'UPX! header'
    if not found:
        # no name: a writable + executable section holding the entry point, or one with near-random contents
        for nm, va, vs, rs, rp, ch in secs:
            wx = ch & 0x80000000 and ch & 0x20000020
            holds_entry = va <= entry < va + max(vs, rs)
            e = entropy(b[rp:rp + rs]) if rs > 4096 else 0.0
            if wx and holds_entry and e > 7.2:
                found[('unknown packer', 'unknown')] = f'section {nm} is writable and executable, holds the entry point, entropy {e:.2f} of 8'
                break
    # a protector wins over a packer: protected programs often carry a packer's sections too
    order = {'protector': 0, 'packer': 1, 'unknown': 2, 'unpack': 3}
    return [(k, n, why) for (n, k), why in sorted(found.items(), key=lambda kv: order[kv[0][1]])]


def stop_message(path, label=None, data=None):
    """the message that stops a conversion for this file, or None when nothing blocks it (no packer, or UPX)"""
    f = label or os.path.basename(path)
    for kind, name, why in identify(path, data):
        if kind != 'unpack': return MESSAGE[kind].format(f=f, n=name, why=why)
    return None


def selftest():
    bad = []
    def arm(name, ok, got=''):
        print(('ok    ' if ok else 'FAIL  ') + name + ('' if ok else f'   [{got}]'))
        if not ok: bad.append(name)
    def pe(sections, entry_code=b'\xc3', entry_sec=0, is64=False):
        """a minimal PE: sections [(name, chars, body)]; the entry point at the start of section entry_sec"""
        osz = 240 if is64 else 224; hdr = 0x200; va0 = 0x1000
        out = bytearray(hdr); out[:2] = b'MZ'; struct.pack_into('<I', out, 0x3c, 0x80)
        out[0x80:0x84] = b'PE\0\0'; struct.pack_into('<HH', out, 0x84, 0x8664 if is64 else 0x14c, len(sections))
        struct.pack_into('<H', out, 0x94, osz); struct.pack_into('<H', out, 0x98, 0x20b if is64 else 0x10b)
        raw, va, bodies = hdr, va0, []
        for i, (nm, ch, body) in enumerate(sections):
            if i == entry_sec: body = entry_code + body[len(entry_code):]; struct.pack_into('<I', out, 0x98 + 16, va)
            q = 0x98 + osz + 40 * i; out[q:q + 8] = nm.encode().ljust(8, b'\0')[:8]
            struct.pack_into('<IIII', out, q + 8, max(len(body), 1), va, len(body), raw)
            struct.pack_into('<I', out, q + 36, ch); raw += len(body); va += (len(body) + 0xfff) & ~0xfff; bodies.append(body)
        for body in bodies: out += body
        return bytes(out)
    CODE, DATA, WX = 0x60000020, 0xC0000040, 0xE0000020
    rnd = bytes((i * 2654435761 >> 13) & 0xff for i in range(0x4000))   # near-random bytes (entropy ~8)
    plain = bytes(range(64)) * 64
    def kinds(b): return [(k, n) for k, n, _ in identify('x.exe', b)]
    arm('a UPX program is named UPX and sent to upx -d, not stopped',
        kinds(pe([('UPX0', WX, b'\0' * 512), ('UPX1', WX, rnd)])) == [('unpack', 'UPX')] and stop_message('x.exe', None, pe([('UPX0', WX, b'\0' * 512)])) is None,
        kinds(pe([('UPX0', WX, b'\0' * 512), ('UPX1', WX, rnd)])))
    arm('MPRESS sections stop the conversion with the name MPRESS',
        kinds(pe([('.MPRESS1', WX, rnd), ('.MPRESS2', WX, plain)], entry_sec=1)) == [('packer', 'MPRESS')], kinds(pe([('.MPRESS1', WX, rnd)])))
    asp = b'\x60\xe8\x03\x00\x00\x00\xe9\xeb\x04\x5d\x45\x55\xc3\xe8\x01'
    arm('ASPack is named by its entry code even when its sections are renamed',
        kinds(pe([('.text', WX, rnd), ('.zz', WX, plain)], asp, entry_sec=1)) == [('packer', 'ASPack')], kinds(pe([('.text', WX, rnd), ('.zz', WX, plain)], asp, 1)))
    pec = b'\xb8\x00\x10\x40\x00\x50\x64\xff\x35\x00\x00\x00\x00\x64\x89\x25\x00\x00\x00\x00\x33\xc0\x89\x08\x50\x45\x43\x6f\x6d\x70\x61\x63\x74\x32\x00'
    arm('PECompact is named by the name its loader carries', kinds(pe([('.text', WX, plain)], pec)) == [('packer', 'PECompact')], kinds(pe([('.text', WX, plain)], pec)))
    arm('Themida is stopped as copy protection, never as something to unpack',
        kinds(pe([('.text', CODE, plain), ('.themida', WX, rnd)])) == [('protector', 'Themida')], kinds(pe([('.text', CODE, plain), ('.themida', WX, rnd)])))
    arm('SteamStub (.bind) is protection, and wins over a packer seen in the same file',
        kinds(pe([('UPX0', WX, rnd), ('.bind', WX, plain)]))[0] == ('protector', 'SteamStub'), kinds(pe([('UPX0', WX, rnd), ('.bind', WX, plain)])))
    m = stop_message('Game.exe', None, pe([('.vmp0', WX, rnd)]))
    arm('the stop message names the program and the protector, and says protection is never removed',
        m is not None and 'Game.exe' in m and 'VMProtect' in m and 'never removes' in m, m)
    arm('an ordinary program (code, writable data) is not called packed',
        kinds(pe([('.text', CODE, plain), ('.data', DATA, rnd)])) == [], kinds(pe([('.text', CODE, plain), ('.data', DATA, rnd)])))
    arm('plain assembler output with a writable+executable section of ordinary code is not called packed',
        kinds(pe([('.text', WX, plain)])) == [], kinds(pe([('.text', WX, plain)])))
    arm('an unnamed stub: writable+executable entry section with near-random bytes reads as an unknown packer',
        kinds(pe([('.text', WX, rnd)])) == [('unknown', 'unknown packer')], kinds(pe([('.text', WX, rnd)])))
    full = pe([('.text', CODE, plain)])
    arm('a file cut short inside its headers reads UNKNOWN (unreadable), never clean',
        [k for k, *_ in identify('x', full[:0x150])] == ['unreadable'] and stop_message('x.exe', None, full[:0x150]) is not None, identify('x', full[:0x150]))
    arm('a file that is not a Windows program is not reported', identify('x', b'\x7fELF' + b'\0' * 200) == [], identify('x', b'\x7fELF' + b'\0' * 200))
    arm('a 64-bit UPX stub is found by its entry code',
        kinds(pe([('.a', WX, b'\0' * 512), ('.b', WX, plain)], b'\x53\x56\x57\x55\x48\x8d\x35\x00\x10\x00\x00\x48\x8d\xbe', 1, True)) == [('unpack', 'UPX')], '')
    print('packers selftest: ' + ('all passed' if not bad else f'FAILED {len(bad)}')); return 1 if bad else 0


if __name__ == '__main__':
    a = sys.argv[1:]
    if a[:1] == ['--selftest']: sys.exit(selftest())
    if not a: sys.exit(__doc__)
    for x in a:
        r = identify(x)
        print(f'{x}: ' + ('; '.join(f'{k} {n} ({w})' for k, n, w in r) if r else 'no packer seen'))
