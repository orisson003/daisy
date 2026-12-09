#!/usr/bin/env python3
"""clrmeta: what a .NET assembly needs from outside, read from its ECMA-335 metadata with no .NET installed.

  clrmeta.py <assembly>...           one line per native import: <assembly> TAB <module> TAB <entry point>
  clrmeta.py --refs <assembly>...    the assemblies each one references (name, version)

DAISY uses it to link each Windows function a program imports straight to DAISY's own (daisynet.py), and to tell
WinForms, WPF, XNA and Unity programs apart (intake.py).
"""
import struct, sys

# rows of every table that comes before ImplMap (0x1c) and AssemblyRef (0x23), as column kinds:
# 2/4 = fixed bytes, 's' string, 'g' guid, 'b' blob, ('t', n) index into table n, ('c', tag bits, tables) coded index
HDC = ('c', 2, (0x02, 0x01, 0x1b))                  # TypeDefOrRef
HC = ('c', 2, (0x04, 0x08, 0x17))                    # HasConstant
# HasCustomAttribute: the 22 tables ECMA-335 II.24.2.6 names (not table ids 0-21: that list held CustomAttribute
# itself, so 2,048 attributes made the column 4 bytes wide and every table after it was misread)
HCA = ('c', 5, (0x06, 0x04, 0x01, 0x02, 0x08, 0x09, 0x0a, 0x00, 0x0e, 0x17, 0x14, 0x11, 0x1a, 0x1b, 0x20, 0x23, 0x26, 0x27, 0x28, 0x2a, 0x2c, 0x2b))
HFM = ('c', 1, (0x04, 0x08))                         # HasFieldMarshal
HDS = ('c', 2, (0x02, 0x06, 0x20))                   # HasDeclSecurity
MRP = ('c', 3, (0x02, 0x01, 0x1a, 0x06, 0x1b))       # MemberRefParent
HS = ('c', 1, (0x14, 0x17))                          # HasSemantics
MDO = ('c', 1, (0x06, 0x0a))                         # MethodDefOrRef
MF = ('c', 1, (0x04, 0x06))                          # MemberForwarded
IMPL = ('c', 2, (0x26, 0x23, 0x27))                  # Implementation
CAT = ('c', 3, (0x06, 0x0a))                         # CustomAttributeType (5 kinds, 3 bits)
RS = ('c', 2, (0x00, 0x1a, 0x23, 0x01))              # ResolutionScope
TOMD = ('c', 1, (0x02, 0x06))                        # TypeOrMethodDef
SCHEMA = {
    0x00: [2, 's', 'g', 'g', 'g'], 0x01: [RS, 's', 's'], 0x02: [4, 's', 's', HDC, ('t', 0x04), ('t', 0x06)],
    0x03: [('t', 0x04)], 0x04: [2, 's', 'b'], 0x05: [('t', 0x06)], 0x06: [4, 2, 2, 's', 'b', ('t', 0x08)],
    0x07: [('t', 0x08)], 0x08: [2, 2, 's'], 0x09: [('t', 0x02), HDC], 0x0a: [MRP, 's', 'b'], 0x0b: [2, HC, 'b'],
    0x0c: [HCA, CAT, 'b'], 0x0d: [HFM, 'b'], 0x0e: [2, HDS, 'b'], 0x0f: [2, 4, ('t', 0x02)], 0x10: [4, ('t', 0x04)],
    0x11: ['b'], 0x12: [('t', 0x02), ('t', 0x14)], 0x13: [('t', 0x14)], 0x14: [2, 's', HDC], 0x15: [('t', 0x02), ('t', 0x17)],
    0x16: [('t', 0x17)], 0x17: [2, 's', 'b'], 0x18: [2, ('t', 0x06), HS], 0x19: [('t', 0x02), MDO, MDO], 0x1a: ['s'],
    0x1b: ['b'], 0x1c: [2, MF, 's', ('t', 0x1a)], 0x1d: [4, ('t', 0x04)], 0x1e: [4, 4], 0x1f: [4], 0x20: [4, 2, 2, 2, 2, 4, 'b', 's', 's'],
    0x21: [4], 0x22: [4, 4, 4], 0x23: [2, 2, 2, 2, 4, 'b', 's', 's', 'b'], 0x24: [4, ('t', 0x23)], 0x25: [4, 4, 4, ('t', 0x23)],
    0x26: [4, 's', 'b'], 0x27: [4, 4, 's', 's', IMPL], 0x28: [4, 4, 's', IMPL], 0x29: [('t', 0x02), ('t', 0x02)],
    0x2a: [2, 2, TOMD, 's'], 0x2b: [MDO, 'b'], 0x2c: [('t', 0x2a), HDC],
}


