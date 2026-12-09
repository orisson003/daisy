"""Build a 64-bit Windows (PE32+) module into a Mach-O object, ahead of time, or inspect one.

64-bit Windows code is already x86-64, so it is kept byte for byte at fixed addresses. Only these change:
  * relocations are applied for the chosen base at build time;
  * reads of the Windows thread block (gs:[x], a register macOS owns) become a jump to a thunk that fetches this
    thread's block through a macOS thread-specific slot, using only the destination register and no flags.
Any gs access in another form stops the build: it would silently read macOS's own thread data.

  pe64.py inspect <pe>              what the program needs, and whether it can be built
  pe64.py build <pe> <prefix> <out> [--base N] [--no-gs]     writes <out>.s and <out>.flags   (--no-gs: test control)
"""
import struct, sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import packers
from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86 import X86_OP_REG, X86_OP_MEM, X86_REG_GS, X86_REG_INVALID

GSVER = 3
class PE64:
    def __init__(s, path):
        s.b = b = open(path, 'rb').read(); s.path = path
        if b[:2] != b'MZ': raise SystemExit(f'{path}: not a Windows program')
        pe = struct.unpack_from('<I', b, 0x3c)[0]
        if b[pe:pe+4] != b'PE\0\0': raise SystemExit(f'{path}: not a PE file')
        s.machine, n = struct.unpack_from('<HH', b, pe + 4); osz = struct.unpack_from('<H', b, pe + 20)[0]
        o = pe + 24; s.magic = struct.unpack_from('<H', b, o)[0]; s.is64 = s.magic == 0x20b
        s.entry = struct.unpack_from('<I', b, o + 16)[0]
        s.base = struct.unpack_from('<Q', b, o + 24)[0] if s.is64 else struct.unpack_from('<I', b, o + 28)[0]
        s.size, s.hdr = struct.unpack_from('<II', b, o + 56)
        d = o + (112 if s.is64 else 96); s.dirs = [struct.unpack_from('<II', b, d + 8*i) for i in range(16)]
        s.secs = []
        for i in range(n):
            q = o + osz + 40*i; vs, va, rs, rp = struct.unpack_from('<IIII', b, q + 8)
            s.secs.append((b[q:q+8].rstrip(b'\0').decode('latin-1'), va, max(vs, rs), rs, rp, struct.unpack_from('<I', b, q + 36)[0]))
        s.img = bytearray((s.size + 0xfff) & ~0xfff); s.img[:s.hdr] = b[:s.hdr]
        for _, va, _, rs, rp, _ in s.secs:
            k = min(rs, len(s.img) - va); s.img[va:va+k] = b[rp:rp+k]
    def cstr(s, r): return bytes(s.img[r:s.img.index(0, r)]).decode('latin-1')
    def imports(s):
        out, (r, _) = [], s.dirs[1]; w = 8 if s.is64 else 4
        while r and (nm := struct.unpack_from('<I', s.img, r + 12)[0]):
            t = struct.unpack_from('<I', s.img, r)[0] or struct.unpack_from('<I', s.img, r + 16)[0]; i = 0
            while (v := int.from_bytes(s.img[t+i*w:t+i*w+w], 'little')):
                out.append((s.cstr(nm).lower(), '#%d' % (v & 0xffff) if v >> (8*w - 1) else s.cstr(v + 2))); i += 1
            r += 20
        return out
    def functions(s):
        r, n = s.dirs[3]
        return sorted({struct.unpack_from('<II', s.img, r + 12*i) for i in range(n // 12)} - {(0, 0)})
    def iscode(s, sec):
        """Some assemblers mark plain data writable + executable. Such a section is data when it says it holds data, starts no listed function and does not hold the entry."""
        nm, va, vs, rs, rp, ch = sec
        if not ch & 0x20000000: return False
        if ch & 0x40 and ch & 0x80000000 and nm.lower().startswith(('.rodata', '.data', '.rdata')) and not va <= s.entry < va + vs and s.functions() and not any(va <= f[0] < va + vs for f in s.functions()): return False
        return True
    def gs_sites(s):
        """cached by the file's own hash and this code's version"""
        import hashlib, pickle
        # rewritten modules are kept by content, in the user's caches
        c = os.environ.get('DAISY_CACHE') or os.path.expanduser('~/Library/Caches/DAISY'); os.makedirs(c, exist_ok=True); k = f'{c}/{hashlib.sha256(s.b).hexdigest()[:32]}.{GSVER}'
        if os.path.exists(k): g, b, s.tables, s.indirect = pickle.load(open(k, 'rb')); return g, b
        g, b = s.gs_find(); pickle.dump((g, b, getattr(s, 'tables', 0), getattr(s, 'indirect', 0)), open(k + '.t', 'wb')); os.replace(k + '.t', k); return g, b
    def gs_find(s):
        """Every gs: instruction. Listed functions (.pdata) are decoded and any form must be handled. Between them lie leaf
        functions but also data tables, so there only the exact encoding of mov reg, gs:[thread-block offset] counts."""
        md = Cs(CS_ARCH_X86, CS_MODE_64); md.detail = True; md.skipdata = True
        lite = Cs(CS_ARCH_X86, CS_MODE_64); lite.skipdata = True
        good, bad = {}, {}; fs = s.functions(); infn = bytearray(len(s.img))
        for a, e in fs:
            infn[a:e] = b'\1' * (e - a)
            if b'\x65' not in s.img[a:e]: continue
            code = bytes(s.img[a:e])
            for ad, sz, mn_, ops in lite.disasm_lite(code, a):
                if 'gs:' not in ops: continue
                i = next(md.disasm(code[ad-a:ad-a+sz], ad, 1), None)
                if i is None or i.id == 0: continue
                o = i.operands; m = [x for x in o if x.type == X86_OP_MEM and x.mem.segment == X86_REG_GS]
                if not m: continue
                if i.mnemonic in ('mov', 'movabs') and len(o) == 2 and o[0].type == X86_OP_REG and o[0].size in (4, 8) and \
                   m[0].mem.base == X86_REG_INVALID and m[0].mem.index == X86_REG_INVALID and i.size >= 8 and 0 <= m[0].mem.disp < 0x2000:
                    good[i.address] = (i.size, i.reg_name(o[0].reg), o[0].size, m[0].mem.disp)
                elif i.mnemonic == 'mov' and len(o) == 2 and o[0].type == X86_OP_REG and o[0].size == 8 and m[0].mem.base != X86_REG_INVALID and \
                     m[0].mem.index == X86_REG_INVALID and i.size >= 5 and 'sp' not in i.reg_name(m[0].mem.base) and 'ip' not in i.reg_name(m[0].mem.base) and abs(m[0].mem.disp) < 0x10000:
                    good[i.address] = (i.size, i.reg_name(o[0].reg), 8, (i.reg_name(m[0].mem.base), m[0].mem.disp))
                elif i.mnemonic == 'mov' and len(o) == 2 and o[0].type == X86_OP_MEM and o[1].type == X86_OP_REG and o[1].size in (4, 8) and i.size >= 8 and \
                     m[0].mem.base == X86_REG_INVALID and m[0].mem.index == X86_REG_INVALID and 0 <= m[0].mem.disp < 0x2000:
                    good[i.address] = (i.size, i.reg_name(o[1].reg), o[1].size, ('store', m[0].mem.disp))
                elif i.mnemonic[:3] != 'mov' and m[0].mem.base != X86_REG_INVALID: s.tables = getattr(s, 'tables', 0) + 1   # no compiler emits these on the thread block: data
                else: bad[i.address] = f'{i.mnemonic} {i.op_str}'
            # jump tables inside a function decode as nonsense: keep a refusal only when the function's own branches reach it
            here = [x for x in bad if a <= x < e]
            if here:
                seen, work = set(), [a]
                while work:
                    pc = work.pop()
                    while a <= pc < e and pc not in seen:
                        ins = next(md.disasm(bytes(s.img[pc:pc+15]), pc, 1), None)
                        if ins is None or ins.id == 0: break
                        seen.add(pc); mn = ins.mnemonic
                        if mn[0] == 'j' and ins.op_str.startswith('0x'): work.append(int(ins.op_str, 16))
                        if mn == 'jmp' and not ins.op_str.startswith('0x'): s.indirect = getattr(s, 'indirect', 0) + 1
                        if mn in ('jmp', 'ret', 'int3', 'ud2'): break
                        pc += ins.size
                for x in here:
                    if x not in seen: del bad[x]; s.tables = getattr(s, 'tables', 0) + 1
        for _, va, vs, rs, rp, ch in s.secs:
            if not ch & 0x20000000: continue
            t = bytes(s.img[va:va+vs]); k = -1
            while (k := t.find(b'\x65', k + 1)) >= 0:
                q = t[k+1:k+9]; rex = q[0] if len(q) == 8 and 0x40 <= q[0] < 0x50 else 0; q = q[1:] if rex else q[:7]
                if len(q) < 7 or q[0] != 0x8b or q[1] & 0xc7 != 4 or q[2] != 0x25: continue
                disp = struct.unpack('<I', q[3:7])[0]
                if disp > 0x1800 or disp & 3 or va + k in good: continue   # other gs forms in unlisted leaf code are not seen: OPEN
                r = (q[1] >> 3) | ((rex & 4) << 1); w = 8 if rex & 8 else 4
                if infn[va+k]: bad[va+k] = 'hidden from the decoder'
                else: good[va+k] = (9 if rex else 8, (R64 if w == 8 else R32)[r], w, disp)
        return good, bad

R64 = ['rax','rcx','rdx','rbx','rsp','rbp','rsi','rdi'] + ['r%d' % i for i in range(8, 16)]
R32 = ['eax','ecx','edx','ebx','esp','ebp','esi','edi'] + ['r%dd' % i for i in range(8, 16)]

def thunk_based(reg, base, disp, at, slot, back):
    """mov reg, gs:[base + disp]: a scratch register is saved on the stack; no flags change"""
    d = R64.index(reg); w = base in R64; b = (R64 if w else R32).index(base); s = 1 if 1 not in (d, b) else 2 if 2 not in (d, b) else 3
    c = bytearray([0x50 | s, 0x48, 0x8b, s << 3 | 5]) + struct.pack('<i', slot - (at + 8)) + bytes([0x65, 0x48, 0x8b, s << 3 | s])
    c += bytes([0x40 | (8 if w else 0) | (d >> 3) << 2 | b >> 3, 0x8d, 0x80 | (d & 7) << 3 | b & 7]) + (b'\x24' if b & 7 == 4 else b'') + struct.pack('<i', disp)
    c += bytes([0x48 | (d >> 3) << 2 | (d >> 3) << 1, 0x8b, (d & 7) << 3 | 4, (d & 7) << 3 | s, 0x58 | s])
    return bytes(c + b'\xe9' + struct.pack('<i', back - (at + len(c) + 5)))

def thunk_store(reg, size, disp, at, slot, back):
    """mov gs:[disp], reg"""
    d = (R64 if size == 8 else R32).index(reg); s = 0 if d != 0 else 1
    if d == 4: raise SystemExit('gs store of the stack pointer')
    c = bytearray([0x50 | s, 0x48, 0x8b, s << 3 | 5]) + struct.pack('<i', slot - (at + 8)) + bytes([0x65, 0x48, 0x8b, s << 3 | s])
    c += bytes([0x40 | (8 if size == 8 else 0) | (d >> 3) << 2, 0x89, 0x80 | (d & 7) << 3 | s]) + struct.pack('<i', disp) + bytes([0x58 | s])
    return bytes(c + b'\xe9' + struct.pack('<i', back - (at + len(c) + 5)))

def thunk(reg, size, disp, at, slot, back):
    if isinstance(disp, tuple) and disp[0] == 'store': return thunk_store(reg, size, disp[1], at, slot, back)
    if isinstance(disp, tuple): return thunk_based(reg, disp[0], disp[1], at, slot, back)
    n = (R64 if size == 8 else R32).index(reg); hi, lo = n >> 3, n & 7
    c = bytearray()
    c += bytes([0x48 | hi << 2, 0x8b, lo << 3 | 5]) + struct.pack('<i', slot - (at + 7))          # mov r, [rip+slot]
    c += bytes([0x65, 0x48 | hi << 2 | hi, 0x8b])                                                 # mov r, gs:[r]
    c += bytes([lo << 3 | 4, 0x20 | lo]) if lo == 4 else (bytes([0x40 | lo << 3 | lo, 0]) if lo == 5 else bytes([lo << 3 | lo]))
    if size == 8: c += bytes([0x48 | hi << 2 | hi])
    elif hi: c += bytes([0x45])
    c += bytes([0x8b, 0x80 | lo << 3 | lo]) + (bytes([0x24]) if lo == 4 else b'') + struct.pack('<i', disp)  # mov r, [r+disp]
    c += b'\xe9' + struct.pack('<i', back - (at + len(c) + 5))
    return bytes(c)

def build(path, pfx, out, base=None, nogs=False, tables_ok=False, one_segment=False, late=False):
    p = PE64(path)
    if not p.is64 or p.machine != 0x8664: raise SystemExit(f'{path}: not a 64-bit x86 program')
    base = base or p.base; delta = base - p.base; nrel = 0
    if delta:
        r, n = p.dirs[5]; end = r + n
        o_ = struct.unpack_from('<I', p.b, 60)[0]
        # an empty table is fine when the file does not say its relocations were taken out: it has no fixed addresses
        if not n and struct.unpack_from('<H', p.b, o_ + 22)[0] & 1 and any(p.iscode(x) for x in p.secs): raise SystemExit(f'{path}: no relocations, cannot move')
        if not n: end = r
        while r < end:
            pg, sz = struct.unpack_from('<II', p.img, r)
            if not sz: break
            for i in range((sz - 8) // 2):
                e = struct.unpack_from('<H', p.img, r + 8 + 2*i)[0]; t, a = e >> 12, pg + (e & 0xfff)
                if t == 10: struct.pack_into('<Q', p.img, a, struct.unpack_from('<Q', p.img, a)[0] + delta & 2**64 - 1); nrel += 1
                elif t: raise SystemExit(f'{path}: relocation type {t}')
            r += sz
    good, bad = p.gs_sites()
    if bad and not nogs: raise SystemExit(f'{path}: {len(bad)} gs accesses not handled, e.g. ' + '; '.join(f'{a:#x} {t}' for a, t in list(bad.items())[:4]))
    # functions with jump tables cannot be fully walked: dropping a refusal there is a judgement the person building makes
    if getattr(p, 'tables', 0) and getattr(p, 'indirect', 0) and not tables_ok: raise SystemExit(f'{path}: {p.tables} gs-looking byte runs sit in functions with jump tables; check them, then pass --tables-ok')
    if getattr(p, 'tables', 0): print(f'  note: {p.tables} gs-looking byte runs taken as jump-table data')
    tr = len(p.img); slot, code = tr, bytearray(16); cs = tr + 0x1000
    tc = bytearray()
    for a, (sz, reg, w, disp) in sorted(good.items()):
        if nogs: break
        at = cs + len(tc); tc += thunk(reg, w, disp, at, slot, a + sz); tc += b'\xcc' * (-len(tc) % 16)
        p.img[a:a+sz] = b'\xe9' + struct.pack('<i', at - (a + 5)) + b'\x90' * (sz - 5)
    parts = [('h', 0, (p.hdr + 0xfff) & ~0xfff, 'rw')]
    for i, (nm, va, vs, rs, rp, ch) in enumerate(p.secs):
        parts.append((str(i), va, (vs + 0xfff) & ~0xfff, 'rx' if p.iscode(p.secs[i]) else 'rw'))
        if p.iscode(p.secs[i]) and ch & 0x80000000:
            why = packers.stop_message(path)
            raise SystemExit(why or f'{path}: section {nm} is both writable and executable (self-modifying or packed)')
    parts += [('s', slot, 0x1000, 'rw'), ('t', cs, (max(len(tc), 1) + 0xfff) & ~0xfff, 'rx')]
    # neighbours with the same protection become one segment: the Mac linker allows 255 in a program
    parts.sort(key=lambda q: q[1]); merged = []
    for k, va, n, prot in parts:
        if merged and merged[-1][3] == prot: merged[-1] = (merged[-1][0], merged[-1][1], va + n - merged[-1][1], prot)
        else: merged.append((k, va, n, prot))
    parts = merged
    if one_segment and len(parts) > 1:
        # a program with very many libraries (Audacity: 87) needs more than the 255 sections a Mac program may have
        # (ld asserts "x < 256"), so each library becomes one writable and executable segment
        parts = [(parts[0][0], parts[0][1], parts[-1][1] + parts[-1][2] - parts[0][1], 'rwx')]
    full = bytes(p.img) + b'\0' * 0x1000 + bytes(tc) + b'\0' * 0x1000
    full += b'\0' * (-len(full) % 0x1000)
    flags = []
    if not pfx.isidentifier() or not pfx.isascii():
        raise SystemExit(f'symbol prefix must be a plain identifier: {pfx!r}')
    if any(c in out for c in '"\\\n\r'):
        raise SystemExit(f'output path has a character the assembler cannot quote: {out!r}')
    with open(out + '.s', 'w') as f:
        if late:
            # kept as data and copied to its address at start (w64/loader.c map_late): no section of its own
            st = parts[0][1]; ln = parts[-1][1] + parts[-1][2] - st; bin_ = f'{out}.late.bin'
            d = full[st:st+ln]; open(bin_, 'wb').write(d + b'\0' * (ln - len(d)))
            f.write(f'.section __DATA,__w64late\n.p2align 12\n_{pfx}_late:\n.incbin "{bin_}"\n'
                    f'.section __DATA,__const\n.p2align 3\n.globl _{pfx}_lt\n_{pfx}_lt:\n.quad _{pfx}_mod, _{pfx}_late, {st:#x}, {ln:#x}\n')
            parts = []
        for k, va, n, prot in parts:
            seg = f'__W{pfx[:8]}{k}'; bin_ = f'{out}.{k}.bin'
            d = full[va:va+n]; open(bin_, 'wb').write(d + b'\0' * (n - len(d)))
            f.write(f'.section {seg},__w,regular{",pure_instructions" if "x" in prot else ""}\n.p2align 12\n.globl _{pfx}_{k}\n_{pfx}_{k}:\n.incbin "{bin_}"\n')
            flags += [f'-Wl,-segaddr,{seg},{base+va:#x}', f'-Wl,-segprot,{seg},{"rwx" if "x" in prot else prot},{prot}']
        f.write('.section __DATA,__const\n.p2align 3\n.globl _%s_mod\n_%s_mod:\n.quad %#x, %#x, %#x, %#x\n' % (pfx, pfx, base, p.size, p.entry, base + slot))
        # the DLL name goes in as bytes, never inside quotes: a file name may hold any character, and a quote
        # or newline in it would otherwise become assembler input
        nm = os.path.basename(path).lower().encode('utf-8', 'surrogateescape') + b'\0'
        f.write('.byte %s\n' % ', '.join(str(c) for c in nm))
    open(out + '.flags', 'w').write('\n'.join(flags) + '\n')
    print(f'{os.path.basename(path)}: base {base:#x}, {len(p.functions())} functions, {nrel} relocations, {0 if nogs else len(good)} gs sites rewritten, {len(bad)} refused')

# Detection only (packers.py). A protected program is reported and refused; nothing here removes or works around protection.
APIS = {'d3d9': 'Direct3D 9', 'd3d10': 'Direct3D 10', 'd3d11': 'Direct3D 11', 'd3d12': 'Direct3D 12', 'dxgi': 'DXGI', 'vulkan-1': 'Vulkan',
        'opengl32': 'OpenGL', 'dsound': 'DirectSound', 'xaudio2_8': 'XAudio2', 'xaudio2_9': 'XAudio2', 'dinput8': 'DirectInput', 'xinput1_3': 'XInput',
        'xinput1_4': 'XInput', 'mfplat': 'Media Foundation', 'steam_api64': 'Steam', 'steam_api': 'Steam', 'bink2w64': 'Bink'}
def entropy(d):
    import math, collections
    n = len(d); return -sum(c/n * math.log2(c/n) for c in collections.Counter(d).values()) if n else 0
def inspect(path):
    p = PE64(path); im = p.imports(); dl = sorted({d for d, _ in im}); stop, warn = [], []
    print(f'{os.path.basename(path)}: {"64" if p.is64 else "32"}-bit, machine {p.machine:#x}, {len(p.b)>>10} KB, {len(im)} imports from {len(dl)} DLLs')
    print('  uses: ' + (', '.join(sorted({APIS[d[:-4]] for d in dl if d[:-4] in APIS})) or 'no known graphics/sound API in its import table'))
    if p.dirs[14][1]: stop.append('.NET program: code is made at run time')
    for kind, name, why in packers.identify(path):
        if kind == 'unpack': warn.append(f'packed with {name} ({why}): unpacked with upx -d before the rewrite')
        else: stop.append(f'{name} ({why})' if kind != 'unreadable' else why)
    for nm, va, vs, rs, rp, ch in p.secs:
        if p.iscode((nm, va, vs, rs, rp, ch)):
            e = entropy(p.b[rp:rp+rs])
            if rs > 4096 and e > 7.6: stop.append(f'code section {nm} looks encrypted or packed (entropy {e:.2f} of 8)')
            if ch & 0x80000000: stop.append(f'section {nm} is writable and executable')
    if p.is64 and p.machine == 0x8664:
        g, b = p.gs_sites(); print(f'  {len(p.functions())} functions listed, {len(g)} gs sites handled, {len(b)} not')
        if b: warn.append('gs forms to add: ' + '; '.join(sorted(set(b.values()))[:5]))
    if p.dirs[13][1]: warn.append('has delay-loaded DLLs')
    for x in warn: print('  note: ' + x)
    print('  verdict: ' + ('REFUSED - ' + '; '.join(stop) if stop else 'no known blocker in the file itself (missing Windows functions are listed at build)'))

if __name__ == '__main__':
    a = sys.argv[1:]
    if a[:1] == ['inspect']: [inspect(x) for x in a[1:]]
    elif a[:1] == ['build']:
        build(a[1], a[2], a[3], int(a[a.index('--base')+1], 0) if '--base' in a else None, '--no-gs' in a, '--tables-ok' in a)
    else: raise SystemExit(__doc__)
