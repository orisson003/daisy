"""A 64-bit Intel Mac program (x86_64 Mach-O): its image, imports and code, for the arm64 lift (docs/MAC64.md).

  macho64.py <mach-o> [--dump]       what the image holds: segments, imports, Objective-C, the code found

MachO64 reads a thin x86_64 file or the x86_64 slice of a universal one: its segments laid out from the image's base
(every pointer final: the classic rebases already hold the program's own addresses, and chained fixups are resolved
here), its imports (classic bind opcodes, lazy ones included, or chained fixups' imports), static initializers,
thread-local variables, the Objective-C sections and the libraries it links.

Disc is the code discovery the arm64 lifter takes (pe2mac/lift_a64.py Lifter): the 64-bit PE discovery (Disc64) on
this image, seeded from LC_MAIN, LC_FUNCTION_STARTS (a linear sweep from each start to the next), the symbol table,
the initializers, every Objective-C method's implementation and every pointer in the data that points into code
(callbacks, block invoke functions, vtables). The import stubs (__stubs: jmp [rip + slot]) are code like any other;
their indirect jump reads the slot the loader bound."""
import os
import struct
import sys
from collections import defaultdict

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

CPU_X86_64 = 0x01000007
LC_SEGMENT_64, LC_SYMTAB, LC_DYSYMTAB, LC_LOAD_DYLIB, LC_FUNCTION_STARTS = 0x19, 0x2, 0xb, 0xc, 0x26
LC_DYLD_INFO, LC_DYLD_INFO_ONLY, LC_MAIN, LC_LOAD_WEAK_DYLIB, LC_REEXPORT_DYLIB = 0x22, 0x80000022, 0x80000028, 0x80000018, 0x8000001f
LC_LAZY_LOAD_DYLIB, LC_LOAD_UPWARD_DYLIB, LC_DYLD_CHAINED_FIXUPS, LC_RPATH = 0x20, 0x80000023, 0x80000034, 0x8000001c
LC_DYLD_EXPORTS_TRIE, LC_ID_DYLIB = 0x80000033, 0xd
S_NON_LAZY_SYMBOL_POINTERS, S_LAZY_SYMBOL_POINTERS, S_MOD_INIT_FUNC_POINTERS = 0x6, 0x7, 0x9
S_THREAD_LOCAL_REGULAR, S_THREAD_LOCAL_ZEROFILL, S_THREAD_LOCAL_VARIABLES, S_INIT_FUNC_OFFSETS = 0x11, 0x12, 0x13, 0x16
S_ATTR_PURE_INSTRUCTIONS, S_ATTR_SOME_INSTRUCTIONS = 0x80000000, 0x400


def uleb(b, p):
    v = s = 0
    while True:
        x = b[p]; p += 1; v |= (x & 0x7f) << s; s += 7
        if x < 0x80: return v, p


def sleb(b, p):
    v = s = 0
    while True:
        x = b[p]; p += 1; v |= (x & 0x7f) << s; s += 7
        if x < 0x80:
            if x & 0x40: v -= 1 << s
            return v, p


def cstr(b, p):
    e = b.index(b'\0', p); return b[p:e].decode('utf-8', 'replace')


def x86_64_slice(data, path):
    """the x86_64 code of a file: the file itself, or that slice of a universal one"""
    magic = struct.unpack_from('>I', data, 0)[0]
    if magic in (0xcafebabe, 0xcafebabf):
        n = struct.unpack_from('>I', data, 4)[0]; w = 32 if magic == 0xcafebabf else 20
        for k in range(n):
            if magic == 0xcafebabf: cpu, _, off, size = struct.unpack_from('>iiQQ', data, 8 + w * k)
            else: cpu, _, off, size, _ = struct.unpack_from('>iiIII', data, 8 + w * k)
            if cpu == CPU_X86_64: return data[off:off + size]
        raise SystemExit(f'{path}: a universal file with no x86_64 code')
    return data