class _Stop(Exception):
    pass


class Meta:
    def __init__(self, path):
        d = open(path, 'rb').read(); self.d = d
        pe = struct.unpack_from('<I', d, 0x3c)[0]; o = pe + 24
        dd = o + (112 if struct.unpack_from('<H', d, o)[0] == 0x20b else 96)
        n = struct.unpack_from('<H', d, pe + 6)[0]; so = o + struct.unpack_from('<H', d, pe + 20)[0]
        self.secs = [struct.unpack_from('<IIII', d, so + 40 * i + 8) for i in range(n)]
        cli = self.off(struct.unpack_from('<I', d, dd + 14 * 8)[0])
        if cli is None: raise ValueError(f'{path}: not a .NET assembly')
        root = self.off(struct.unpack_from('<I', d, cli + 8)[0])
        vl = struct.unpack_from('<I', d, root + 12)[0]; p = root + 16 + vl   # then flags (2), stream count (2)
        st = {}; cnt = struct.unpack_from('<H', d, p + 2)[0]; p += 4
        for _ in range(cnt):
            so_, sz = struct.unpack_from('<II', d, p); p += 8; e = d.index(b'\0', p); nm = d[p:e].decode()
            p = (e + 4) & ~3; st[nm] = (root + so_, sz)
        self.strs = st['#Strings'][0]; self.blobs = st['#Blob'][0] if '#Blob' in st else 0; t = st.get('#~') or st['#-']; t = t[0]
        hs = d[t + 6]; self.wstr, self.wguid, self.wblob = (4 if hs & 1 else 2), (4 if hs & 2 else 2), (4 if hs & 4 else 2)
        valid = struct.unpack_from('<Q', d, t + 8)[0]; p = t + 24; self.rows = {}
        for i in range(64):
            if valid >> i & 1: self.rows[i] = struct.unpack_from('<I', d, p)[0]; p += 4
        if hs & 0x40: p += 4   # HeapSizes "extra data": four more bytes before the tables
        self.tab = {}
        for i in range(64):
            if i not in self.rows: continue
            if i not in SCHEMA:
                if i > 0x2c: break
                raise ValueError(f'{path}: metadata table {i:#x} has no layout here')
            cols = [self.width(c) for c in SCHEMA[i]]; self.tab[i] = (p, cols, sum(cols)); p += sum(cols) * self.rows[i]

    def off(self, rva):
        return next((rva - va + ro for vs, va, rs, ro in self.secs if va <= rva < va + max(vs, rs)), None)

    def width(self, c):
        if c in (2, 4): return c
        if c == 's': return self.wstr
        if c == 'g': return self.wguid
        if c == 'b': return self.wblob
        if c[0] == 't': return 2 if self.rows.get(c[1], 0) < 0x10000 else 4
        bits, tabs = c[1], c[2]
        return 2 if max(self.rows.get(x, 0) for x in tabs) < (1 << (16 - bits)) else 4

    def row(self, t, i):   # 1-based
        p, cols, size = self.tab[t]; p += (i - 1) * size; out = []
        for w in cols: out.append(struct.unpack_from('<H' if w == 2 else '<I', self.d, p)[0]); p += w
        return out

    def s(self, i):
        e = self.d.index(b'\0', self.strs + i); return self.d[self.strs + i:e].decode('utf-8', 'replace')

    def blob(self, i):   # a blob: compressed length, then the bytes
        p = self.blobs + i; b = self.d[p]
        if b & 0x80 == 0: n, p = b, p + 1
        elif b & 0xc0 == 0x80: n, p = (b & 0x3f) << 8 | self.d[p + 1], p + 2
        else: n, p = (b & 0x1f) << 24 | self.d[p + 1] << 16 | self.d[p + 2] << 8 | self.d[p + 3], p + 4
        return self.d[p:p + n]

    def typename(self, t, i):   # 'Ns.Outer/Inner' for a TypeDef (t 0) or TypeRef (t 1) row
        if t == 0:
            if not hasattr(self, '_enc'):
                self._enc = {}
                for k in range(1, self.rows.get(0x29, 0) + 1): n, e = self.row(0x29, k); self._enc[n] = e
            r = self.row(0x02, i); nm = self.s(r[1]); ns = self.s(r[2])
            return self.typename(0, self._enc[i]) + '/' + nm if i in self._enc else (ns + '.' if ns else '') + nm
        r = self.row(0x01, i); nm = self.s(r[1]); ns = self.s(r[2])
        scope, tag = r[0] >> 2, r[0] & 3
        if tag == 3 and scope: return self.typename(1, scope) + '/' + nm   # nested TypeRef
        return (ns + '.' if ns else '') + nm

    def interfaces(self):   # names of this assembly's interface types
        return {self.typename(0, i) for i in range(1, self.rows.get(0x02, 0) + 1) if self.row(0x02, i)[0] & 0x20}

    def body(self, mi):   # a method's IL bytes (empty for abstract, extern and runtime methods)
        rva = self.row(0x06, mi)[0]; o = self.off(rva) if rva else None
        if o is None: return b''
        h = self.d[o]
        if h & 3 == 2: return self.d[o + 1:o + 1 + (h >> 2)]
        n = struct.unpack_from('<I', self.d, o + 4)[0]; return self.d[o + 12:o + 12 + n]

    def callers(self, rows, names=()):
        """methods of this assembly whose IL calls (call 0x28, callvirt 0x6f) a MethodDef row in rows, or a method of
        another assembly named in names as (declaring type, method name) through a MemberRef: (declaring type,
        method name, IL size). A byte match on opcode + token, so a false hit is possible."""
        toks = {struct.pack('<I', 0x06000000 | r) for r in rows}; nt = self.rows.get(0x02, 0)
        want = set(names)
        if want:
            for k in range(1, self.rows.get(0x0a, 0) + 1):
                par, nm, _ = self.row(0x0a, k); tag, i = par & 7, par >> 3
                if tag == 1 and (self.typename(1, i), self.s(nm)) in want: toks.add(struct.pack('<I', 0x0a000000 | k))
        starts = [self.row(0x02, i)[5] for i in range(1, nt + 1)]; out = []
        for mi in range(1, self.rows.get(0x06, 0) + 1):
            b = self.body(mi)
            if not b: continue
            if any((b'\x28' + t) in b or (b'\x6f' + t) in b for t in toks):
                t = max((j for j in range(nt) if starts[j] <= mi), default=0) + 1
                out.append((self.typename(0, t), self.s(self.row(0x06, mi)[3]), len(b), self.signature(mi)))
        return out

    PRIM = {0x01: 'System.Void', 0x02: 'System.Boolean', 0x03: 'System.Char', 0x04: 'System.SByte', 0x05: 'System.Byte',
            0x06: 'System.Int16', 0x07: 'System.UInt16', 0x08: 'System.Int32', 0x09: 'System.UInt32', 0x0a: 'System.Int64',
            0x0b: 'System.UInt64', 0x0c: 'System.Single', 0x0d: 'System.Double', 0x0e: 'System.String', 0x16: 'System.TypedReference',
            0x18: 'System.IntPtr', 0x19: 'System.UIntPtr', 0x1c: 'System.Object'}

    def signature(self, mi):
        """a method's signature as ILLink writes it ('System.Void Name(System.Int32,Ns.Type/Nested&)'), None when it
        holds something not written here (generics, function pointers, modifiers)"""
        b = self.blob(self.row(0x06, mi)[4]); p = [0]
        def u():
            x = b[p[0]]
            if x & 0x80 == 0: p[0] += 1; return x
            if x & 0xc0 == 0x80: v = (x & 0x3f) << 8 | b[p[0] + 1]; p[0] += 2; return v
            v = (x & 0x1f) << 24 | b[p[0] + 1] << 16 | b[p[0] + 2] << 8 | b[p[0] + 3]; p[0] += 4; return v
        def ty():
            e = u()
            if e in self.PRIM: return self.PRIM[e]
            if e == 0x0f: return ty() + '*'
            if e == 0x10: return ty() + '&'
            if e == 0x1d: return ty() + '[]'
            if e in (0x11, 0x12):
                v = u(); t, i = v & 3, v >> 2
                if t not in (0, 1): raise _Stop()
                return self.typename(t, i)
            raise _Stop()
        try:
            cc = u()
            if cc & 0x10: return None
            n = u(); ret = ty(); ps = [ty() for _ in range(n)]
        except (_Stop, IndexError): return None
        return f"{ret} {self.s(self.row(0x06, mi)[3])}({','.join(ps)})"

    def pinvoke_types(self):
        """each P/Invoke: (declaring type, method name, the class types its signature passes or returns, 'object'
        for System.Object). A class type is what a compiler without built-in COM may not be able to marshal."""
        nt = self.rows.get(0x02, 0); starts = [self.row(0x02, i)[5] for i in range(1, nt + 1)]
        out = []
        for k in range(1, self.rows.get(0x1c, 0) + 1):
            flags, fwd, name, scope = self.row(0x1c, k)
            if fwd & 1 == 0: continue   # a field, not a method
            mi = fwd >> 1; m = self.row(0x06, mi); t = max((j for j in range(nt) if starts[j] <= mi), default=0) + 1
            sig = self.blob(m[4]); classes = []
            try: self._sig_classes(sig, classes)
            except _Stop: pass                      # a function pointer: marshals as a plain pointer
            except IndexError: classes.append('?')
            out.append((self.typename(0, t), self.s(m[3]), classes, mi))
        return out

    def _sig_classes(self, b, out):
        p = [0]
        def u():   # a compressed unsigned integer
            x = b[p[0]]
            if x & 0x80 == 0: p[0] += 1; return x
            if x & 0xc0 == 0x80: v = (x & 0x3f) << 8 | b[p[0] + 1]; p[0] += 2; return v
            v = (x & 0x1f) << 24 | b[p[0] + 1] << 16 | b[p[0] + 2] << 8 | b[p[0] + 3]; p[0] += 4; return v
        def tok():
            v = u(); return (v & 3, v >> 2)
        def ty():
            e = u()
            if e in (0x0f, 0x10, 0x1d, 0x45): return ty()          # pointer, byref, array, pinned: the element type
            if e == 0x11: tok(); return                             # value type
            if e == 0x12:                                           # class
                t, i = tok(); out.append(self.typename(t, i) if t in (0, 1) else '?'); return
            if e == 0x1c: out.append('object'); return
            if e in (0x13, 0x1e): u(); return
            if e == 0x14: ty(); r = u(); [u() for _ in range(u())]; [u() for _ in range(u())]; return
            if e == 0x15: u(); tok(); [ty() for _ in range(u())]; return
            if e in (0x1f, 0x20): tok(); ty(); return
            if e == 0x1b: raise _Stop()   # a function pointer; what follows is not walked
        cc = u()
        if cc & 0x10: u()
        n = u(); ty()
        for _ in range(n): ty()

    def imports(self):
        out = []
        for i in range(1, self.rows.get(0x1c, 0) + 1):
            flags, fwd, name, scope = self.row(0x1c, i)
            out.append((self.s(self.row(0x1a, scope)[0]), self.s(name)))
        return out

    def imports_full(self):   # (module, name, ImplMap flags): NoMangle 1, CharSet bits 6 (Ansi 2, Unicode 4, Auto 6)
        return [(self.s(self.row(0x1a, sc)[0]), self.s(nm), fl) for fl, _, nm, sc in (self.row(0x1c, i) for i in range(1, self.rows.get(0x1c, 0) + 1))]

    def refs(self):
        return [(self.s(r[6]), f'{r[0]}.{r[1]}.{r[2]}.{r[3]}') for r in (self.row(0x23, i) for i in range(1, self.rows.get(0x23, 0) + 1))]


    # what this assembly defines and forwards, and what it uses from others: the API gap a program has against the
    # framework it is compiled with (daisynet's gap report)
    def name(self):
        return self.s(self.row(0x20, 1)[7]) if self.rows.get(0x20) else ''

    def _scope(self, i):   # the assembly a TypeRef resolves through; a nested TypeRef follows its outer type
        r = self.row(0x01, i)
        while r[0] & 3 == 3 and r[0] >> 2: r = self.row(0x01, r[0] >> 2)
        return self.s(self.row(0x23, r[0] >> 2)[6]) if r[0] & 3 == 2 and r[0] >> 2 else None

    def typerefs(self):   # [(assembly, 'Ns.Type'), ...]
        return [(a, self.typename(1, i)) for i in range(1, self.rows.get(0x01, 0) + 1) for a in [self._scope(i)] if a]

    def types(self):   # {'Ns.Type': TypeDef row}
        if not hasattr(self, '_types'): self._types = {self.typename(0, i): i for i in range(1, self.rows.get(0x02, 0) + 1)}
        return self._types

    def forwards(self):   # {'Ns.Type': assembly} for types this assembly forwards elsewhere
        out = {}
        for i in range(1, self.rows.get(0x27, 0) + 1):
            r = self.row(0x27, i)
            if r[4] & 3 == 1: out[(self.s(r[3]) + '.' if self.s(r[3]) else '') + self.s(r[2])] = self.s(self.row(0x23, r[4] >> 2)[6])
        return out

    def members(self, ti):   # names of the methods and fields TypeDef ti declares
        n2 = self.rows[0x02]; r = self.row(0x02, ti); nx = self.row(0x02, ti + 1) if ti < n2 else None
        fe = nx[4] if nx else self.rows.get(0x04, 0) + 1; me = nx[5] if nx else self.rows.get(0x06, 0) + 1
        return {self.s(self.row(0x04, k)[1]) for k in range(r[4], fe)} | {self.s(self.row(0x06, k)[3]) for k in range(r[5], me)}

    def base(self, ti):   # (assembly or None for this one, 'Ns.Type') of TypeDef ti's base type
        e = self.row(0x02, ti)[3]; tag, i = e & 3, e >> 2
        if not i or tag == 2: return None
        return (None, self.typename(0, i)) if tag == 0 else (self._scope(i), self.typename(1, i))

    def memberrefs(self):   # [(assembly, 'Ns.Type', member)] for members of other assemblies' non-generic types
        out = []
        for i in range(1, self.rows.get(0x0a, 0) + 1):
            par, nm, _ = self.row(0x0a, i)
            if par & 7 == 1 and par >> 3:
                a = self._scope(par >> 3)
                if a: out.append((a, self.typename(1, par >> 3), self.s(nm)))
        return out

if __name__ == '__main__':
    a = sys.argv[1:]; refs = a[:1] == ['--refs']; a = a[1:] if refs else a
    for f in a:
        try: m = Meta(f)
        except (ValueError, struct.error, IndexError, KeyError) as e: print(f'clrmeta: {f}: {e}', file=sys.stderr); continue
        for x, y in (m.refs() if refs else m.imports()): print(f'{f}\t{x}\t{y}')
