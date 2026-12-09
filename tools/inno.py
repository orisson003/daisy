#!/usr/bin/env python3
"""inno.py <setup.exe> <folder>: unpack an Inno Setup installer (5.2.5 to 6.7) the user owns. Every file is checked against the installer's
own SHA-1/SHA-256. Password-encrypted installers are refused."""
import bz2, hashlib, lzma, os, struct, sys, zlib
def die(s): sys.exit('Inno Setup: ' + s)
def raw_lzma(d, two, size=None):
    if two:
        p = d[0]; dic = 0xffffffff if p == 40 else (2 | (p & 1)) << (p // 2 + 11); f = [{'id': lzma.FILTER_LZMA2, 'dict_size': max(dic, 4096)}]; d = d[1:]
    else:
        b, dic = struct.unpack_from('<BI', d); f = [{'id': lzma.FILTER_LZMA1, 'dict_size': max(dic, 4096), 'lc': b % 9, 'lp': b // 9 % 5, 'pb': b // 45}]; d = d[5:]
    o = lzma.LZMADecompressor(lzma.FORMAT_RAW, filters=f); r = o.decompress(d, -1 if size is None else size); return r
def block(b, o, big=False):
    """one header block: checksum, stored size (64-bit from 6.7), compressed flag, then 4096-byte pieces each with a checksum"""
    crc, n, c = struct.unpack_from('<IQB' if big else '<IIB', b, o); hl = 13 if big else 9
    if zlib.crc32(b[o + 4:o + hl]) != crc: die('header checksum')
    o += hl; e = o + n; d = bytearray()
    while o < e:
        k = min(4096, e - o - 4); p = b[o + 4:o + 4 + k]
        if zlib.crc32(p) != struct.unpack_from('<I', b, o)[0]: die('header piece checksum')
        d += p; o += 4 + k
    return (raw_lzma(bytes(d), False) if c else bytes(d)), e
def unx86(d, new, flip=None):
    """undo the call-address rewriting installers apply to programs so that they pack better. Three forms: the
    oldest (no 64 KB blocks), blocks without the high-byte flip (5.2.x, TrackMania Nations Forever), blocks with it"""
    if flip is None: flip = new
    d = bytearray(d); i = 0; n = len(d)
    while i + 5 <= n:
        if d[i] not in (0xe8, 0xe9): i += 1; continue
        if new and (i & 0xffff) > 0xfffb: i += 1; continue
        if d[i + 4] in (0, 0xff):
            a = (i + 5) & 0xffffff; v = d[i + 1] | d[i + 2] << 8 | d[i + 3] << 16; r = (v - a) & 0xffffff; d[i + 1:i + 4] = bytes((r & 255, r >> 8 & 255, r >> 16))
            if flip and r & 0x800000: d[i + 4] ^= 0xff
        i += 5
    return bytes(d)
def main(src, out):
    b = open(src, 'rb').read(); m = b.find(b'rDlPtS\xcd\xe6\xd7\x7b\x0b\x2a')
    if m < 0: die('no loader table (an older or different installer)')
    rev = struct.unpack_from('<I', b, m + 12)[0]
    if rev == 1: total, xo, xu, xc, ho, do = struct.unpack_from('<6I', b, m + 16)
    elif rev == 2: total, xo, xu, xc, ho, do = struct.unpack_from('<qqIiqq', b, m + 16)   # 6.5 and later: 64-bit offsets
    else: die(f'loader table revision {rev} is not known')
    vs = b[ho:ho + 64].rstrip(b'\0').decode('latin-1'); import re
    v = re.match(r'Inno Setup Setup Data \((\d+)\.(\d+)\.(\d+)', vs)
    if not v: die('header not found: ' + vs[:40])
    ver = tuple(map(int, v.groups())); uni = '(u)' in vs or ver >= (6, 3, 0)
    if not (5, 2, 0) <= ver < (6, 8, 0): die('version %d.%d.%d is not handled' % ver)
    o = ho + 64; big = ver >= (6, 7, 0)
    if ver >= (6, 5, 0):   # 6.5 and later: an encryption record first (checksum, use, salt, rounds, nonce, password test)
        if zlib.crc32(b[o + 4:o + 53]) != struct.unpack_from('<I', b, o)[0]: die('encryption record checksum')
        if b[o + 4]: die('this installer is encrypted with a password')
        o += 53
    h1, o = block(b, o, big); h2, _ = block(b, o, big); enc = 'utf-16le' if uni else 'cp1252'; w = 2 if uni else 1
    sha = 32 if ver >= (6, 4, 0) else 20 if ver >= (5, 3, 9) else 16; flagn = 2 if ver >= (5, 2, 5) else 1   # file checksums: MD5 before 5.3.9
    best = None   # the number of flag bytes depends on the version: the size that divides the table and gives sane entries
    for tail in (flagn, flagn + 1, 1):
        so = 8 if ver >= (6, 5, 0) else 4; fo = 32 + so   # 6.5 and later: the chunk start is a 64-bit offset
        z = 4 + 4 + so + 8 + 8 + 8 + sha + 8 + 8 + tail
        if len(h2) % z == 0 and len(h2):
            ls = [struct.unpack_from('<IIqQQQ' if so == 8 else '<IIIQQQ', h2, i) + (h2[i + fo:i + fo + sha], int.from_bytes(h2[i + fo + sha + 16:i + z], 'little')) for i in range(0, len(h2), z)]
            if all(a[0] <= a[1] < 4096 and a[4] < 1 << 42 for a in ls): best = ls; break
    if not best: die('file table not understood')
    def st(o):
        n = struct.unpack_from('<I', h1, o)[0]
        if n % w or n > 4000 or o + 4 + n > len(h1): raise ValueError
        return h1[o + 4:o + 4 + n].decode(enc), o + 4 + n
    want = {}; pos = 0; pat = '{'.encode(enc)
    while (pos := h1.find(pat, pos)) >= 0:
        q = pos; pos += 1
        try:
            dst, e = st(q - 4)
            if not re.match(r'^\{(app|tmp|commonappdata|userappdata|userdocs|commondocs|localappdata|code:[^}]*|cf|pf|sys|win|autopf)[^}]*\}\\.', dst) or any(ord(c) < 32 for c in dst): continue
            if '{cm:' in dst: continue   # a Start-menu shortcut's caption ({group}\{cm:ShowLicense}), never a file
            for _ in range(13 if ver >= (6, 5, 0) else 8 if ver >= (5, 2, 5) else 7): _s, e = st(e)   # before 5.2.5 no strong assembly name
            if ver >= (6, 5, 0): e += 4 + struct.unpack_from('<I', h1, e)[0] + 33   # 6.5 verification: allowed keys (ANSI), SHA-256, kind
            loc = struct.unpack_from('<I', h1, e + 20)[0]
            # a real file entry goes on with attributes, an external size and a permissions index; a string that only
            # looks like a destination ({autopf}\Greenshot is the default folder, {group}\... an icon) is followed by
            # text there, and the location it seemed to name belonged to a real file (Greenshot lost a DLL to it)
            attrs, ext, perm = struct.unpack_from('<IQh', h1, e + 24)
            if attrs >= 0x10000 or ext >= 1 << 40 or not -1 <= perm < 4096: continue
        except (ValueError, struct.error, UnicodeDecodeError): continue
        if loc < len(best) and dst not in want.setdefault(loc, []): want[loc].append(dst)   # one copy per entry: entries may share data
    if not want: die('no files found in the header')
    sl = {}; base = os.path.splitext(src)[0]
    def part(i):
        if i not in sl:
            if do: sl[i] = (b, do)
            else:
                n = os.path.basename(base); c = [f for f in os.listdir(os.path.dirname(src) or '.') if f.lower() == f'{n}-{i + 1}.bin'.lower()]
                if not c: die(f'part {n}-{i + 1}.bin is missing')
                sl[i] = (open(os.path.join(os.path.dirname(src), c[0]), 'rb').read(), 0)
        return sl[i]
    ck = {}; root = os.path.realpath(out); done = bad = 0
    for loc, dsts in sorted(want.items(), key=lambda x: (best[x[0]][0], best[x[0]][2], best[x[0]][3])):
        dst = dsts[0]
        fs, ls, co, fo, fz, cz, dig, fl = best[loc]
        if (fs, co) not in ck:
            p, z = part(fs); d = p[z + co:]; need = cz + 4
            for i in range(fs + 1, ls + 1): d = d[:need]; d += part(i)[0][12:] if len(d) < need else b''
            d = d[:need]
            if d[:4] != b'zlb\x1a': die('file data not where the table says')
            d = d[4:]; r = None
            for f in (lambda: raw_lzma(d, True), lambda: raw_lzma(d, False), lambda: zlib.decompress(d), lambda: bz2.decompress(d), lambda: d):
                try: r = f()
                except Exception: continue
                if r and len(r) >= fo + fz:
                    x = r[fo:fo + fz]
                    if ok(x, dig) or ok(unx86(x, True), dig) or ok(unx86(x, True, False), dig) or ok(unx86(x, False), dig): break
                r = None
            if r is None: die(f'file data is encrypted or packed in an unknown way ({dst}: slice {fs}-{ls}, chunk at {co}, {cz} packed, {fz} at {fo})')
            ck.clear(); ck[(fs, co)] = r
        x = ck[(fs, co)][fo:fo + fz]
        if not ok(x, dig): x = next((y for y in (unx86(x, True), unx86(x, True, False), unx86(x, False)) if ok(y, dig)), None)
        if x is None: bad += 1; print('checksum differs:', dst); continue
        for dst in dsts:
            rel = re.sub(r'^\{([a-z]+)[^}]*\}', lambda k: '' if k[1] in ('app', 'code') else '_' + k[1], dst).replace('\\', '/').lstrip('/'); t = os.path.realpath(os.path.join(root, rel))
            if not t.startswith(root + os.sep): die('a file name leaves the folder: ' + dst)
            os.makedirs(os.path.dirname(t), exist_ok=True); open(t, 'wb').write(x); done += 1
    print(f'{done} files, {bad} bad'); return 1 if bad or not done else 0
def ok(x, dig): return {32: hashlib.sha256, 20: hashlib.sha1, 16: hashlib.md5}[len(dig)](x).digest() == dig
if __name__ == '__main__': sys.exit(main(sys.argv[1], sys.argv[2]))