class MachO64:
    def __init__(self, path):
        self.path = path
        b = self.b = x86_64_slice(open(path, 'rb').read(), path)
        magic, cpu, _, self.ftype, ncmds, _, self.flags, _ = struct.unpack_from('<IiiIIIII', b, 0)
        if magic != 0xfeedfacf or cpu != CPU_X86_64: raise SystemExit(f'{path}: not a 64-bit Intel (x86_64) Mach-O file')
        self.segs, self.sects, self.dylibs, self.rpaths = [], [], [], []
        self.main_off = None; self.symtab = self.dyld_info = self.chained = self.fstarts = self.etrie = None; self.install_name = None
        p = 32
        for _ in range(ncmds):
            cmd, size = struct.unpack_from('<II', b, p)
            if cmd == LC_SEGMENT_64:
                name = b[p + 8:p + 24].rstrip(b'\0').decode()
                vm, vs, fo, fs, _, prot, ns, _ = struct.unpack_from('<QQQQiiII', b, p + 24)
                self.segs.append((name, vm, vs, fo, fs, prot))
                for k in range(ns):
                    q = p + 72 + 80 * k
                    sn = b[q:q + 16].rstrip(b'\0').decode(); sg = b[q + 16:q + 32].rstrip(b'\0').decode()
                    addr, ssz, off, _, _, _, fl, r1, r2 = struct.unpack_from('<QQIIIIIII', b, q + 32)
                    self.sects.append(dict(name=sn, seg=sg, addr=addr, size=ssz, off=off, flags=fl, r1=r1, r2=r2, segi=len(self.segs) - 1))
            elif cmd == LC_SYMTAB: self.symtab = struct.unpack_from('<IIII', b, p + 8)
            elif cmd in (LC_DYLD_INFO, LC_DYLD_INFO_ONLY): self.dyld_info = struct.unpack_from('<10I', b, p + 8)
            elif cmd == LC_DYLD_CHAINED_FIXUPS: self.chained = struct.unpack_from('<II', b, p + 8)
            elif cmd == LC_FUNCTION_STARTS: self.fstarts = struct.unpack_from('<II', b, p + 8)
            elif cmd == LC_DYLD_EXPORTS_TRIE: self.etrie = struct.unpack_from('<II', b, p + 8)
            elif cmd == LC_ID_DYLIB: self.install_name = cstr(b, p + struct.unpack_from('<I', b, p + 8)[0])
            elif cmd == LC_MAIN: self.main_off = struct.unpack_from('<Q', b, p + 8)[0]
            elif cmd in (LC_LOAD_DYLIB, LC_LOAD_WEAK_DYLIB, LC_REEXPORT_DYLIB, LC_LAZY_LOAD_DYLIB, LC_LOAD_UPWARD_DYLIB):
                self.dylibs.append((cstr(b, p + struct.unpack_from('<I', b, p + 8)[0]), cmd == LC_LOAD_WEAK_DYLIB))
            elif cmd == LC_RPATH: self.rpaths.append(cstr(b, p + struct.unpack_from('<I', b, p + 8)[0]))
            p += size
        live = [s for s in self.segs if s[2] and s[0] not in ('__PAGEZERO', '__LINKEDIT')]
        if not live: raise SystemExit(f'{path}: no segments')
        self.base = min(s[1] for s in live)
        self.size = (max(s[1] + s[2] for s in live) - self.base + 0x3fff) & ~0x3fff
        self.img = bytearray(self.size)
        for name, vm, vs, fo, fs, _ in live:
            self.img[vm - self.base:vm - self.base + fs] = b[fo:fo + fs]
        text = next((s for s in self.segs if s[0] == '__TEXT'), None)
        self.text_vm = text[1] if text else self.base
        self.entry = self.text_vm + self.main_off if self.main_off is not None else None
        self.binds, self.rebases = [], []      # binds: (address, symbol, addend, weak); rebases: pointer addresses
        self.bind_lib = {}                     # bind address -> library ordinal (1.. the n-th LC_LOAD_DYLIB, 0 self, -1 main, -2 flat, -3 weak)
        if self.chained: self._chained()
        if self.dyld_info: self._dyld_info()
        self.code = [(s['addr'], s['addr'] + s['size']) for s in self.sects
                     if s['flags'] & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS) and s['seg'] == '__TEXT']
        self.lazy = [s for s in self.sects if (s['flags'] & 0xff) == S_LAZY_SYMBOL_POINTERS]

    # ---------- pointers
    def u64(self, a): return struct.unpack_from('<Q', self.img, a - self.base)[0]
    def u32(self, a): return struct.unpack_from('<I', self.img, a - self.base)[0]
    def put64(self, a, v): struct.pack_into('<Q', self.img, a - self.base, v)
    def sect(self, name, segs=('__DATA', '__DATA_CONST', '__DATA_DIRTY', '__TEXT', '__OBJC_CONST')):
        return next((s for s in self.sects if s['name'] == name and s['seg'] in segs), None)
    def sects_of(self, kind): return [s for s in self.sects if (s['flags'] & 0xff) == kind]

    # ---------- classic dyld information
    def _dyld_info(self):
        b = self.b
        rb_off, rb_sz, bi_off, bi_sz, wb_off, wb_sz, lb_off, lb_sz, _, _ = self.dyld_info
        seg = lambda i: self.segs[i][1]
        # rebases: only their places (the pointers there already hold the program's own addresses)
        p, end, a, typ = rb_off, rb_off + rb_sz, 0, 1
        while rb_sz and p < end:
            op, imm = b[p] & 0xf0, b[p] & 0x0f; p += 1
            if op == 0x00: break
            elif op == 0x10: typ = imm
            elif op == 0x20: o, p = uleb(b, p); a = seg(imm) + o
            elif op == 0x30: o, p = uleb(b, p); a += o
            elif op == 0x40: a += imm * 8
            elif op == 0x50:
                for _ in range(imm): self.rebases.append(a); a += 8
            elif op == 0x60:
                n, p = uleb(b, p)
                for _ in range(n): self.rebases.append(a); a += 8
            elif op == 0x70: self.rebases.append(a); o, p = uleb(b, p); a += 8 + o
            elif op == 0x80:
                n, p = uleb(b, p); s, p = uleb(b, p)
                for _ in range(n): self.rebases.append(a); a += 8 + s
            else: raise SystemExit(f'{self.path}: rebase opcode {op:#x}')
        for off, sz, lazy in ((bi_off, bi_sz, False), (lb_off, lb_sz, True)):
            p, end, a, sym, add, weak, lib = off, off + sz, 0, None, 0, False, 1
            while sz and p < end:
                op, imm = b[p] & 0xf0, b[p] & 0x0f; p += 1
                if op == 0x00:
                    if not lazy: break
                    continue                                # a lazy stream: one entry per symbol
                elif op == 0x10: lib = imm
                elif op == 0x30: lib = 0 if not imm else (imm | 0xf0) - 256
                elif op == 0x20: lib, p = uleb(b, p)
                elif op == 0x40: sym = cstr(b, p); p += len(sym.encode()) + 1; weak = bool(imm & 1)
                elif op == 0x50: pass
                elif op == 0x60: add, p = sleb(b, p)
                elif op == 0x70: o, p = uleb(b, p); a = seg(imm) + o
                elif op == 0x80: o, p = uleb(b, p); a = (a + o) & 0xffffffffffffffff
                elif op == 0x90: self.binds.append((a, sym, add, weak)); self.bind_lib[a] = lib; a += 8
                elif op == 0xa0: self.binds.append((a, sym, add, weak)); self.bind_lib[a] = lib; o, p = uleb(b, p); a = (a + 8 + o) & 0xffffffffffffffff
                elif op == 0xb0: self.binds.append((a, sym, add, weak)); self.bind_lib[a] = lib; a += 8 + imm * 8
                elif op == 0xc0:
                    n, p = uleb(b, p); s, p = uleb(b, p)
                    for _ in range(n): self.binds.append((a, sym, add, weak)); self.bind_lib[a] = lib; a += 8 + s
                else: raise SystemExit(f'{self.path}: bind opcode {op:#x}')

    # ---------- chained fixups (macOS 12 and later): pointers rebased here, binds recorded
    def _chained(self):
        b = self.b; d0, dsz = self.chained
        ver, starts, imps, syms, nimp, ifmt, sfmt = struct.unpack_from('<7I', b, d0)
        if sfmt != 0: raise SystemExit(f'{self.path}: compressed chained-fixup symbols are not read')
        imports = []
        for k in range(nimp):
            if ifmt == 1: v = struct.unpack_from('<I', b, d0 + imps + 4 * k)[0]; add = 0; weak = (v >> 8) & 1; name = v >> 9; lib = v & 0xff
            elif ifmt == 2: v, add = struct.unpack_from('<Ii', b, d0 + imps + 8 * k); weak = (v >> 8) & 1; name = v >> 9; lib = v & 0xff
            elif ifmt == 3: v, add = struct.unpack_from('<Qq', b, d0 + imps + 16 * k); weak = (v >> 16) & 1; name = v >> 32; lib = v & 0xffff
            else: raise SystemExit(f'{self.path}: chained imports format {ifmt}')
            if ifmt in (1, 2) and lib >= 0xf0: lib -= 256
            if ifmt == 3 and lib >= 0xfff0: lib -= 65536
            imports.append((cstr(b, d0 + syms + name), add, bool(weak), lib))
        si = d0 + starts; nseg = struct.unpack_from('<I', b, si)[0]
        for k in range(nseg):
            o = struct.unpack_from('<I', b, si + 4 + 4 * k)[0]
            if not o: continue
            q = si + o
            _, psz, fmt, segoff, _, npage = struct.unpack_from('<IHHQIH', b, q)
            if fmt not in (2, 6): raise SystemExit(f'{self.path}: chained pointer format {fmt} (x86_64 uses 2 and 6)')
            for pg in range(npage):
                st = struct.unpack_from('<H', b, q + 22 + 2 * pg)[0]
                if st == 0xffff: continue
                a = self.base + segoff + pg * psz + st
                while True:
                    v = self.u64(a); nxt = (v >> 51) & 0xfff
                    if v >> 63:
                        name, add, weak, lib = imports[v & 0xffffff]
                        self.binds.append((a, name, add + ((v >> 24) & 0xff), weak)); self.bind_lib[a] = lib; self.put64(a, 0)
                    else:
                        t = v & 0xfffffffff; hi = (v >> 36) & 0xff
                        self.put64(a, ((t if fmt == 2 else self.base + t) | hi << 56)); self.rebases.append(a)
                    if not nxt: break
                    a += nxt * 4

    # ---------- what the program holds
    def exports(self):
        """{symbol: address} the image exports (its export trie: LC_DYLD_EXPORTS_TRIE or the dyld information's);
        re-exports and resolver stubs are left out"""
        if self.etrie: off, sz = self.etrie
        elif self.dyld_info: off, sz = self.dyld_info[8], self.dyld_info[9]
        else: return {}
        b, out = self.b, {}
        def walk(node, prefix, depth):
            if depth > 128 or node >= sz: return
            p = off + node
            ts, p = uleb(b, p)
            if ts:
                q = p; fl, q = uleb(b, q)
                if not fl & 0x08:                       # EXPORT_SYMBOL_FLAGS_REEXPORT
                    addr, q = uleb(b, q)
                    if not fl & 0x10: out[prefix] = self.base + addr   # not a stub-and-resolver
            p += ts
            n = b[p]; p += 1
            for _ in range(n):
                e = b.index(b'\0', p); edge = b[p:e].decode('utf-8', 'replace'); p = e + 1
                child, p = uleb(b, p)
                walk(child, prefix + edge, depth + 1)
        if sz: walk(0, '', 0)
        return out

    def cxx_overrides(self, vslots, rename=lambda x: x):
        """[(slot address, encodings)]: the program's virtual functions that override one of a library class whose
        slot needs a typed entry (tools/cxx_kit.py vslots: {T: {slot: encodings}}, T the mangled type after _ZTV).
        Its classes are found from their type_info objects (a bind to libc++abi's class/si/vmi type_info vtable), the
        library class among their bases at offset 0 (the Itanium layout: that base's vtable is a prefix of the
        class's), and the class's vtable as the word pair (offset_to_top 0, its type_info) in the data"""
        if not vslots: return []
        bmap = {a: (sy, add) for a, sy, add, _ in self.binds}
        kinds = {'__ZTVN10__cxxabiv117__class_type_infoE': 'c', '__ZTVN10__cxxabiv120__si_class_type_infoE': 'si',
                 '__ZTVN10__cxxabiv121__vmi_class_type_infoE': 'vmi'}
        tis = {a: kinds[sy] for a, (sy, add) in bmap.items() if sy in kinds}
        def lib_bases(ti, depth=0):
            if depth > 32: return set()
            def via(at):
                if at in bmap:
                    sy = rename(bmap[at][0]); return {sy[5:]} if sy.startswith('__ZTI') else set()
                return lib_bases(self.u64(at), depth + 1)
            k = tis.get(ti)
            if k == 'si': return via(ti + 16)
            if k == 'vmi':
                out = set()
                for i in range(min(self.u32(ti + 20), 64)):
                    of = self.u64(ti + 32 + 16 * i)
                    if of & 1 or of >> 8: continue          # a virtual base, or one not at offset 0
                    out |= via(ti + 24 + 16 * i)
                return out
            return set()
        code = [(x['addr'], x['addr'] + x['size']) for x in self.sects if x['flags'] & 0x80000400]   # S_ATTR_PURE/SOME_INSTRUCTIONS
        out = []
        for sec in self.sects:
            if sec['seg'] not in ('__DATA', '__DATA_CONST') or sec['flags'] & 0xff in (1, 0xc): continue   # not zerofill
            for a in range(sec['addr'] & ~7, sec['addr'] + sec['size'] - 16, 8):
                if a + 8 in bmap or a in bmap or self.u64(a) != 0 or self.u64(a + 8) not in tis: continue
                for t in lib_bases(self.u64(a + 8)):
                    for slot, enc in vslots.get(t, {}).items():
                        sa = a + 16 + 8 * slot
                        if sa in bmap: continue                 # the library's own function: no override
                        f = self.u64(sa)
                        if any(lo <= f < hi for lo, hi in code): out.append((sa, enc))
        return sorted(set((a, tuple(e)) for a, e in out))

    def function_starts(self):
        if not self.fstarts: return []
        off, sz = self.fstarts; p, a, out = off, self.text_vm, []
        while p < off + sz:
            d, p = uleb(self.b, p)
            if not d: break
            a += d; out.append(a)
        return out

    def symbols(self):
        """{address: name} of the defined symbols in code"""
        if not self.symtab: return {}
        so, n, stro, _ = self.symtab; out = {}
        for k in range(n):
            sx, typ, sect, _, val = struct.unpack_from('<IBBHQ', self.b, so + 16 * k)
            if typ & 0xe0 or (typ & 0x0e) != 0x0e or not sect: continue   # stabs, not N_SECT
            if any(lo <= val < hi for lo, hi in self.code): out[val] = cstr(self.b, stro + sx)
        return out

    def inits(self):
        out = []
        for s in self.sects_of(S_MOD_INIT_FUNC_POINTERS): out += [self.u64(s['addr'] + 8 * k) for k in range(s['size'] // 8)]
        for s in self.sects_of(S_INIT_FUNC_OFFSETS): out += [self.base + self.u32(s['addr'] + 4 * k) for k in range(s['size'] // 4)]
        return out

    def objc(self):
        """(address, count) of each Objective-C pointer section"""
        out = {}
        for n in ('__objc_classlist', '__objc_nlclslist', '__objc_catlist', '__objc_nlcatlist', '__objc_selrefs', '__objc_protolist', '__objc_protorefs'):
            s = self.sect(n)
            out[n] = (s['addr'], s['size'] // 8) if s else (0, 0)
        return out

    def objc_imps(self):
        """every method implementation the Objective-C metadata names (class, metaclass and category method lists)"""
        imps, cl = [], self.objc()
        def methods(ml):
            if not ml or not (self.base <= ml < self.base + self.size): return
            ef, n = struct.unpack_from('<II', self.img, ml - self.base); es = ef & 0xfffc
            for i in range(n):
                e = ml + 8 + es * i
                if ef & 0x80000000:
                    oi = struct.unpack_from('<i', self.img, e + 8 - self.base)[0]
                    if oi: imps.append(e + 8 + oi)
                else: imps.append(self.u64(e + 16))
        a, n = cl['__objc_classlist']
        for k in range(n):
            c = self.u64(a + 8 * k)
            for cc in (c, self.u64(c) if c else 0):
                if cc and self.base <= cc < self.base + self.size:
                    ro = self.u64(cc + 32) & ~7
                    if self.base <= ro < self.base + self.size: methods(self.u64(ro + 32))
        a, n = cl['__objc_catlist']
        for k in range(n):
            c = self.u64(a + 8 * k)
            if c: methods(self.u64(c + 16)); methods(self.u64(c + 24))
        return imps

    def tlv(self):
        """(descriptors, count, template, initialized size, total size)"""
        ds = self.sects_of(S_THREAD_LOCAL_VARIABLES)
        tm = self.sects_of(S_THREAD_LOCAL_REGULAR) + self.sects_of(S_THREAD_LOCAL_ZEROFILL)
        if not ds: return (0, 0, 0, 0, 0)
        lo = min(s['addr'] for s in tm) if tm else 0
        reg = [s for s in self.sects_of(S_THREAD_LOCAL_REGULAR)]
        init = max((s['addr'] + s['size'] for s in reg), default=lo) - lo
        tot = max((s['addr'] + s['size'] for s in tm), default=lo) - lo
        return (ds[0]['addr'], sum(s['size'] for s in ds) // 24, lo, init, tot)

    def code_binds(self):
        """the binds made through the lazy pointers (the stubs' slots): functions, whatever the SDK says"""
        return {a for a, *_ in self.binds if any(s['addr'] <= a < s['addr'] + s['size'] for s in self.lazy)}

    def is_pie(self): return bool(self.flags & 0x200000)   # MH_PIE

    def slid_image(self, slide):
        """the image as it is mapped slide bytes from the program's own base: every rebased pointer moved by slide"""
        img = bytearray(self.img)
        for a in self.rebases:
            r = a - self.base
            struct.pack_into('<Q', img, r, (struct.unpack_from('<Q', img, r)[0] + slide) & 0xffffffffffffffff)
        return img

    # ---------- unwinding (an exception through the program's frames, runtime/m64/m64exc.mm)
    # Compact unwind (__unwind_info) and DWARF CFI (__eh_frame) are read here, at build time, into one rule per call
    # site: where the frame's CFA is (rsp after the call returns, or rbp, plus an offset) and where each callee-saved
    # register was saved (an offset from the CFA). With the function's start and its LSDA that is all a phase-2 unwind
    # over the program's stack needs.
    REGS = ('rbx', 'rbp', 'r12', 'r13', 'r14', 'r15')   # the order of the rules' saved-register offsets

    def unwind_funcs(self):
        """[(start, encoding, lsda, fde)] from __unwind_info, sorted; fde: an __eh_frame offset (DWARF mode)"""
        s = self.sect('__unwind_info', ('__TEXT',))
        if not s: return []
        b, o = self.img, s['addr'] - self.base
        ver, cea, cec, pa, pc, ia, ic = struct.unpack_from('<7I', b, o)
        common = [struct.unpack_from('<I', b, o + cea + 4 * k)[0] for k in range(cec)]
        lsdas = {}
        out = []
        for k in range(ic - 1):
            fo, slo, lso = struct.unpack_from('<III', b, o + ia + 12 * k)
            nlo = struct.unpack_from('<I', b, o + ia + 12 * (k + 1) + 8)[0]
            for j in range((nlo - lso) // 8):
                fn, ls = struct.unpack_from('<II', b, o + lso + 8 * j); lsdas[fn] = ls
            if not slo: continue
            p = o + slo; kind = struct.unpack_from('<I', b, p)[0]
            if kind == 2:
                eo, ec = struct.unpack_from('<HH', b, p + 4)
                for j in range(ec):
                    f, e = struct.unpack_from('<II', b, p + eo + 8 * j); out.append((f, e))
            elif kind == 3:
                eo, ec, xo, xc = struct.unpack_from('<HHHH', b, p + 4)
                local = [struct.unpack_from('<I', b, p + xo + 4 * j)[0] for j in range(xc)]
                for j in range(ec):
                    w = struct.unpack_from('<I', b, p + eo + 4 * j)[0]
                    ei = w >> 24; e = common[ei] if ei < len(common) else local[ei - len(common)]
                    out.append((fo + (w & 0xffffff), e))
        res = []
        for f, e in sorted(out):
            mode = e & 0x0f000000
            res.append((self.base + f, e, self.base + lsdas[f] if f in lsdas else 0, e & 0xffffff if mode == 0x04000000 else None))   # offsets from the header
        return res

    def _cfi(self, fde_addr, pc):
        """DWARF CFI: (cfa_reg 'rsp'|'rbp', cfa_off, {reg: off}) in force at pc, from the FDE at fde_addr; None if not read"""
        b, base = self.img, self.base
        def rd(fmt, a): return struct.unpack_from(fmt, b, a - base)[0]
        def enc_ptr(enc, a):
            if enc == 0xff: return None, a
            fmt = enc & 0x0f
            if fmt == 0x00: v, n = rd('<Q', a), 8
            elif fmt == 0x03: v, n = rd('<I', a), 4
            elif fmt == 0x0b: v, n = rd('<i', a), 4
            elif fmt == 0x04: v, n = rd('<Q', a), 8
            elif fmt == 0x0c: v, n = rd('<q', a), 8
            elif fmt == 0x01: v, p = uleb(b, a - base); n = p - (a - base)
            elif fmt == 0x09: v, p = sleb(b, a - base); n = p - (a - base)
            else: raise ValueError(f'pointer encoding {enc:#x}')
            if (enc & 0x70) == 0x10: v = (v + a) & 0xffffffffffffffff
            if enc & 0x80: v = rd('<Q', v)
            return v, a + n
        ln = rd('<I', fde_addr); cieptr = fde_addr + 4 - rd('<I', fde_addr + 4)
        cl = rd('<I', cieptr); p = cieptr + 8 + 1
        aug = b'';
        while b[p - base]: aug += bytes([b[p - base]]); p += 1
        p += 1
        caf, q = uleb(b, p - base); p = base + q
        daf, q = sleb(b, p - base); p = base + q
        _, q = uleb(b, p - base); p = base + q        # return address register
        fenc = 0
        if aug.startswith(b'z'):
            al, q = uleb(b, p - base); p = base + q; ae = p + al; a = p
            for ch in aug[1:]:
                if ch == ord('P'): pe = b[a - base]; _, a = enc_ptr(pe, a + 1)
                elif ch == ord('L'): a += 1
                elif ch == ord('R'): fenc = b[a - base]; a += 1
            p = ae
        cie_ins = (p, cieptr + 4 + cl)
        q = fde_addr + 8
        start, q = enc_ptr(fenc, q); _, q = enc_ptr(fenc & 0x0f, q)
        if aug.startswith(b'z'): al, qq = uleb(b, q - base); q = base + qq + al
        fde_ins = (q, fde_addr + 4 + ln)
        DW = {3: 'rbx', 6: 'rbp', 12: 'r12', 13: 'r13', 14: 'r14', 15: 'r15', 7: 'rsp'}
        st = {'reg': 7, 'off': 8, 'saved': {}}; init = None; stack = []; loc = start
        def run(lo, hi, until):
            nonlocal loc, init
            p = lo
            while p < hi:
                op = b[p - base]; p += 1; hi2, lo6 = op & 0xc0, op & 0x3f
                if hi2 == 0x40:
                    loc += lo6 * caf
                    if loc > until: return True
                elif hi2 == 0x80: o, q = uleb(b, p - base); p = base + q; st['saved'][lo6] = o * daf
                elif hi2 == 0xc0:   # DW_CFA_restore: the CIE's rule again
                    if init is not None and lo6 in init['saved']: st['saved'][lo6] = init['saved'][lo6]
                    else: st['saved'].pop(lo6, None)
                elif op == 0x00: pass
                elif op in (0x02, 0x03, 0x04):
                    n = {2: 1, 3: 2, 4: 4}[op]; d = int.from_bytes(b[p - base:p - base + n], 'little'); p += n; loc += d * caf
                    if loc > until: return True
                elif op == 0x01: loc, p = enc_ptr(fenc, p)
                elif op in (0x05, 0x11):
                    r, q = uleb(b, p - base); o, q = (uleb if op == 0x05 else sleb)(b, q); p = base + q; st['saved'][r] = o * daf
                elif op in (0x06, 0x07, 0x08): r, q = uleb(b, p - base); p = base + q; st['saved'].pop(r, None)
                elif op == 0x09: _, q = uleb(b, p - base); _, q = uleb(b, q); p = base + q
                elif op == 0x0a: stack.append((st['reg'], st['off'], dict(st['saved'])))
                elif op == 0x0b: st['reg'], st['off'], st['saved'] = stack.pop()
                elif op == 0x0c: r, q = uleb(b, p - base); o, q = uleb(b, q); p = base + q; st['reg'], st['off'] = r, o
                elif op == 0x0d: r, q = uleb(b, p - base); p = base + q; st['reg'] = r
                elif op == 0x0e: o, q = uleb(b, p - base); p = base + q; st['off'] = o
                elif op == 0x12: r, q = uleb(b, p - base); o, q = sleb(b, q); p = base + q; st['reg'], st['off'] = r, o * daf
                elif op == 0x13: o, q = sleb(b, p - base); p = base + q; st['off'] = o * daf
                elif op == 0x2e: _, q = uleb(b, p - base); p = base + q
                else: raise ValueError(f'CFA op {op:#x}')
            return False
        run(*cie_ins, until=1 << 64); init = {'saved': dict(st['saved'])}
        run(*fde_ins, until=pc)
        if st['reg'] not in (7, 6): return None
        return ('rsp' if st['reg'] == 7 else 'rbp', st['off'], {DW[r]: o for r, o in st['saved'].items() if r in DW and DW[r] != 'rsp'})

    def unwind_rules(self, ras):
        """{return address: (cfa_reg, cfa_off, {reg: off from CFA}, function start, lsda)} for the given call sites"""
        fs = self.unwind_funcs()
        starts = [f[0] for f in fs]
        eh = self.sect('__eh_frame', ('__TEXT',))
        import bisect
        out, bad = {}, 0
        for ra in sorted(ras):
            k = bisect.bisect_right(starts, ra - 1) - 1
            if k < 0: bad += 1; continue
            start, e, lsda, fde = fs[k]
            mode = e & 0x0f000000; rule = None
            try:
                if mode == 0x01000000:          # RBP_FRAME
                    off = (e >> 16) & 0xff; regs = e & 0x7fff
                    sv = {'rbp': -16}
                    for i in range(5):
                        r = (regs >> (3 * i)) & 7
                        if r: sv[('', 'rbx', 'r12', 'r13', 'r14', 'r15', 'rbp')[r]] = -16 - 8 * off + 8 * i
                    rule = ('rbp', 16, sv)
                elif mode in (0x02000000, 0x03000000):   # frameless: an immediate or a sub in the prologue
                    ss = (e >> 16) & 0xff
                    if mode == 0x02000000: size = ss * 8
                    else: size = self.u32(start + ss) + 8 * ((e >> 13) & 7)
                    n = (e >> 10) & 7; perm = e & 0x3ff; pu = [0] * 6
                    if n == 6: pu[0] = perm // 120; perm -= pu[0] * 120; pu[1] = perm // 24; perm -= pu[1] * 24; pu[2] = perm // 6; perm -= pu[2] * 6; pu[3] = perm // 2; perm -= pu[3] * 2; pu[4] = perm
                    elif n == 5: pu[0] = perm // 120; perm -= pu[0] * 120; pu[1] = perm // 24; perm -= pu[1] * 24; pu[2] = perm // 6; perm -= pu[2] * 6; pu[3] = perm // 2; perm -= pu[3] * 2; pu[4] = perm
                    elif n == 4: pu[0] = perm // 60; perm -= pu[0] * 60; pu[1] = perm // 12; perm -= pu[1] * 12; pu[2] = perm // 3; perm -= pu[2] * 3; pu[3] = perm
                    elif n == 3: pu[0] = perm // 20; perm -= pu[0] * 20; pu[1] = perm // 4; perm -= pu[1] * 4; pu[2] = perm
                    elif n == 2: pu[0] = perm // 5; perm -= pu[0] * 5; pu[1] = perm
                    elif n == 1: pu[0] = perm
                    used = [False] * 7; saved = []
                    for i in range(n):
                        rn = 0
                        for u in range(1, 7):
                            if not used[u]:
                                if rn == pu[i]: saved.append(u); used[u] = True; break
                                rn += 1
                    sv = {}
                    for i, u in enumerate(saved): sv[('', 'rbx', 'r12', 'r13', 'r14', 'r15', 'rbp')[u]] = -8 - 8 * n + 8 * i
                    rule = ('rsp', size, sv)
                elif mode == 0x04000000 and eh:
                    rule = self._cfi(eh['addr'] + fde, ra - 1)
                    if rule:   # DWARF's offsets are from the CFA already (negative)
                        pass
            except (ValueError, struct.error, IndexError):
                rule = None
            if rule is None: bad += 1; continue
            if mode == 0x04000000 and eh:
                # the LSDA of a DWARF-described function is in its FDE (read again for its augmentation data)
                lsda = self._fde_lsda(eh['addr'] + fde) or lsda
            out[ra] = (rule[0], rule[1], rule[2], start, lsda)
        self.unwind_missing = bad
        return out

    def _fde_lsda(self, fde_addr):
        try:
            b, base = self.img, self.base
            rd = lambda f, a: struct.unpack_from(f, b, a - base)[0]
            cie = fde_addr + 4 - rd('<I', fde_addr + 4); p = cie + 9; aug = b''
            while b[p - base]: aug += bytes([b[p - base]]); p += 1
            p += 1
            for f in (uleb, sleb, uleb): _, q = f(b, p - base); p = base + q
            if not aug.startswith(b'z'): return 0
            al, q = uleb(b, p - base); p = base + q; lenc = 0xff; fenc = 0
            a = p
            for ch in aug[1:]:
                if ch == ord('P'): pe = b[a - base]; a += 1 + ({0: 8, 3: 4, 0x0b: 4, 4: 8, 0x0c: 8}.get(pe & 0x0f, 4))
                elif ch == ord('L'): lenc = b[a - base]; a += 1
                elif ch == ord('R'): fenc = b[a - base]; a += 1
            sz = {0: 8, 3: 4, 0x0b: 4, 4: 8, 0x0c: 8}.get(fenc & 0x0f, 4)
            q = fde_addr + 8 + 2 * sz
            _, qq = uleb(b, q - base); q = base + qq
            if lenc == 0xff: return 0
            lsz = {0: 8, 3: 4, 0x0b: 4, 4: 8, 0x0c: 8}.get(lenc & 0x0f, 4)
            v = int.from_bytes(b[q - base:q - base + lsz], 'little', signed=(lenc & 0x0f) in (0x0b, 0x0c))
            if (lenc & 0x70) == 0x10: v += q
            return v & 0xffffffffffffffff
        except (ValueError, struct.error, IndexError):
            return 0

    def link_flags(self):
        """the Mac libraries to link, from the libraries the image links, and the image's own (@rpath, @executable_path,
        a path outside the system: tools/build_m64.py lifts those with it)"""
        fl, own = [], []
        for path, _ in self.dylibs:
            if path.startswith('/System/Library/Frameworks/') or path.startswith('/System/Library/PrivateFrameworks/'):
                fw = path.split('/')[4].rsplit('.', 1)[0]
                fl += ['-F/System/Library/PrivateFrameworks'] * ('PrivateFrameworks' in path) + ['-framework', fw]
            elif path.startswith('/usr/lib/'):
                base = os.path.basename(path)
                if base.startswith('libSystem.'): continue
                n = base[3:].split('.')[0]
                fl.append('-l' + n)
            else: own.append(path)
        return fl, own


class Disc:
    """code discovery over a MachO64 for the arm64 lifter: Disc64's decoder and jump-table finder on this image.
    base: where the image is mapped when the program runs (the lifted code holds those addresses); the program's own
    base when it is not moved"""

    def __init__(self, m, base=None):
        import capstone
        from pe2mac import lift_a64
        self.m = m
        self.pe = self                     # the lifter reads pe.base and pe.img
        self.base, self.img, self.path = base or m.base, m.img, m.path
        self.dirs = [(0, 0)] * 16          # no PE directories
        self.cs = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64); self.cs.detail = True
        self.insns, self.entries, self.problems = {}, set(), defaultdict(list)
        self.import_targets = ()
        self.code = [(lo - m.base, hi - m.base) for lo, hi in m.code]
        self.cases = set()
        D = lift_a64.Disc64
        for name in ('in_code', 'u32', 'decode', 'jump_tables'):
            setattr(self, name, getattr(D, name).__get__(self))

    def discover(self):
        m = self.m; b = m.base
        starts = sorted(set(a - b for a in m.function_starts()))
        seeds = set(starts)
        if m.entry is not None: seeds.add(m.entry - b)
        seeds.update(a - b for a in m.symbols())
        seeds.update(a - b for a in m.inits())
        seeds.update(a - b for a in m.objc_imps())
        for a in m.rebases:                # pointers in the data that point into code
            t = m.u64(a) - b
            if self.in_code(t): seeds.add(t)
        seeds = {s for s in seeds if self.in_code(s)}
        self.entries.update(seeds)
        # a linear sweep from each function start to the next (the stubs' section included): switch cases and code
        # reached only through tables are decoded too
        allst = sorted(seeds | {lo for lo, _ in self.code})
        for k, s in enumerate(allst):
            nxt = allst[k + 1] if k + 1 < len(allst) else max(hi for lo, hi in self.code if lo <= s)
            self.decode(s, nxt)
        for s in sorted(seeds): self.decode(s)
        for _ in range(4):
            new = self.jump_tables() - self.entries
            if not new: break
            self.entries.update(new)
            for t in new: self.decode(t)
        self.stats = dict(functions=len(starts), seeds=len(seeds), instructions=len(self.insns), cases=len(self.cases))


def dump(path):
    m = MachO64(path)
    print(f'{path}: base {m.base:#x} size {m.size:#x}, main {m.entry and hex(m.entry)}, {len(m.segs)} segments, {len(m.sects)} sections')
    print(f'  libraries: {", ".join(p for p, _ in m.dylibs)}')
    print(f'  binds: {len(m.binds)} ({len({s for _, s, _, _ in m.binds})} symbols), rebases: {len(m.rebases)}, chained: {bool(m.chained)}')
    print(f'  function starts: {len(m.function_starts())}, symbols in code: {len(m.symbols())}, initializers: {len(m.inits())}')
    o = m.objc(); print('  objc: ' + ', '.join(f'{k[7:]} {n}' for k, (_, n) in o.items() if n) + f'; method implementations {len(m.objc_imps())}')
    print(f'  thread-local: {m.tlv()}')
    print(f'  link: {" ".join(m.link_flags()[0])}; the program\'s own libraries: {m.link_flags()[1]}')


if __name__ == '__main__':
    if len(sys.argv) >= 2: dump(sys.argv[1])
    else: print(__doc__)
