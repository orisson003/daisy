"""Rewrite a 32-bit x86 Mach-O (an old Mac program or one of its libraries) into x86-64 assembly, ahead of time.

Same model as rewrite.py: the original image stays mapped at its own addresses and is the data the program sees; its
code is re-emitted as 64-bit code with 32-bit register semantics. What differs from a Windows module:

  * Mac code is position independent: it takes its own address (call to the next instruction then pop, or a call to a
    tiny "mov reg, [esp]; ret" helper) and reaches data relative to it. Those sites yield the ORIGINAL address, so every
    data reference still lands in the original image.
  * Code pointers are therefore original addresses too (computed, or stored in data). Each indirect call or jump
    looks its target up in a table indexed by original address.
  * Imports are symbol stubs and pointer slots named through the indirect symbol table; the loader binds them by name.

  macho32.py <mach-o> <prefix> <out.s> [--imports]     --imports: only list what the image imports, by library
"""
import struct
import sys
import os

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from pe2mac.rewrite import Rewriter, JCC, X   # noqa: E402

S_NON_LAZY, S_LAZY, S_STUBS = 6, 7, 8
INDIRECT_LOCAL, INDIRECT_ABS = 0x80000000, 0x40000000


class MachO:
    """A thin 32-bit Mach-O image with the interface rewrite.Rewriter expects (addresses are the file's own: base 0)."""

    def __init__(self, path, slide=0):
        self.path = path
        self.b = b = bytearray(open(path, 'rb').read())
        magic, cpu, _, ftype, ncmds, _, self.flags = struct.unpack_from('<IiiIIII', b, 0)
        if magic != 0xfeedface or cpu != 7:
            raise SystemExit(f'{path}: not a 32-bit x86 Mach-O')
        self.is_dylib = ftype == 6
        self.base = self.orig_base = 0
        self.sections, self.msects, self.dylibs, self.segments = [], [], [], []
        self.entry_rva = None
        sym = dys = None
        seg_order, dyld_info = [], None
        o = 28
        for _ in range(ncmds):
            cmd, size = struct.unpack_from('<II', b, o)
            if cmd == 1:                                              # LC_SEGMENT
                seg = b[o + 8:o + 24].rstrip(b'\0').decode()
                vmaddr, vmsize, fileoff, filesize, _, initprot, nsects, _ = struct.unpack_from('<IIIIiiII', b, o + 24)
                seg_order.append(vmaddr)
                for i in range(nsects):
                    s = o + 56 + 68 * i
                    name = b[s:s + 16].rstrip(b'\0').decode()
                    addr, ssize, off, _, reloff, nreloc, fl, r1, r2 = struct.unpack_from('<IIIIIIIII', b, s + 32)
                    zero = (fl & 0xff) in (1, 12)                    # zero-fill: no bytes in the file
                    code = seg == '__TEXT' and (fl & 0x80000400) and (fl & 0xff) in (0, 0xb)   # regular or coalesced (__textcoal_nt: pc thunks)
                    self.sections.append((f'{seg},{name}', addr, ssize, 0 if zero else ssize, off, 0x20000000 if code else 0))
                    self.msects.append(dict(seg=seg, name=name, addr=addr, size=ssize, type=fl & 0xff, r1=r1, r2=r2))
                if seg == '__TEXT':
                    self.text_fileoff, self.text_vmaddr = fileoff, vmaddr
                if seg not in ('__PAGEZERO', '__LINKEDIT') and vmsize:
                    self.segments.append((seg, vmaddr, vmsize, fileoff, filesize))
            elif cmd == 2:
                sym = struct.unpack_from('<IIII', b, o + 8)           # symoff nsyms stroff strsize
            elif cmd == 0xb:
                dys = struct.unpack_from('<18I', b, o + 8)
            elif cmd in (0x22, 0x80000022):                           # LC_DYLD_INFO(_ONLY): rebase and bind opcodes (10.6 and later)
                dyld_info = struct.unpack_from('<10I', b, o + 8)
            elif cmd == 5:                                            # LC_UNIXTHREAD: eip is the 11th register
                self.entry_rva = struct.unpack_from('<I', b, o + 16 + 4 * 10)[0]
            elif cmd == 0x80000028:                                   # LC_MAIN: file offset of main
                self.entry_rva = struct.unpack_from('<Q', b, o + 8)[0] - self.text_fileoff + self.text_vmaddr
            elif cmd in (0xc, 0x80000018, 0x8000001f):                # the libraries it loads
                self.dylibs.append(b[o + struct.unpack_from('<I', b, o + 8)[0]:o + size].split(b'\0')[0].decode())
            o += size
        self.syms = []
        if sym:
            symoff, nsyms, stroff, _ = sym
            for i in range(nsyms):
                strx, ntype, nsect, desc, value = struct.unpack_from('<IBBHI', b, symoff + 12 * i)
                self.syms.append((b[stroff + strx:].split(b'\0')[0].decode('latin1'), ntype, nsect, desc, value))
        self.indirect = list(struct.unpack_from(f'<{dys[13]}I', b, dys[12])) if dys and dys[13] else []
        # pointers the image holds to its own addresses (present when it can be loaded at any address)
        self.relocs = set()
        if dys:
            for off, n in ((dys[16], dys[17]),):
                for i in range(n):
                    addr, info = struct.unpack_from('<II', b, off + 8 * i)
                    if addr & 0x80000000:
                        # scattered: a SECTDIFF and its PAIR are a difference of two addresses (unchanged by a move);
                        # a VANILLA one (type 0, absolute, 4 bytes) is an address plus an offset ("movl $vtable+8"),
                        # moved like any pointer (ADClip7's AUElement constructor stored the unmoved vtable without it)
                        if (addr >> 24) & 0xf == 0 and not (addr >> 30) & 1 and (addr >> 28) & 3 == 2:
                            self.relocs.add(addr & 0xffffff)
                        continue
                    if (info >> 25) & 3 == 2 and not (info >> 24) & 1 and (info >> 28) == 0:
                        self.relocs.add(addr)
        # words that hold another image's symbol plus an addend (C++ type_info vtables, pure-virtual slots): bound by
        # adding the symbol's address at load (r_extern relocations of the dynamic symbol table)
        self.xrelocs = {}
        if dyld_info:
            self._dyld_info(b, dyld_info, seg_order)
        if dys:
            for i in range(dys[15]):
                addr, info = struct.unpack_from('<II', b, dys[14] + 8 * i)
                if addr & 0x80000000 or not (info >> 27) & 1 or (info >> 25) & 3 != 2 or (info >> 24) & 1 or info >> 28:
                    continue                                          # only plain 32-bit absolute words
                k = info & 0xffffff
                if k < len(self.syms):
                    self.xrelocs[addr] = self.syms[k][0]
        if slide:
            self.move(slide)
        # defined symbols in code: what other images and the loader may call by name
        code_sects = {i + 1 for i, s in enumerate(self.sections) if s[5]}
        self.exports = {n: v for n, t, s, _, v in self.syms if t & 0x0e == 0x0e and s in code_sects and not t & 0xe0}
        # import stubs and pointer slots: address -> symbol name
        self.stubs, self.slots = {}, {}
        for s in self.msects:
            if s['type'] == S_STUBS and s['r2']:
                for k in range(s['size'] // s['r2']):
                    self.stubs[s['addr'] + k * s['r2']] = self._indirect_name(s['r1'] + k)
            elif s['type'] in (S_NON_LAZY, S_LAZY):
                for k in range(s['size'] // 4):
                    n = self._indirect_name(s['r1'] + k)
                    if n:
                        self.slots[s['addr'] + 4 * k] = (n, s['type'] == S_LAZY)

    def _dyld_info(self, b, info, segs):
        """An image linked for 10.6 or later records its fix-ups as dyld opcodes instead of relocations: rebases (its
        own pointers, which move with it) join self.relocs, and binds of data words (not the indirect pointer
        tables, which the stubs cover) join self.xrelocs with their addend written into the word."""
        rebase_off, rebase_size, bind_off, bind_size = info[0], info[1], info[2], info[3]
        def uleb(p):
            v = sh = 0
            while True:
                c = b[p]; p += 1; v |= (c & 0x7f) << sh; sh += 7
                if not c & 0x80: return v, p
        def sleb(p):
            v = sh = 0
            while True:
                c = b[p]; p += 1; v |= (c & 0x7f) << sh; sh += 7
                if not c & 0x80:
                    if c & 0x40: v -= 1 << sh
                    return v, p
        p, end, seg, off, typ = rebase_off, rebase_off + rebase_size, 0, 0, 1
        def rebase():
            if typ == 1 and seg < len(segs): self.relocs.add((segs[seg] + off) & 0xffffffff)
        while p < end:
            c = b[p]; p += 1; op, imm = c & 0xf0, c & 0x0f
            if op == 0x00: break
            elif op == 0x10: typ = imm
            elif op == 0x20: seg = imm; off, p = uleb(p)
            elif op == 0x30: v, p = uleb(p); off += v
            elif op == 0x40: off += imm * 4
            elif op == 0x50:
                for _ in range(imm): rebase(); off += 4
            elif op == 0x60:
                n, p = uleb(p)
                for _ in range(n): rebase(); off += 4
            elif op == 0x70: rebase(); v, p = uleb(p); off += v + 4
            elif op == 0x80:
                n, p = uleb(p); skip, p = uleb(p)
                for _ in range(n): rebase(); off += skip + 4
            else: break
        tables = [(s['addr'], s['addr'] + s['size']) for s in self.msects if s['type'] in (6, 7, 8)]   # pointer tables, stubs
        p, end, seg, off, name, addend = bind_off, bind_off + bind_size, 0, 0, None, 0
        def bind():
            a = (segs[seg] + off) & 0xffffffff if seg < len(segs) else None
            if a is None or name is None or any(lo <= a < hi for lo, hi in tables): return
            o = self.off(a)
            if o is not None: struct.pack_into('<I', b, o, addend & 0xffffffff)
            self.xrelocs[a] = name
        while p < end:
            c = b[p]; p += 1; op, imm = c & 0xf0, c & 0x0f
            if op == 0x00: continue                                   # DONE ends one bind (lazy tables repeat it)
            elif op in (0x10, 0x30, 0x50): pass
            elif op == 0x20: _, p = uleb(p)
            elif op == 0x40: q = b.index(b'\0', p); name = b[p:q].decode('latin1'); p = q + 1
            elif op == 0x60: addend, p = sleb(p)
            elif op == 0x70: seg = imm; off, p = uleb(p)
            elif op == 0x80: v, p = uleb(p); off = (off + v) & 0xffffffff
            elif op == 0x90: bind(); off += 4
            elif op == 0xa0: bind(); v, p = uleb(p); off = (off + v + 4) & 0xffffffff
            elif op == 0xb0: bind(); off += imm * 4 + 4
            elif op == 0xc0:
                n, p = uleb(p); skip, p = uleb(p)
                for _ in range(n): bind(); off += skip + 4
            else: break

    def move(self, slide):
        """Place an image that was built to be moved (a plug-in bundle, a library linked at address 0) 'slide' bytes
        higher: every address it records moves, and each pointer its relocations name is adjusted in the bytes
        (self.b, which the build then embeds instead of the file)."""
        # a pointer slot for one of the image's own symbols (INDIRECT_SYMBOL_LOCAL) holds that address, and dyld slides
        # it without a relocation entry: ADClip7's AUElement constructor loaded its vtable from one, unmoved
        for m in self.msects:
            if m['type'] in (S_NON_LAZY, S_LAZY):
                for k in range(m['size'] // 4):
                    i = m['r1'] + k
                    if i < len(self.indirect) and self.indirect[i] & INDIRECT_LOCAL and not self.indirect[i] & INDIRECT_ABS:
                        self.relocs.add(m['addr'] + 4 * k)
        for a in self.relocs:
            o = self.off(a)
            if o is not None:
                struct.pack_into('<I', self.b, o, (struct.unpack_from('<I', self.b, o)[0] + slide) & 0xffffffff)
        self.relocs = {a + slide for a in self.relocs}
        self.xrelocs = {a + slide: n for a, n in self.xrelocs.items()}
        self.sections = [(n, va + slide, vs, rs, rp, ch) for n, va, vs, rs, rp, ch in self.sections]
        for m in self.msects:
            m['addr'] += slide
        self.segments = [(sg, va + slide, vs, fo, fs) for sg, va, vs, fo, fs in self.segments]
        self.text_vmaddr += slide
        if self.entry_rva is not None:
            self.entry_rva += slide
        self.syms = [(n, t, sc, d, v + slide if t & 0x0e == 0x0e else v) for n, t, sc, d, v in self.syms]
        self.slide = slide

    def _indirect_name(self, i):
        if i >= len(self.indirect) or self.indirect[i] & (INDIRECT_LOCAL | INDIRECT_ABS):
            return None
        return self.syms[self.indirect[i]][0]

    def library_of(self, name):
        """Two-level namespace: the symbol's description names the library (by its load order) it comes from."""
        for n, t, _, desc, _ in self.syms:
            if n == name and t & 0x0e == 0:
                k = (desc >> 8) & 0xff
                return os.path.basename(self.dylibs[k - 1]) if 0 < k <= len(self.dylibs) else '?'
        return '?'

    def off(self, rva):
        for _, va, vs, rs, rp, _ in self.sections:
            if va <= rva < va + vs:
                return rva - va + rp if rva - va < rs else None
        return None

    def u32(self, rva):
        o = self.off(rva)
        return None if o is None else struct.unpack_from('<I', self.b, o)[0]

    def is_exec(self, rva):
        return any(va <= rva < va + vs and ch for _, va, vs, _, _, ch in self.sections)

    def code_bytes(self, rva):
        for _, va, vs, rs, rp, ch in self.sections:
            if va <= rva < va + rs and ch:
                if getattr(self, '_mv', None) is None: self._mv = memoryview(self.b)   # a view, not a copy (rewrite.py)
                return self._mv[rp + (rva - va):rp + rs], va + rs
        return None, None

    def text_range(self):
        lo = min(va for _, va, vs, _, _, ch in self.sections if ch)
        hi = max(va + vs for _, va, vs, _, _, ch in self.sections if ch)
        return lo, hi


class MRewriter(Rewriter):
    def __init__(self, img, prefix):
        super().__init__(img, prefix)
        self.import_targets = set(img.stubs)
        self.sure = set()             # jump-table targets from tables of known length: code beyond doubt
        self.pc_thunks = {}           # address of a "mov reg, [esp]; ret" helper -> the register it loads

    def is_pc_thunk(self, rva):
        if rva in self.pc_thunks:
            return self.pc_thunks[rva]
        code, _ = self.pe.code_bytes(rva)
        reg = None
        if code is not None and len(code) >= 4 and code[0] == 0x8b and code[2] == 0x24 and code[3] == 0xc3 and code[1] & 0xc7 == 0x04:
            reg = ('eax', 'ecx', 'edx', 'ebx', None, 'ebp', 'esi', 'edi')[(code[1] >> 3) & 7]
        self.pc_thunks[rva] = reg
        return reg

    ODD = {'enter', 'bound', 'les', 'lds', 'aam', 'aad', 'aaa', 'aas', 'daa', 'das', 'into', 'in', 'out', 'insb', 'insd', 'outsb',
           'outsd', 'hlt', 'iretd', 'retf', 'lcall', 'ljmp', 'int', 'int1', 'cli', 'sti', 'salc', 'arpl', 'xlatb'}

    def sane(self, new):
        """Bytes guessed to be code must look like what a compiler writes: none of the instructions below, no 16-bit
        stack operations, no segment overrides, no far pointers, and no overlap with code already known."""
        for rva, insn in new.items():
            if insn.mnemonic == 'nop' and rva not in self.covered:
                continue                                               # alignment padding comes with any prefix
            if rva in self.covered or insn.mnemonic in self.ODD or insn.mnemonic.startswith('bnd'):
                return False
            if insn.mnemonic in ('push', 'pop') and insn.operands[0].size != 4:
                return False
            if insn.prefix[1] or (insn.prefix[2] == 0x66 and insn.mnemonic in ('push', 'pop', 'call', 'jmp', 'ret')) or insn.prefix[3] == 0x67:
                return False
            if insn.bytes[0] == 0xf2 and insn.mnemonic in JCC | {'jmp', 'call', 'ret'}:
                return False
            if any(o.size == 6 for o in insn.operands if o.type == X.X86_OP_MEM) or any(k in self.insns for k in range(rva + 1, rva + insn.size)):
                return False
        return True

    def guess(self, c):
        """Try an address that may start code. True if it was accepted (with everything it calls)."""
        if c in self.insns:
            return True
        if c in self.sure and self.pe.is_exec(c):                      # not a guess: decoded as it stands
            self.commit(self.decode_from(c)); self.entries.add(c)
            while self.pending_calls:
                more = sorted(self.pending_calls - set(self.insns)); self.pending_calls = set()
                for t in more:
                    if self.pe.is_exec(t):
                        self.commit(self.decode_from(t)); self.entries.add(t)
            return True
        if c in self.covered or not self.pe.is_exec(c):
            return False
        keep = set(self.pending_calls); self.why = ''
        new = self.decode_from(c, speculative=True)
        if new is None or not self.sane(new):
            self.pending_calls = keep
            return False
        self.commit(new); self.entries.add(c)
        while self.pending_calls:
            more = sorted(self.pending_calls - set(self.insns)); self.pending_calls = set()
            for t in more:
                # called directly by accepted code, so it is code: decoded as it stands (what follows a call that never
                # returns may be data, and an earlier wrong guess may overlap it; neither makes it less real)
                if self.pe.is_exec(t):
                    self.commit(self.decode_from(t)); self.entries.add(t)
        return True

    def discover(self):
        img = self.pe
        seeds = ([img.entry_rva] if img.entry_rva is not None else []) + list(img.exports.values())
        # static initializers and finalizers (C++ globals): only their tables point at them, and the runtime calls
        # every entry (core.c run_initializers), so each is code to rewrite
        for name, va, vs, rs, rp, _ in img.sections:
            if name.endswith(('__mod_init_func', '__mod_term_func')):
                for k in range(0, rs - 3, 4):
                    t = struct.unpack_from('<I', img.b, rp + k)[0]
                    if img.is_exec(t): seeds.append(t)
        self.entries.update(seeds)
        for s in seeds:
            self.commit(self.decode_from(s))
        kept = 0
        # Candidates: pointers the image holds into its own code (relocations), then the code position-independent
        # sequences name: jump tables and function addresses formed from the function's own address.
        cands = {img.u32(r) for r in img.relocs if img.u32(r) is not None}
        # A relocated word into code is a real pointer the linker recorded (a vtable entry, a callback): it is
        # trusted like an address the code forms, even where the function keeps no frame pointer.
        reloc_code = {c for c in cands if img.is_exec(c)}
        # Images linked for a fixed address list no such pointers, so every aligned word of data that holds a code
        # address is tried too. A wrong guess only decodes bytes nobody runs: data is never changed by this.
        lo, hi = img.text_range()
        for name, va, vs, rs, rp, ch in img.sections:
            if ch or not rs or va in img.stubs:
                continue
            for k in range(0, rs - 3, 4):
                v = struct.unpack_from('<I', img.b, rp + k)[0]
                if lo <= v < hi:
                    cands.add(v)
        pointed = set(reloc_code)       # addresses the code itself forms (or relocations name): trusted without a function start
        late = set()                    # data words that look like code addresses but not like function starts
        for _pass in range(12):
            pointed |= self.pic_targets(); cands |= pointed
            progress = False
            for c in sorted(c for c in cands if c not in self.insns):
                # a data word that merely looks like a code address must also start the way a function does;
                # one wrong guess would claim bytes of a real function and get that function refused later
                code, _ = img.code_bytes(c)
                if c not in pointed and not (code is not None and len(code) > 2 and code[0] == 0x55 and code[1] in (0x89, 0x8b)):
                    late.add(c); continue
                if self.guess(c):
                    kept += 1; progress = True
            if not progress:
                break
        # What is still undecoded and starts like a function (push ebp; mov ebp, esp) is one: a function reached only
        # through an address the passes above could not form.
        swept = 0
        for _pass in range(6):
            got = False
            for _n, sva, _vs, srs, _rp, sch in img.sections:
                if not sch or srs < 4:
                    continue
                code, _ = img.code_bytes(sva)
                for o in range(srs - 3):
                    a = sva + o
                    if code[o] != 0x55 or a in self.insns or a in self.covered:
                        continue
                    if not ((code[o + 1] == 0x89 and code[o + 2] == 0xe5) or (code[o + 1] == 0x8b and code[o + 2] == 0xec)):
                        continue
                    if self.guess(a):
                        swept += 1; got = True
            for c in sorted(self.pic_targets()):
                if c not in self.insns and self.guess(c):
                    got = True
            if not got:
                break
        # Last, with every recognisable function already decoded (so a wrong guess is refused for overlapping one):
        # data words that point at a 16-byte boundary, where compilers start functions that keep no frame pointer.
        for _pass in range(4):
            got = False
            for c in sorted(late | self.pic_targets()):
                if c not in self.insns and (c % 16 == 0 or c not in late) and self.guess(c):
                    kept += 1; got = True
            if not got:
                break
        for c in cands:
            if c in self.insns:
                self.entries.add(c)
        self.stats = dict(by_prologue=swept, instructions=len(self.insns), entries=len(self.entries), found_by_pointer=kept, pc_sites=self.npc)

    def pic_targets(self):
        """Walk decoded code in address order tracking which register holds the function's own address, and collect
        code addresses formed from it: lea reg, [pic + d] and jump tables (mov/add reg, [pic + idx*4 + d])."""
        img, out, pic = self.pe, set(), {}
        if not hasattr(self, 'jtables'):
            self.jtables = set()        # jump tables found inside code: data, never decoded as instructions
        tab = {}                        # registers and stack slots holding an absolute address made from the pc (lea [pc + d])
        skip_pop = None
        fn_pc = None                    # the address the current function last took of itself
        self.npc = 0
        order = sorted(self.insns)
        for i, rva in enumerate(order):
            insn = self.insns[rva]
            m, ops = insn.mnemonic, insn.operands
            nxt = rva + insn.size
            # The register is known from where the function takes its address until the next function begins. A
            # function has several returns and undecoded padding inside it, so neither of those ends the knowledge.
            if m == 'push' and insn.op_str == 'ebp' and nxt in self.insns and self.insns[nxt].mnemonic == 'mov' and self.insns[nxt].op_str == 'ebp, esp':
                pic = {}; tab = {}; fn_pc = None
            if m == 'call' and ops[0].type == X.X86_OP_IMM:
                t = ops[0].imm
                reg = self.is_pc_thunk(t)
                if reg:
                    pic = {reg: nxt}; self.npc += 1
                    fn_pc = nxt
                    continue
                if t == nxt and nxt in self.insns and self.insns[nxt].mnemonic == 'pop' and self.insns[nxt].operands[0].type == X.X86_OP_REG:
                    pic = {self.cs.reg_name(self.insns[nxt].operands[0].reg): nxt}; self.npc += 1; skip_pop = nxt
                    fn_pc = nxt
                else:
                    for r in ('eax', 'ecx', 'edx'): pic.pop(r, None)       # a called function may change these
                continue
            if m == 'call':
                for r in ('eax', 'ecx', 'edx'): pic.pop(r, None)
            if m == 'mov' and len(ops) == 2 and ops[0].type == X.X86_OP_REG and ops[1].type == X.X86_OP_REG and self.cs.reg_name(ops[1].reg) in tab:
                tab[self.cs.reg_name(ops[0].reg)] = tab[self.cs.reg_name(ops[1].reg)]; pic.pop(self.cs.reg_name(ops[0].reg), None)
                continue
            if m == 'mov' and len(ops) == 2 and ops[0].type == X.X86_OP_REG and ops[1].type == X.X86_OP_REG and self.cs.reg_name(ops[1].reg) in pic:
                pic[self.cs.reg_name(ops[0].reg)] = pic[self.cs.reg_name(ops[1].reg)]      # the address is kept in another register
                tab.pop(self.cs.reg_name(ops[0].reg), None)
                continue
            # ... or parked in a stack slot and read back later (the slot is named by its text, e.g. "ebp-0x18")
            if m == 'mov' and len(ops) == 2 and X.X86_OP_MEM in (ops[0].type, ops[1].type) and X.X86_OP_REG in (ops[0].type, ops[1].type):
                mo = ops[0] if ops[0].type == X.X86_OP_MEM else ops[1]; ro = ops[1] if mo is ops[0] else ops[0]
                if mo.mem.base in (X.X86_REG_EBP, X.X86_REG_ESP) and not mo.mem.index:
                    slot = f'{self.cs.reg_name(mo.mem.base)}{mo.mem.disp:+#x}'; rn = self.cs.reg_name(ro.reg)
                    if mo is ops[0]:
                        if rn in pic: pic[slot] = pic[rn]
                        else: pic.pop(slot, None)
                        if rn in tab: tab[slot] = tab[rn]
                        else: tab.pop(slot, None)
                        continue
                    if slot in tab:
                        tab[rn] = tab[slot]; pic.pop(rn, None)
                        continue
                    if slot in pic:
                        pic[rn] = pic[slot]; tab.pop(rn, None)
                        continue
            # code linked for a fixed address: a table of absolute code addresses indexed by a register
            for op in ops:
                if op.type == X.X86_OP_MEM and op.mem.index and op.mem.scale == 4 and not op.mem.base and img.off(op.mem.disp & 0xffffffff) is not None:
                    tbl = op.mem.disp & 0xffffffff
                    for k in range(4096):
                        e = img.u32(tbl + 4 * k)
                        if e is None or not img.is_exec(e):
                            break
                        out.add(e)
            if len(ops) != 2 or ops[1].type != X.X86_OP_MEM:
                # any other instruction that writes a register ends what was known about it
                if ops and ops[0].type == X.X86_OP_REG and m not in ('cmp', 'test', 'push') and rva != skip_pop and not self.epilogue_pop(insn, nxt):
                    pic.pop(self.cs.reg_name(ops[0].reg), None); tab.pop(self.cs.reg_name(ops[0].reg), None)
                continue
            mem = ops[1].mem
            base = self.cs.reg_name(mem.base) if mem.base else None
            idx = self.cs.reg_name(mem.index) if mem.index else None
            if base in pic and not idx and m == 'lea':
                a = (pic[base] + mem.disp) & 0xffffffff
                if img.is_exec(a):
                    out.add(a)
                tab[self.cs.reg_name(ops[0].reg)] = a; pic.pop(self.cs.reg_name(ops[0].reg), None)
                continue
            # The same table with its address made earlier and kept (often parked on the stack): the entry is loaded
            # from [T + index*4], the pc register is added, and the result is jumped to.
            if m == 'mov' and base in tab and idx and mem.scale == 4 and ops[0].type == X.X86_OP_REG:
                dst = ops[0].reg; q1 = self.insns.get(nxt); q2 = self.insns.get(nxt + q1.size) if q1 is not None else None
                if q1 is not None and q1.mnemonic == 'add' and len(q1.operands) == 2 and q1.operands[0].type == X.X86_OP_REG and q1.operands[0].reg == dst \
                        and q1.operands[1].type == X.X86_OP_REG and self.cs.reg_name(q1.operands[1].reg) in pic \
                        and q2 is not None and q2.mnemonic == 'jmp' and q2.operands[0].type == X.X86_OP_REG and q2.operands[0].reg == dst:
                    tbl = (tab[base] + mem.disp) & 0xffffffff; pcv = pic[self.cs.reg_name(q1.operands[1].reg)]
                    self.jtables.add(tbl)
                    for k in range(4096):
                        e = img.u32(tbl + 4 * k)
                        if e is None:
                            break
                        a = (pcv + e) & 0xffffffff
                        if not img.is_exec(a) or abs(a - rva) > 0x20000:
                            break
                        out.add(a)
            # A jump table of this kind is unmistakable: an entry is loaded (or added) from [R + index*4 + d], R is
            # added to it, and the result is jumped to. R holds the address the function took of itself, whichever
            # register that has moved to, so the value used is the function's own-address point, not a tracked register.
            if m in ('mov', 'add') and mem.index and mem.scale == 4 and mem.base and fn_pc is not None and ops[0].type == X.X86_OP_REG:
                dst = ops[0].reg; seq = [self.insns.get(nxt)]
                if seq[0] is not None:
                    seq.append(self.insns.get(nxt + seq[0].size))
                is_jmp = lambda q: q is not None and q.mnemonic == 'jmp' and q.operands[0].type == X.X86_OP_REG and q.operands[0].reg == dst
                is_add = lambda q: q is not None and q.mnemonic == 'add' and len(q.operands) == 2 and q.operands[0].type == X.X86_OP_REG and q.operands[0].reg == dst \
                    and q.operands[1].type == X.X86_OP_REG and q.operands[1].reg == mem.base
                if (m == 'add' and dst == mem.base and is_jmp(seq[0])) or (m == 'mov' and is_add(seq[0]) and is_jmp(seq[1])):
                    tbl = (fn_pc + mem.disp) & 0xffffffff; bound = 0
                    for jj in range(i - 1, max(i - 12, -1), -1):          # "cmp index, n" then "ja": the table has n + 1 entries
                        pi = self.insns[order[jj]]
                        if pi.mnemonic == 'cmp' and len(pi.operands) == 2 and pi.operands[0].type == X.X86_OP_REG and pi.operands[0].reg == mem.index and pi.operands[1].type == X.X86_OP_IMM:
                            nj = self.insns.get(order[jj] + pi.size)
                            if nj is not None and nj.mnemonic == 'ja' and 0 <= pi.operands[1].imm < 1024:
                                bound = pi.operands[1].imm + 1
                            break
                    for k in range(bound or 4096):
                        e = img.u32(tbl + 4 * k)
                        if e is None:
                            break
                        a = (fn_pc + e) & 0xffffffff
                        if not img.is_exec(a) or abs(a - rva) > 0x20000:
                            break
                        out.add(a)
                        if bound:
                            self.sure.add(a)
            if ops[0].type == X.X86_OP_REG and m != 'cmp':
                pic.pop(self.cs.reg_name(ops[0].reg), None)            # the destination no longer holds the address
                tab.pop(self.cs.reg_name(ops[0].reg), None)
        return out - self.jtables

    def epilogue_pop(self, insn, nxt):
        """A pop in an early return's epilogue (only pops, leave or a stack adjust until ret): the code that follows it
        in the address order is another path of the same function, where the register still holds what it held."""
        if insn.mnemonic != 'pop':
            return False
        a = nxt
        for _ in range(6):
            q = self.insns.get(a)
            if q is None:
                return False
            if q.mnemonic == 'ret':
                return True
            if q.mnemonic not in ('pop', 'leave') and not (q.mnemonic == 'add' and q.op_str.startswith('esp')):
                return False
            a += q.size
        return False

    def emit_insn(self, rva, insn, nxt):
        m, ops = insn.mnemonic, insn.operands
        img = self.pe
        push = lambda v: [f'mov r11d, {v}', 'lea esp, [esp - 4]', 'mov dword ptr [esp], r11d']
        ret_new = [f'lea r11, [rip + {self.L(nxt)}]', 'lea esp, [esp - 4]', 'mov dword ptr [esp], r11d']
        if m == 'nop':
            return ['nop']
        if m in ('call', 'jmp') and ops and ops[0].type == X.X86_OP_IMM:
            t = ops[0].imm
            if m == 'call' and t == nxt:
                return push(f'{nxt:#x}')                               # takes its own address: the original one
            if m == 'call' and self.is_pc_thunk(t):
                return [f'mov {self.is_pc_thunk(t)}, {nxt:#x}']
            if t in img.stubs:                                        # an import: bound by name when the image loads
                slot = f'qword ptr [rip + {self.prefix}_imp_{t:08x}]'
                return (ret_new if m == 'call' else []) + [f'jmp {slot}']
        if m in ('call', 'jmp') and ops and ops[0].type != X.X86_OP_IMM:
            look = [f'mov r9d, {self.operand(ops[0])}'] + (ret_new if m == 'call' else []) + [f'jmp {self.prefix}_ind']
            return look
        return super().emit_insn(rva, insn, nxt)

    def emit(self, out):
        img, w = self.pe, out.write
        self.code_imm = None
        lo, hi = img.text_range()
        w(f'# generated by pe2mac/macho32.py - do not edit\n.intel_syntax noprefix\n.text\n.p2align 4\n{self.prefix}_text0:\n    nop\n')
        order = sorted(self.insns)
        for i, rva in enumerate(order):
            insn = self.insns[rva]
            nxt = rva + insn.size
            w(f'{self.L(rva)}:  # {insn.mnemonic} {insn.op_str}\n')
            try:
                lines = self.emit_insn(rva, insn, nxt)
            except ValueError as e:
                self.problems[f'emit:{e}'].append(rva)
                lines = ['ud2']
            for ln in lines:
                w(f'    {ln}\n')
            falls = insn.mnemonic not in ('ret', 'jmp', 'int3', 'hlt', 'ud2')
            if falls and not (insn.mnemonic == 'call'):
                following = order[i + 1] if i + 1 < len(order) else None
                if nxt not in self.insns:
                    w('    ud2\n')
                elif following != nxt:
                    w(f'    jmp {self.L(nxt)}\n')
            elif insn.mnemonic == 'call' and lines and not lines[-1].startswith('jmp'):
                following = order[i + 1] if i + 1 < len(order) else None   # a call rewritten to straight-line code
                if nxt not in self.insns:
                    w('    ud2\n')
                elif following != nxt:
                    w(f'    jmp {self.L(nxt)}\n')
        # a call whose return point is not code (the callee never returns): the pushed return address still needs a label
        for rva in order:
            insn = self.insns[rva]
            if insn.mnemonic == 'call' and rva + insn.size not in self.insns:
                w(f'{self.L(rva + insn.size)}:\n    ud2\n')
        # An indirect call or jump arrives here with the target in r9d. Inside this image's original code range the
        # table gives the new code; anything else (another image, a native function) is for the loader's lookup.
        w(f'{self.prefix}_ind:\n    lea r11d, [r9 - {lo:#x}]\n    cmp r11d, {hi - lo:#x}\n    jae 1f\n'
          f'    lea r10, [rip + {self.prefix}_map]\n    mov r10d, dword ptr [r10 + r11*4]\n    test r10d, r10d\n    jz 1f\n'
          f'    lea r11, [rip + {self.prefix}_text0]\n    add r10, r11\n    jmp r10\n'
          f'1:  jmp _m32_indirect\n')
        w(f'\n.data\n.p2align 2\n{self.prefix}_map:\n')
        want = {r for r in self.insns}
        run = 0
        for a in range(lo, hi):
            if a in want:
                if run:
                    w(f'    .fill {run}, 4, 0\n'); run = 0
                w(f'    .long {self.L(a)} - {self.prefix}_text0\n')
            else:
                run += 1
        if run:
            w(f'    .fill {run}, 4, 0\n')
        # imports: one slot per stub (calls go through it) and the pointer slots in the image's own data
        w('.p2align 3\n')
        for a in sorted(img.stubs):
            w(f'{self.prefix}_imp_{a:08x}: .quad 0\n')
        names = sorted({n for n in img.stubs.values() if n} | {n for n, _ in img.slots.values()} | {'+' + n for n in img.xrelocs.values()})
        w('.section __TEXT,__cstring\n')
        for k, n in enumerate(names):
            w(f'{self.prefix}_n{k}: .asciz "{n}"\n')
        idx = {n: k for k, n in enumerate(names)}
        w(f'.data\n.p2align 3\n{self.prefix}_stubs:\n')
        ns = 0
        for a in sorted(img.stubs):
            if img.stubs[a]:
                w(f'    .quad {self.prefix}_n{idx[img.stubs[a]]}, {self.prefix}_imp_{a:08x}\n'); ns += 1
        w(f'{self.prefix}_slots:\n')
        for a in sorted(img.slots):
            w(f'    .quad {self.prefix}_n{idx[img.slots[a][0]]}, {a:#x}\n')
        for a in sorted(img.xrelocs):                                 # '+name': the symbol's address is added to the word
            w(f'    .quad {self.prefix}_n{idx["+" + img.xrelocs[a]]}, {a:#x}\n')
        exps = [n for n in sorted(img.exports) if img.exports[n] in self.insns]
        w('.section __TEXT,__cstring\n')
        for k, n in enumerate(exps):
            w(f'{self.prefix}_x{k}: .asciz "{n}"\n')
        w(f'.data\n.p2align 3\n{self.prefix}_exports:\n')
        for k, n in enumerate(exps):                                  # name, original address: other images bind to these
            w(f'    .quad {self.prefix}_x{k}, {img.exports[n]:#x}\n')
        entry = self.L(img.entry_rva) if img.entry_rva in self.insns else '0'
        w(f'.globl _{self.prefix}_mod\n_{self.prefix}_mod:\n    .quad {lo:#x}, {hi:#x}, {self.prefix}_map, {self.prefix}_text0, {entry}\n'
          f'    .quad {self.prefix}_stubs, {ns}, {self.prefix}_slots, {len(img.slots) + len(img.xrelocs)}\n'
          f'    .quad {self.prefix}_exports, {len(exps)}, {img.text_vmaddr:#x}\n')     # the image's own header is at its __TEXT address
        self.stats['stubs'] = ns
        self.stats['slots'] = len(img.slots)


def find_sdl_main(img, rw):
    """An SDL 1.2 Mac program starts in a small Objective-C stub whose applicationDidFinishLaunching: calls the
    program's real main (SDL_main) and then exit. That call is found here; the stub itself is not used."""
    exits = {a for a, n in img.stubs.items() if n == '_exit'}
    for name, va, vs, rs, rp, _ in img.sections:
        if not name.startswith('__OBJC,') or 'meth' not in name:
            continue
        for k in range(0, rs - 11, 4):
            sel, _types, imp = struct.unpack_from('<III', img.b, rp + k)
            o = img.off(sel)
            if o is None or not img.is_exec(imp) or img.b[o:o + 31] != b'applicationDidFinishLaunching:\0':
                continue
            calls, a = [], imp
            for _ in range(400):
                insn = rw.insns.get(a)
                if insn is None or insn.mnemonic == 'ret':
                    break
                if insn.mnemonic == 'call' and insn.operands[0].type == X.X86_OP_IMM:
                    calls.append(insn.operands[0].imm)
                a += insn.size
            for i, t in enumerate(calls):
                if t in exits:
                    own = [c for c in calls[:i] if c not in img.stubs and not rw.is_pc_thunk(c)]
                    if own:
                        return own[-1]
    return None


def find_c_main(img, rw):
    """A plain C or Cocoa program: its main, by symbol when the image has one, else the own-code call that start's
    helper makes just before it calls exit (crt1: start -> _start -> exit(main(argc, argv, envp)))."""
    for n, t, _, _, v in img.syms:
        if n == '_main' and t & 0x0e == 0x0e and not t & 0xe0 and v in rw.insns:
            return v
    exits = {a for a, n in img.stubs.items() if n == '_exit'}

    def calls(f):
        out, a = [], f
        for _ in range(600):
            insn = rw.insns.get(a)
            if insn is None or insn.mnemonic in ('ret', 'hlt'):
                break
            if insn.mnemonic == 'call' and insn.operands[0].type == X.X86_OP_IMM:
                out.append(insn.operands[0].imm)
            a += insn.size
        return out
    for f in [img.entry_rva] + calls(img.entry_rva)[:2]:
        cs = calls(f)
        for i, t in enumerate(cs):
            if t in exits:
                own = [c for c in cs[:i] if c not in img.stubs and not rw.is_pc_thunk(c) and c in rw.insns]
                if own:
                    return own[-1]
    return None


def main():
    slide = 0
    if '--slide' in sys.argv:
        k = sys.argv.index('--slide'); slide = int(sys.argv[k + 1], 0); del sys.argv[k:k + 2]
    img = MachO(sys.argv[1], slide)
    if '--imports' in sys.argv:
        by = {}
        for n in sorted({n for n in img.stubs.values() if n} | {n for n, _ in img.slots.values()}):
            by.setdefault(img.library_of(n), []).append(n)
        for lib in sorted(by):
            print(f'{lib} ({len(by[lib])}): ' + ' '.join(by[lib]))
        return
    prefix, out = sys.argv[2], sys.argv[3]
    rw = MRewriter(img, prefix)
    rw.discover()
    with open(out, 'w') as f:
        rw.emit(f)
    lo, hi = img.text_range()
    cov = sum(i.size for i in rw.insns.values())
    print(f'{sys.argv[1]}: code {lo:#x}-{hi:#x}, {100 * cov // (hi - lo)}% decoded', ' '.join(f'{k}={v}' for k, v in rw.stats.items()))
    bad = 0
    rw.problems['branch-out-of-code'] = [x for x in rw.problems['branch-out-of-code'] if x not in img.stubs]   # calls to import stubs are bound by name
    for k, v in sorted(rw.problems.items()):
        if not v:
            continue
        print(f'  PROBLEM {k}: {len(v)} e.g. ' + ' '.join(f'{x:#x}' for x in v[:6]))
        bad += len(v)
    print(f'  problems total: {bad}')
    m = find_sdl_main(img, rw)
    c = None if m or img.is_dylib else find_c_main(img, rw)
    print(f'  main: {m:#x} (SDL_main)' if m else f'  main: {c:#x} (main)' if c else f'  main: {img.entry_rva or 0:#x} (entry)')


if __name__ == '__main__':
    main()
