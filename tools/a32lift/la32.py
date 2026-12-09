"""la32.py: 32-bit ARM Linux code (A32 and Thumb-2, VFPv3) -> C over a guest register file (docs/LINUX.md 8d).

A 32-bit ARM Linux program (armhf or armel, EM_ARM) cannot run on a Mac as it is: Apple silicon has no AArch32 state
and Intel Macs no ARM at all. Every instruction is rewritten at build time into C over a register file in memory
(cpu_t, linux/lr32_cpu.h) and compiled by clang for the Mac's processor; nothing is interpreted or translated while
the program runs. Its memory is the 4 GB guest window the i386 route uses (guest address x is pe2_mem + x).

Code is cut into blocks (one C function each, from one entry to the next control transfer or the next entry). A block
loads the registers it uses from cpu_t, runs, stores the ones it wrote, and leaves by a guaranteed tail call
(musttail) to the next block or to lr32_go, the dispatcher, so the host stack never grows with the guest's calls.
Entries are the entry point, function symbols (bit 0 says Thumb), .ARM.exidx function starts, relocation targets,
return addresses, branch targets, switch tables (tbb/tbh, ldr pc table, add pc table), and every instruction of a
function holding a jump no table explains. A block key is the address with bit 0 set for Thumb, as an interworking
branch (bx, blx, ldr pc, pop {pc}) carries it, so the dispatcher looks up exactly what the program jumps to.

Only three things leave the program: svc #0 (lr32_svc: the ARM EABI system call with its number in r7), the thread
pointer (mrc p15, 0, rN, c13, c0, 3 reads cpu_t.tp; set_tls writes it) and the kernel's user helpers at 0xffff0fxx
(lr32_go answers them). An instruction this file does not carry becomes lr32_unlifted at that address (named in the
build log and at run time): NEON (Advanced SIMD) is one, and AT_HWCAP does not offer NEON, so glibc picks its VFP
variants."""
import sys; sys.dont_write_bytecode = True
import bisect, os, re, struct
from collections import defaultdict
from types import SimpleNamespace

import capstone
from capstone import arm_const as A

RN = {f'r{k}': k for k in range(16)}
RN.update(sb=9, sl=10, fp=11, ip=12, sp=13, lr=14, pc=15)
# capstone's condition codes -> C over the flag locals
COND = {A.ARM_CC_EQ: 'fZ', A.ARM_CC_NE: '!fZ', A.ARM_CC_HS: 'fC', A.ARM_CC_LO: '!fC', A.ARM_CC_MI: 'fN',
        A.ARM_CC_PL: '!fN', A.ARM_CC_VS: 'fV', A.ARM_CC_VC: '!fV', A.ARM_CC_HI: '(fC && !fZ)', A.ARM_CC_LS: '(!fC || fZ)',
        A.ARM_CC_GE: '(fN == fV)', A.ARM_CC_LT: '(fN != fV)', A.ARM_CC_GT: '(!fZ && fN == fV)', A.ARM_CC_LE: '(fZ || fN != fV)'}
# capstone shift types -> lr_sh's (0 lsl, 1 lsr, 2 asr, 3 ror, 4 rrx); the *_REG kinds take the amount from a register
SHIFT = {A.ARM_SFT_LSL: 0, A.ARM_SFT_LSR: 1, A.ARM_SFT_ASR: 2, A.ARM_SFT_ROR: 3, A.ARM_SFT_RRX: 4}
SHIFT_REG = {A.ARM_SFT_LSL_REG: 0, A.ARM_SFT_LSR_REG: 1, A.ARM_SFT_ASR_REG: 2, A.ARM_SFT_ROR_REG: 3, A.ARM_SFT_RRX_REG: 4}
LOGIC = {'and': '&', 'eor': '^', 'orr': '|', 'bic': '& ~', 'orn': '| ~', 'tst': '&', 'teq': '^'}
ARITH = {'add', 'adc', 'sub', 'sbc', 'rsb', 'rsc', 'cmp', 'cmn', 'addw', 'subw'}
# loads and stores; the unprivileged forms (ldrt...) are the same thing in user mode
LDST = {n: n for n in ('ldr', 'ldrb', 'ldrh', 'ldrsb', 'ldrsh', 'str', 'strb', 'strh')}
LDST.update({n + 't': n for n in LDST})
NOPS = {'nop', 'yield', 'wfe', 'wfi', 'sev', 'pld', 'pldw', 'pli', 'dbg', 'it', 'hint'}
BARRIERS = {'dmb', 'dsb', 'isb'}
# the kernel's user helpers (Documentation/arm/kernel_user_helpers.rst): lr32_go answers a branch to them
KUSER = {0xffff0fa0: 'memory_barrier', 0xffff0fc0: 'cmpxchg', 0xffff0fe0: 'get_tls', 0xffff0f60: 'cmpxchg64'}
STUB_BASE = 0xffff0000        # linux/lx32.h LX32_STUB_BASE: the sigreturn stubs (never memory)
PER_FILE = 1500               # blocks per generated C file


CCNAME = {A.ARM_CC_EQ: 'eq', A.ARM_CC_NE: 'ne', A.ARM_CC_HS: 'hs', A.ARM_CC_LO: 'lo', A.ARM_CC_MI: 'mi', A.ARM_CC_PL: 'pl',
          A.ARM_CC_VS: 'vs', A.ARM_CC_VC: 'vc', A.ARM_CC_HI: 'hi', A.ARM_CC_LS: 'ls', A.ARM_CC_GE: 'ge', A.ARM_CC_LT: 'lt',
          A.ARM_CC_GT: 'gt', A.ARM_CC_LE: 'le'}


def vbase(i):
    """a VFP instruction's name from its mnemonic (capstone's insn_name keeps VFPv2 names: fmdhr for vmov.32 d0[1], r1,
    fconstd for vmov.f64 d0, #1.0): the part before the data type, without the condition when it has one"""
    m = i.mnemonic.split('.')[0]
    cc = CCNAME.get(i.cc)
    if cc and m.endswith(cc): m = m[:-2]
    elif i.cc == A.ARM_CC_HS and m.endswith('cs'): m = m[:-2]
    elif i.cc == A.ARM_CC_LO and m.endswith('cc'): m = m[:-2]
    return m


def sets_flags(i):
    """the instruction writes NZCV (its S bit): read from the mnemonic UAL prints, adds/subs/movs..., or the plain name inside
    an IT block, which does not. Not capstone's update_flags: capstone 5 sets it for Thumb-2 adc.w and sbc.w whose S bit is
    clear (libgcc's division ladder then took its next it hs on the wrong carry, and ld.so's symbol lookups got wrong hash
    buckets)"""
    m = i.mnemonic.split('.')[0]
    base = i.insn_name()
    if base == 'movs': base = 'mov'
    return m.startswith(base + 's')


DP = {'and', 'eor', 'sub', 'rsb', 'add', 'adc', 'sbc', 'rsc', 'tst', 'teq', 'cmp', 'cmn', 'orr', 'mov', 'bic', 'mvn'}


class _Rot:
    """an A32 instruction whose modified immediate capstone printed as the encoding's two parts, value and rotation
    (lld's ARM PLT entries: add ip, pc, #0, #12; add ip, ip, #32, #20, meaning 32 ror 20 = 0x20000): its operands with the
    two as the one value they mean, everything else the instruction's own. Taking only the first part made every PLT
    entry load its GOT slot from the wrong address (the glibc proof jumped to 0 from _start's call to
    __libc_start_main)."""

    def __init__(self, i):
        self._i = i
        ops = list(i.operands); v, r = ops[-2].imm & 0xffffffff, ops[-1].imm & 31
        val = ((v >> r) | (v << (32 - r))) & 0xffffffff if r else v
        ops[-2:] = [SimpleNamespace(type=A.ARM_OP_IMM, imm=val, subtracted=False, reg=0, vector_index=-1,
                                    shift=SimpleNamespace(type=0, value=0))]
        self.operands = ops

    def __getattr__(self, n):
        return getattr(self._i, n)


def norm(i, thumb):
    """i, or i with a printed rotation folded into its immediate (A32 data processing only: Thumb prints the value)"""
    if thumb: return i
    ops = i.operands
    if len(ops) >= 3 and ops[-1].type == A.ARM_OP_IMM and ops[-2].type == A.ARM_OP_IMM and i.insn_name() in DP: return _Rot(i)
    return i


class Unlifted(Exception):
    pass


def key(addr, thumb):
    # capstone gives a branch target as a signed number: 0xe0001234 comes back negative (the kit's slots are up there)
    return (addr & 0xfffffffe) | (1 if thumb else 0)


def fname(k):
    return f'B{k & ~1:08x}{"t" if k & 1 else "a"}'


class Src:
    """what the lifter reads: chunks [(guest address, bytes)], code ranges [(lo, hi)], seeds {key}, unknown-mode seeds
    {address} (an .ARM.exidx start), mapping symbols [(address, 'a'|'t'|'d')] and function ranges [(lo, hi)]"""

    def __init__(self, chunks, code, seeds, loose=(), maps=(), funcs=(), ptrs=()):
        self.chunks = sorted(chunks); self.code = sorted(code); self.seeds = set(seeds); self.loose = set(loose)
        self.maps = sorted(maps); self.funcs = sorted(funcs); self.ptrs = set(ptrs)   # ptrs: data words into code


class Disc:
    """recursive descent over both instruction sets from every seed; switch tables read; the mode of each block known"""

    def __init__(self, src):
        self.src = src
        self.cs = {False: capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_ARM),
                   True: capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB)}
        for c in self.cs.values(): c.detail = True
        self.size = {}                      # key -> instruction size (decoded instructions)
        self.stop = set()                   # keys after which flow does not fall through
        self.entries = set()
        self.problems = defaultdict(list)
        self.undec_mode = {}                # undecodable address -> 1 Thumb, 0 ARM (the mode the run that reached it was in)
        self.itshadow = set()               # keys inside an IT block (never a block start)
        self.mapk = [a for a, _ in src.maps]
        self.cands, self.unexplained = set(), []   # computed code addresses; jumps no table explains
        self.datab = set()                  # halfword addresses known to be data inside code: switch tables, literals
        self.starts = set()                 # known starts of functions: seeds, exidx starts, call targets, computed

    # ---------------------------------------------------------------- memory
    def read(self, a, n):
        k = bisect.bisect_right(self.src.chunks, (a, b'\xff' * 0)) - 1
        for lo, b in self.src.chunks[max(0, k - 1):k + 2]:
            if lo <= a < lo + len(b): return bytes(b[a - lo:a - lo + n])
        return b''

    def u32(self, a):
        b = self.read(a, 4)
        return struct.unpack('<I', b)[0] if len(b) == 4 else None

    def in_code(self, a):
        k = bisect.bisect_right(self.src.code, (a, 0xffffffff)) - 1
        return k >= 0 and self.src.code[k][0] <= a < self.src.code[k][1]

    def is_data(self, a):
        """a mapping symbol says a is data ($d)"""
        k = bisect.bisect_right(self.mapk, a) - 1
        return k >= 0 and self.src.maps[k][1] == 'd'

    def mode_at(self, a, default):
        k = bisect.bisect_right(self.mapk, a) - 1
        if k >= 0 and self.src.maps[k][1] in 'at': return self.src.maps[k][1] == 't'
        return default

    # ---------------------------------------------------------------- decoding
    def run(self, a, thumb, limit=None):
        """decode straight-line code from a; yields capstone instructions (one disasm call: the IT state is kept)"""
        end = limit
        if end is None:
            k = bisect.bisect_right(self.src.code, (a, 0xffffffff)) - 1
            end = self.src.code[k][1] if k >= 0 else a
        buf = self.read(a, max(0, min(end - a, 1 << 16)))
        return self.cs[thumb].disasm(buf, a)

    def discover(self):
        work = [s for s in self.src.seeds]
        # an .ARM.exidx start says no mode: the mapping symbols say it, else the mode most functions have
        majority = sum(s & 1 for s in self.src.seeds) * 2 >= max(1, len(self.src.seeds))
        for a in self.src.loose:
            # a mode-less start (stripped libraries have no mapping symbols; glibc's assembly is ARM inside Thumb
            # code): the mode the mapping symbols or most functions say, unless that does not decode as code
            m = self.mode_at(a, None)
            if m is None:
                m = majority if self.plausible(a, majority) else (not majority) if self.plausible(a, not majority) else None
            if m is None: self.problems['exidx start that decodes as neither ARM nor Thumb'].append(a); continue
            work.append(key(a, m))
        self.entries.update(work)
        self.starts.update(work)
        for v in self.src.ptrs: self.cand(v, False)   # data words that point into code: entries when they decode as code
        seen = set()

        def drain():
            while work:
                k = work.pop()
                if k in seen: continue
                seen.add(k)
                a, t = k & ~1, bool(k & 1)
                if not self.in_code(a) or self.is_data(a): self.entries.discard(k); continue
                self.walk(a, t, work)
        drain()
        swept = set()
        for _ in range(16):
            # code addresses computed in code just found, and every instruction of the code around a jump no table
            # explains (sweep), lead to more code: walked like any other entry, until nothing new turns up
            new = self.cands - seen
            self.starts |= self.cands
            for u in list(self.unexplained):
                if u in swept: continue
                swept.add(u); new |= set(self.sweep(*u)) - seen
            if not new: break
            work.extend(new); self.entries.update(k for k in new if k not in self.itshadow); drain()
        self.entries = {e for e in self.entries if e in self.size and e not in self.itshadow}
        self.stats = dict(seeds=len(self.src.seeds) + len(self.src.loose), computed=len(self.unexplained), candidates=len(self.cands))

    def walk(self, a, t, work):
        it_left, lits, n_ok, last = 0, {}, 0, a
        for i in self.run(a, t):
            i = norm(i, t)
            k = key(i.address, t)
            if k in self.size and i.address != a: return           # joins code already decoded from here on
            self.size[k] = i.size; n_ok += 1; last = i.address + i.size
            if it_left: self.itshadow.add(k); it_left -= 1
            nm = i.insn_name()
            if nm == 'it':
                it_left = len(i.mnemonic) - 1   # it, itt, ite, ittt...: 1 + the letters after "it"
            nxt = key(i.address + i.size, t)
            flow = self.flow(i, t, nm, lits)
            for tgt in flow['targets']:
                if self.in_code(tgt & ~1): work.append(tgt); self.entries.add(tgt)
            if flow['svc'] or (flow['call'] and self.plausible(i.address + i.size, t)):
                # after a call to a function that never returns (abort, __assert_fail) a literal pool often follows:
                # its words are not a return address
                self.entries.add(nxt); work.append(nxt)
            if flow['cond_exit']:
                self.entries.add(nxt)
            if flow['stop']:
                self.stop.add(k); return
            if self.is_data(i.address + i.size): return
        # the run ended without a stop: the next bytes did not decode, or the 64 KB read ended (go on from there)
        if self.in_code(last) and not self.is_data(last):
            if n_ok and last - a >= (1 << 16) - 4: work.append(key(last, t))
            else: self.problems['undecodable'].append(last); self.undec_mode[last] = 1 if t else 0

    def pcval(self, i, t):
        return i.address + (4 if t else 8)

    def flow(self, i, t, nm, lits):
        """where control can go after i: targets (keys), whether it falls through, calls and svc"""
        ops = i.operands
        cond = i.cc not in (A.ARM_CC_AL, A.ARM_CC_INVALID)
        out = dict(targets=[], stop=False, call=False, svc=False, cond_exit=False)
        writes_pc = self.writes_pc(i, nm)
        if nm in ('b', 'cbz', 'cbnz'):
            imm = next(o.imm for o in ops if o.type == A.ARM_OP_IMM)
            out['targets'].append(key(imm, t))
            out['stop'] = not cond and nm == 'b'; out['cond_exit'] = cond or nm != 'b'
        elif nm in ('bl', 'blx'):
            if ops and ops[0].type == A.ARM_OP_IMM:
                tt = (not t) if nm == 'blx' else t
                out['targets'].append(key(ops[0].imm, tt)); self.starts.add(key(ops[0].imm, tt))
            out['call'] = True
        elif nm == 'svc':
            out['svc'] = True
        elif nm == 'bx' and ops and ops[0].type == A.ARM_OP_REG and i.reg_name(ops[0].reg) == 'pc':
            # bx pc: to ARM at the next word (Thumb: Align(pc, 4) - a linker's Thumb-to-ARM veneer); a known target
            out['targets'].append(key(self.pcval(i, t) & ~3, False)); out['stop'] = not cond; out['cond_exit'] = cond
        elif nm in ('tbb', 'tbh'):
            out['targets'] += self.tb_table(i, nm, self.bound(i, ops[0].mem.index, lits)); out['stop'] = not cond
        elif nm in ('udf', 'bkpt'):
            out['stop'] = True
        elif writes_pc:
            ix = ops[1].mem.index if nm == 'ldr' and len(ops) > 1 and ops[1].type == A.ARM_OP_MEM else ops[2].reg if len(ops) > 2 and ops[2].type == A.ARM_OP_REG else 0
            rel = self.rel_jump(i, nm, ops, lits)
            if rel: out['targets'] += self.rel_table(rel[0], self.bound(i, rel[1], lits), t, nm == 'bx')
            else: out['targets'] += self.pc_table(i, t, nm, self.bound(i, ix, lits))
            out['stop'] = not cond; out['cond_exit'] = cond
            if not out['targets'] and nm in ('bx', 'mov', 'add', 'ldr') and not self.is_return(i, nm):
                self.unexplained.append((i.address, t))
        if nm == 'cmp' and len(ops) == 2 and ops[1].type == A.ARM_OP_IMM: lits['cmp'] = (ops[0].reg, ops[1].imm)
        self.track_rel(i, t, nm, ops, lits)
        for o in ops:                           # a literal the code loads (ldr, ldrd, vldr [pc, #d]) is data
            if o.type == A.ARM_OP_MEM and i.reg_name(o.mem.base) == 'pc' and not o.mem.index:
                lit = ((self.pcval(i, t) & ~3) + o.mem.disp) & 0xffffffff
                # its own size: a word load marks 4 bytes (8 swallowed the first instruction after a pool: ld.so's
                # _dl_fini starts right after one); ldrd and a d-register vldr 8; byte and halfword loads 2
                n = 8 if nm == 'ldrd' or (nm.startswith('vldr') and i.reg_name(ops[0].reg).startswith('d')) else 4 if nm in ('ldr', 'vldr') else 2
                self.datab.update(range(lit & ~1, lit + n, 2))
        self.track_vals(i, t, nm, ops, lits, out)
        if ops and ops[0].type == A.ARM_OP_REG and ops[0].reg in lits and nm not in ('add', 'movt', 'ldr', 'mov', 'cmp'):
            lits.pop(ops[0].reg)                    # overwritten: what it held is no longer the literal
        # literal and movw/movt pairs that make a code address (a callback, a static function passed by pointer)
        if nm == 'ldr' and len(ops) == 2 and ops[1].type == A.ARM_OP_MEM and i.reg_name(ops[1].mem.base) == 'pc' and not ops[1].mem.index:
            v = self.u32(((self.pcval(i, t) & ~3) + ops[1].mem.disp) & 0xffffffff)
            if v is not None: lits[ops[0].reg] = v; self.cand(v, t)
        elif nm == 'add' and len(ops) >= 2 and any(o.type == A.ARM_OP_REG and i.reg_name(o.reg) == 'pc' for o in ops[1:]) and ops[0].reg in lits:
            self.cand((lits.pop(ops[0].reg) + self.pcval(i, t)) & 0xffffffff, t)
        elif nm == 'mov' and len(ops) == 2 and ops[1].type == A.ARM_OP_IMM and i.mnemonic.startswith('movw'):
            lits[ops[0].reg] = ops[1].imm & 0xffff
        elif nm == 'movt' and ops[0].reg in lits:
            # an absolute address (non-PIC), or an offset an `add rX, pc` that follows turns into one (armv7 PIC:
            # movw/movt of sym - (.LPIC + 4), then add rX, pc): kept for that add, and tried as an address now
            v = (lits[ops[0].reg] & 0xffff) | (ops[1].imm & 0xffff) << 16
            lits[ops[0].reg] = v; self.cand(v, t)
        elif nm == 'adr' and len(ops) == 2 and ops[1].type == A.ARM_OP_IMM:
            self.cand(((self.pcval(i, t) & ~3) + (-ops[1].imm if ops[1].subtracted else ops[1].imm)) & 0xffffffff, t)
        elif nm == 'add' and not t and len(ops) == 3 and ops[1].type == A.ARM_OP_REG and i.reg_name(ops[1].reg) == 'pc' \
                and ops[2].type == A.ARM_OP_IMM:
            self.cand((self.pcval(i, t) + ops[2].imm) & 0xffffffff, t)        # ARM's adr
        return out

    def track_vals(self, i, t, nm, ops, lits, out):
        """registers whose value the code makes from constants (a literal, adr, add rX, pc, movw/movt, and mov/add/sub of
        known values), ('v', reg) in lits; every value made that lands in code is a candidate. That finds addresses made
        relative to a GOT the code computed first (ld.so's ARM _start: ldr sl, [pc]; add r6, pc, #d; add sl, sl, r6;
        ldr r0, [pc]; add r0, sl, r0 is _dl_fini, handed to the program as rtld_fini and called at exit). A call drops the
        registers it may change (r0-r3, ip, lr); any other write drops the register written."""
        R = lambda o: o.reg if o.type == A.ARM_OP_REG else None
        def val(o):
            if o.type == A.ARM_OP_IMM: return o.imm & 0xffffffff
            if o.type == A.ARM_OP_REG and not (o.shift.type not in (A.ARM_SFT_INVALID, 0) and o.shift.value):
                if i.reg_name(o.reg) == 'pc': return self.pcval(i, t) & 0xffffffff
                return lits.get(('v', o.reg))
            return None
        d = R(ops[0]) if ops else None
        v = None
        if nm == 'ldr' and len(ops) == 2 and ops[1].type == A.ARM_OP_MEM and i.reg_name(ops[1].mem.base) == 'pc' and not ops[1].mem.index:
            v = self.u32(((self.pcval(i, t) & ~3) + ops[1].mem.disp) & 0xffffffff)
        elif nm == 'adr' and len(ops) == 2 and ops[1].type == A.ARM_OP_IMM:
            v = ((self.pcval(i, t) & ~3) + (-ops[1].imm if ops[1].subtracted else ops[1].imm)) & 0xffffffff
        elif nm == 'mov' and len(ops) == 2 and i.mnemonic.startswith('movw') and ops[1].type == A.ARM_OP_IMM:
            v = ops[1].imm & 0xffff
        elif nm == 'movt' and ('v', d) in lits:
            v = (lits[('v', d)] & 0xffff) | (ops[1].imm & 0xffff) << 16
        elif nm == 'mov' and len(ops) == 2 and ops[1].type == A.ARM_OP_REG:
            v = val(ops[1])
        elif nm in ('add', 'sub') and d is not None and i.reg_name(d) != 'pc':
            xs = [val(o) for o in ops[1:]] if len(ops) == 3 else [val(ops[0]), val(ops[1])] if len(ops) == 2 else [None]
            if all(x is not None for x in xs) and len(xs) == 2:
                v = (xs[0] + xs[1] if nm == 'add' else xs[0] - xs[1]) & 0xffffffff
                if t and nm == 'add' and any(o.type == A.ARM_OP_REG and i.reg_name(o.reg) == 'pc' for o in ops[1:]) and len(ops) == 3 \
                        and ops[2].type == A.ARM_OP_IMM:
                    v = ((self.pcval(i, t) & ~3) + ops[2].imm) & 0xffffffff          # Thumb add rX, pc, #imm: Align(pc, 4)
        if out.get('call'):
            for r in [k for k in lits if isinstance(k, tuple) and k[0] == 'v' and i.reg_name(k[1]) in ('r0', 'r1', 'r2', 'r3', 'ip', 'lr')]: lits.pop(r)
        if d is not None and nm not in ('cmp', 'cmn', 'tst', 'teq', 'str', 'strb', 'strh', 'strd', 'push', 'stm', 'stmdb', 'stmib', 'stmda'):
            if v is None: lits.pop(('v', d), None)
            else:
                lits[('v', d)] = v; self.cand(v, t)

    def cand(self, v, t):
        """a computed address: an entry when it is code (bit 0: Thumb; even: ARM only where ARM code is known) and
        decodes as code there (an address of data inside .text is computed the same way)"""
        v &= 0xffffffff
        if not self.in_code(v & ~1) or self.is_data(v & ~1): return
        # bit 0 says Thumb; an even address is ARM code (ld.so's Thumb C puts the ARM assembly _dl_runtime_resolve into
        # GOT[2] and its TLS descriptor resolvers into descriptors this way) when the mapping symbols do not say data and
        # it decodes as ARM code: an address of data inside .text is computed the same way and does not
        if v & 1: k = key(v, True)
        elif v & 3 == 0 and self.mode_at(v, None) is not True: k = key(v, False)
        else: return
        if self.plausible(k & ~1, bool(k & 1)): self.cands.add(k)

    BOGUS = {'cdp', 'cdp2', 'ldc', 'ldc2', 'ldcl', 'ldc2l', 'stc', 'stc2', 'stcl', 'stc2l', 'mcrr', 'mcrr2', 'mrrc', 'mrrc2',
             'bxns', 'blxns', 'sg', 'hvc', 'smc', 'srs', 'rfe', 'cps', 'setend', 'swp', 'swpb', 'bkpt', 'udf'}

    def plausible(self, a, t, n=24):
        """the bytes at a decode in this mode as user code up to its first transfer: no undecodable word and nothing only
        data decodes as (coprocessor and secure-state instructions, svc with a number, a breakpoint)"""
        k = 0
        for i in self.run(a, t, min(a + 4 * n, a + (1 << 16))):
            nm = i.insn_name(); k += 1
            if nm in self.BOGUS or (nm == 'svc' and i.operands and i.operands[0].imm != 0): return False
            if nm in ('b', 'bx', 'pop', 'tbb', 'tbh') or (nm == 'ldr' and i.operands and i.reg_name(i.operands[0].reg) == 'pc'): return True
            if k >= n: return True
        return k > 0 and k >= n

    @staticmethod
    def is_return(i, nm):
        """bx lr / mov pc, lr: a return, not a computed jump"""
        ops = i.operands
        if nm == 'ldr' and len(ops) >= 2 and ops[1].type == A.ARM_OP_MEM and i.reg_name(ops[1].mem.base) == 'sp' and i.writeback:
            return True                                         # ldr pc, [sp], #4: a one-register pop {pc}
        if not ops or ops[-1].type != A.ARM_OP_REG: return False
        return i.reg_name(ops[-1].reg) == 'lr' and (nm == 'bx' or (nm == 'mov' and len(ops) == 2))

    @staticmethod
    def writes_pc(i, nm):
        ops = i.operands
        if nm in ('bx', 'blx') and ops and ops[0].type == A.ARM_OP_REG: return nm == 'bx'
        if nm in ('pop', 'ldm', 'ldmib', 'ldmda', 'ldmdb'):
            return any(o.type == A.ARM_OP_REG and i.reg_name(o.reg) == 'pc' for o in ops)
        if nm in ('ldr',) and ops and ops[0].type == A.ARM_OP_REG and i.reg_name(ops[0].reg) == 'pc': return True
        if nm in ('mov', 'add', 'sub', 'orr', 'and', 'eor', 'bic', 'rsb', 'adc', 'sbc', 'mvn', 'lsl', 'lsr', 'asr', 'ror') \
                and ops and ops[0].type == A.ARM_OP_REG and i.reg_name(ops[0].reg) == 'pc': return True
        return False

    def track_rel(self, i, t, nm, ops, lits):
        """a switch through a table of offsets from the table itself (GCC's PIC form, Thumb and ARM):
             adr rB, table        (ARM: add rB, pc, #d)
             ldr rX, [rB, rI, lsl #2]
             add rY, rB, rX       (Thumb: add rB, rX)
             bx rY / mov pc, rY   (ARM: add pc, rB, rX)
           table: .word case0 - table (+1 for Thumb), ...
        lits keeps ('adr', reg) -> the table's address, ('tab', reg) -> (table, index register), ('jt', reg) -> the same for
        the register the jump takes; anything else writing a register drops what it held"""
        R = lambda o: o.reg if o.type == A.ARM_OP_REG else None
        d = R(ops[0]) if ops else None
        new = {}
        if nm == 'adr' and len(ops) == 2 and ops[1].type == A.ARM_OP_IMM:
            new[('adr', d)] = ((self.pcval(i, t) & ~3) + (-ops[1].imm if ops[1].subtracted else ops[1].imm)) & 0xffffffff
        elif nm == 'add' and len(ops) == 3 and R(ops[1]) is not None and i.reg_name(ops[1].reg) == 'pc' and ops[2].type == A.ARM_OP_IMM:
            new[('adr', d)] = ((self.pcval(i, t) & ~3) + ops[2].imm) & 0xffffffff
        elif nm == 'ldr' and len(ops) == 2 and ops[1].type == A.ARM_OP_MEM and ops[1].mem.index and ('adr', ops[1].mem.base) in lits \
                and not ops[1].subtracted and (ops[1].mem.lshift == 2 or (ops[1].shift.type == A.ARM_SFT_LSL and ops[1].shift.value == 2)):
            new[('tab', d)] = (lits[('adr', ops[1].mem.base)], ops[1].mem.index)
        elif nm == 'add' and d is not None and i.reg_name(d) != 'pc':
            srcs = [R(o) for o in ops[1:]] if len(ops) == 3 else [d, R(ops[1])]
            tabs = [lits[('tab', r)] for r in srcs if ('tab', r) in lits]
            if tabs and any(lits.get(('adr', r)) == tabs[0][0] for r in srcs): new[('jt', d)] = tabs[0]
        if d is not None:
            for kind in ('adr', 'tab', 'jt'):
                if (kind, d) in lits and (kind, d) not in new: lits.pop((kind, d))
        lits.update(new)

    @staticmethod
    def rel_jump(i, nm, ops, lits):
        """(table, index register) when this jump goes through a relative table (track_rel), else None"""
        if nm in ('bx', 'mov') and ops and ops[-1].type == A.ARM_OP_REG and ('jt', ops[-1].reg) in lits: return lits[('jt', ops[-1].reg)]
        if nm == 'add' and len(ops) == 3:
            regs = [o.reg for o in ops[1:] if o.type == A.ARM_OP_REG]
            tabs = [lits[('tab', r)] for r in regs if ('tab', r) in lits]
            if tabs and any(lits.get(('adr', r)) == tabs[0][0] for r in regs): return tabs[0]
        return None

    def rel_table(self, base, n, t, interwork):
        """the cases of a relative table: base + each signed word (bit 0 the mode for bx; the mode stays for mov/add pc);
        its length from the cmp before it, else words read up to the first case, at most 1024. The words are data."""
        out, lo = [], 1 << 32
        for k in range(n if n is not None else 1024):
            at = base + 4 * k
            if n is None and at >= lo: break
            w = self.u32(at)
            if w is None: break
            tgt = (base + (w - (1 << 32) if w & 0x80000000 else w)) & 0xffffffff
            if not self.in_code(tgt & ~1): break
            out.append(key(tgt, bool(tgt & 1)) if interwork else key(tgt, t)); lo = min(lo, tgt & ~1)
            self.datab.update((at, at + 2))
        return out

    @staticmethod
    def bound(i, ix, lits):
        """the entries of a switch table when a `cmp rI, #N` before it checked its index: N + 1, else None"""
        c = lits.get('cmp')
        return c[1] + 1 if c and ix and c[0] == ix and 0 <= c[1] < 4096 else None

    def tb_table(self, i, nm, n=None):
        """tbb [pc, rI] / tbh [pc, rI, lsl #1]: the table follows the instruction, the cases follow the table. Its
        length is the cmp's bound; without one, entries are read up to the first case (a padding byte read as an entry
        would point into the table itself, and is not taken)"""
        m = i.operands[0].mem
        if i.reg_name(m.base) != 'pc': self.problems['tbb/tbh not on pc'].append(i.address); return []
        base = i.address + 4; sz = 1 if nm == 'tbb' else 2
        out, lo = [], 1 << 32
        for k in range(n if n is not None else 4096):
            at = base + k * sz
            if n is None and at >= lo: break
            b = self.read(at, sz)
            if len(b) < sz: break
            v = b[0] if sz == 1 else struct.unpack('<H', b)[0]
            tgt = base + 2 * v
            if n is None and tgt < at + sz: break
            out.append(key(tgt, True)); lo = min(lo, tgt)
        end = base + len(out) * sz
        self.datab.update(range(base, end + (end & 1), 2))        # the table (with its padding byte) is data
        return out

    def pc_table(self, i, t, nm, n=None):
        """ldr pc, [pc, rI, lsl #2] (a table of addresses after it) and add pc, pc, rI, lsl #2 (a run of branches)"""
        ops = i.operands
        if nm == 'ldr' and ops[1].type == A.ARM_OP_MEM and i.reg_name(ops[1].mem.base) == 'pc' and ops[1].mem.index:
            base = (self.pcval(i, t) & ~3); out, lo = [], 1 << 32
            for k in range(n if n is not None else 4096):
                at = base + 4 * k
                if n is None and at >= lo: break
                v = self.u32(at)
                if v is None or not self.in_code(v & ~1): break
                out.append(key(v, bool(v & 1)) if t else key(v, False)); lo = min(lo, v & ~1)
                self.datab.update((at, at + 2))
            return out
        if nm == 'add' and not t and len(ops) == 3 and ops[1].type == A.ARM_OP_REG and i.reg_name(ops[1].reg) == 'pc' \
                and ops[2].type == A.ARM_OP_REG and ops[2].shift.type == A.ARM_SFT_LSL and ops[2].shift.value == 2:
            out = []
            for k in range((n + 1) if n is not None else 4096):     # the default branch comes first, then the cases
                at = i.address + 8 + 4 * k
                w = self.u32(at)
                if w is None or (w >> 24) & 0xf != 0xa or w >> 28 != 0xe: break   # an unconditional b
                out.append(key(at, False))
            if out: return out
        if nm == 'add' and ops and i.reg_name(ops[0].reg) == 'pc' and any(o.type == A.ARM_OP_REG and i.reg_name(o.reg) == 'pc' for o in ops[1:]) \
                and ops[-1].type == A.ARM_OP_REG and i.reg_name(ops[-1].reg) != 'pc':
            return self.ladder(i, t)
        return []

    def ladder(self, i, t):
        """add pc, pc, rX[, lsl #n] (Thumb: add pc, rX) not followed by a run of branches: a jump into the straight-line
        code after it, at a computed instruction (glibc's ARM memcpy and memset: a ladder of ldr/str pairs entered so that
        only the words left are copied; a copy under 4 bytes lands on the tail after the ladder). Every instruction from
        the next one to the end of the run is an entry."""
        out, a = [], i.address + i.size
        for j in self.run(a, t, a + 4096):
            nm = j.insn_name()
            if nm in self.BOGUS: break
            out.append(key(j.address, t))
            if j.cc in (A.ARM_CC_AL, A.ARM_CC_INVALID) and (nm in ('b', 'bx', 'udf') or self.writes_pc(j, nm)): break
        return out

    def sweep(self, a, t):
        """the keys of every instruction around a jump no table explains (gcc's computed goto, libgcc's division and
        glibc's memcpy entering a ladder at a computed step, a tail call through a register), so whatever it reaches has a
        block: its function's range from the symbols or .ARM.exidx; in a stripped object with neither, the range between
        the known starts around it (every call target, seed and computed address found so far). Words known to be data
        (switch tables, literals) are skipped; an instruction inside an IT block is not an entry (a block starting there
        would lose its condition) but is walked for what it reaches."""
        f = self.func_of(a)
        if f is None:
            st = sorted(k & ~1 for k in self.starts)
            j = bisect.bisect_right(st, a)
            lo = st[j - 1] if j > 0 and a - st[j - 1] <= 0x8000 else a
            hi = st[j] if j < len(st) and st[j] - a <= 0x8000 else a + 0x1000
            f = (lo, hi)
        if f[1] - f[0] > 0x10000: return []
        out, seg = [], f[0]
        while seg < f[1]:
            while seg < f[1] and seg in self.datab: seg += 2
            end = seg
            while end < f[1] and end not in self.datab: end += 2
            it_left = 0
            for i in self.run(seg, t, end):
                if i.insn_name() in self.BOGUS: it_left = 0; continue   # data no table named: skipped, the run goes on
                k = key(i.address, t)
                self.size.setdefault(k, i.size)
                if it_left: self.itshadow.add(k); it_left -= 1
                out.append(k)
                if i.insn_name() == 'it': it_left = len(i.mnemonic) - 1
            seg = end
        return out

    def func_of(self, a):
        k = bisect.bisect_right(self.src.funcs, (a, 0xffffffff)) - 1
        if k >= 0 and self.src.funcs[k][0] <= a < self.src.funcs[k][1]: return self.src.funcs[k]
        return None

    def blocks(self):
        """[(key, [instruction addresses])]: from each entry to the first stop or the next entry"""
        out = []
        for e in sorted(self.entries):
            t = e & 1; a = e & ~1; ins = []
            while True:
                k = key(a, t)
                if k not in self.size: break
                if ins and k in self.entries: break
                ins.append(a)
                if k in self.stop: break
                a += self.size[k]
            if ins: out.append((e, ins))
        return out


# ==================================================================== emission
class Block:
    """the C for one block: statements over the register locals r0..r14 and the flags fN fZ fC fV"""

    def __init__(self, lifter, k):
        self.L = lifter; self.k = k; self.t = bool(k & 1)
        self.rd, self.wr, self.frd, self.fwr = set(), set(), set(), set()
        self.out = []; self.tmp = 0; self.end = False

    def T(self):
        self.tmp += 1
        return f't{self.tmp}'

    # registers
    def r(self, i, reg):
        n = RN[i.reg_name(reg)]
        if n == 15: return f'{self.pc & 0xffffffff:#x}u'
        self.rd.add(n); return f'r{n}'

    def rn(self, i, reg): return RN[i.reg_name(reg)]

    def w(self, n, expr):
        self.wr.add(n); self.out.append(f'r{n} = {expr};')

    def flag(self, f, expr):
        self.fwr.add(f); self.out.append(f'f{f} = {expr};')

    def flagr(self, *fs):
        self.frd.update(fs)

    # exits
    def go_key(self, tk, backedge=False):
        """a direct transfer to the block at key tk"""
        L = self.L
        if tk not in L.keys:
            return self.go_dyn(f'{tk:#x}u')
        chk = ''
        if backedge or (tk & ~1) <= (self.k & ~1):
            chk = f'if (__builtin_expect(lx32_sig_flag, 0)) {{ @ST@ c->r[15] = {tk:#x}u; MUSTTAIL return lr32_go(c); }} '
        L.called.add(tk)
        return f'{{ {chk}@ST@ MUSTTAIL return {fname(tk)}(c); }}'

    def go_dyn(self, expr):
        return f'{{ uint32_t nk_ = {expr}; @ST@ c->r[15] = nk_; MUSTTAIL return lr32_go(c); }}'

    def branch_reg(self, v, interwork):
        """a write to pc: interworking (bx, ldr pc, pop {pc}, ARM-state data processing) takes the mode from bit 0;
        Thumb data processing (mov pc, rN) stays Thumb"""
        if interwork: return self.go_dyn(f'{v}')
        return self.go_dyn(f'({v}) | 1u') if self.t else self.go_dyn(f'({v}) & ~3u')

    def unlifted(self, i, why=''):
        txt = f'{i.mnemonic} {i.op_str}'.strip().replace('\\', '').replace('"', "'")
        self.L.unimpl[why or i.mnemonic].append(i.address)
        self.out.append(f'{{ @ST@ c->r[15] = {key(i.address, self.t):#x}u; lr32_unlifted(c, {i.address:#x}u, "{txt}"); }}')

    def text(self, next_key):
        """the function: loads, body, and the fall-through exit"""
        body = list(self.out)
        if not self.end:
            body.append(self.go_key(next_key))
        regs = sorted(self.rd | self.wr); fl = sorted(self.frd | self.fwr)
        st = ' '.join([f'c->r[{n}] = r{n};' for n in sorted(self.wr)] + [f'c->{f.lower()} = f{f};' for f in sorted(self.fwr)])
        pro = [f'void {fname(self.k)}(cpu_t *c) {{', '    uint8_t *const M = pe2_mem; (void)M;']
        if regs: pro.append('    uint32_t ' + ', '.join(f'r{n} = c->r[{n}]' for n in regs) + ';')
        if fl: pro.append('    uint32_t ' + ', '.join(f'f{f} = c->{f.lower()}' for f in fl) + ';')
        txt = '\n'.join(pro + ['    ' + s.replace('@ST@', st) for s in body] + ['}'])
        return txt


class Lifter:
    def __init__(self, disc):
        self.D = disc
        self.unimpl = defaultdict(list)
        self.stats = dict(instructions=0, blocks=0)
        self.keys = set(); self.called = set()

    def emit(self, prefix, outdir):
        """C files for every block, the unit's header and its block map (<prefix>_mod); returns the file paths"""
        blocks = self.D.blocks()
        self.keys = {k for k, _ in blocks}
        files, bodies = [], []
        for k, ins in blocks:
            bodies.append(self.block(k, ins))
            self.stats['instructions'] += len(ins)
        self.stats['blocks'] = len(blocks)
        hdr = os.path.join(outdir, f'{prefix}.h')
        with open(hdr, 'w') as f:
            f.write('/* generated by tools/a32lift/la32.py - do not edit */\n#pragma once\n#include "lr32_lift.h"\n')
            for k, _ in blocks: f.write(f'void {fname(k)}(cpu_t *c);\n')
        for n in range(0, len(bodies), PER_FILE):
            p = os.path.join(outdir, f'{prefix}_{n // PER_FILE}.c')
            with open(p, 'w') as f:
                f.write(f'#include "{prefix}.h"\n\n' + '\n\n'.join(bodies[n:n + PER_FILE]) + '\n')
            files.append(p)
        p = os.path.join(outdir, f'{prefix}_map.c')
        with open(p, 'w') as f:
            f.write(f'#include "{prefix}.h"\nstatic const lr32_entry map_[] = {{\n')
            f.write(''.join(f'    {{{k:#x}u, {fname(k)}}},\n' for k, _ in blocks) or '    {0, 0},\n')
            f.write(f'}};\nconst lr32_moddesc {prefix}_mod = {{map_, {len(blocks)}u}};\n')
        files.append(p)
        return files

    def block(self, k, addrs):
        D = self.D; t = bool(k & 1)
        b = Block(self, k)
        last = addrs[-1]; end = last + D.size[key(last, t)]
        insns = list(D.run(addrs[0], t, end))
        got = [i.address for i in insns]
        if got != addrs:
            b.out.append(f'{{ @ST@ c->r[15] = {k:#x}u; lr32_unlifted(c, {addrs[0]:#x}u, "a block that decodes differently the second time"); }}')
            b.end = True
            return b.text(0)
        for i in insns:
            i = norm(i, t)
            b.pc = i.address + (4 if t else 8)
            b.next = key(i.address + i.size, t)
            b.addr = i.address
            n0 = len(b.out); w0 = set(b.wr)
            try: self.insn(b, i)
            except Unlifted as e: del b.out[n0:]; b.wr = w0; b.unlifted(i, str(e) or i.mnemonic); b.end = True
            cond = i.cc not in (A.ARM_CC_AL, A.ARM_CC_INVALID)
            if cond and i.insn_name() not in ('b', 'it') and len(b.out) > n0:
                b.flagr('N', 'Z', 'C', 'V')
                stmts = b.out[n0:]; del b.out[n0:]
                b.out.append(f'if ({COND[i.cc]}) {{ ' + ' '.join(stmts) + ' }')
            if cond: b.end = False       # a conditional exit falls through when its condition fails
            if b.end: break
        return b.text(key(end, t))

    # ---------------------------------------------------------------- operands
    def flex(self, b, i, o, need_carry):
        """the shifter operand: (value expr, carry expr or None = C unchanged)"""
        if o.type == A.ARM_OP_IMM:
            v = o.imm & 0xffffffff
            return f'{v:#x}u', (str(v >> 31) + 'u' if need_carry and self.imm_rotated(b, i) else None)
        if o.type != A.ARM_OP_REG: raise Unlifted('operand')
        v = b.r(i, o.reg)
        st = o.shift.type
        if st in (A.ARM_SFT_INVALID, 0) or (st == A.ARM_SFT_LSL and o.shift.value == 0): return v, None
        if st in SHIFT:
            kind, amt = SHIFT[st], (o.shift.value if st != A.ARM_SFT_RRX else 1)
        elif st in SHIFT_REG:
            kind = SHIFT_REG[st]; amt = f'({b.r(i, o.shift.value)} & 0xffu)'
        else: raise Unlifted('shift')
        t, cy = b.T(), b.T()
        b.flagr('C')
        b.out.append(f'uint32_t {cy} = fC; uint32_t {t} = lr_sh({v}, {kind}, {amt}, &{cy});')
        return t, cy

    @staticmethod
    def imm_rotated(b, i):
        """the modified immediate's carry: C takes bit 31 when the encoding rotated it (ARMExpandImm_C, ThumbExpandImm_C)"""
        by = bytes(i.bytes)
        if not b.t: return (struct.unpack('<I', by)[0] >> 8) & 0xf != 0
        if len(by) != 4: return False
        h1, h2 = struct.unpack('<HH', by)
        return (((h1 >> 10) & 1) << 1 | (h2 >> 14) & 1) != 0 and (((h1 >> 10) & 1) << 3 | (h2 >> 12) & 7) >= 4

    def addr(self, b, i, m, extra=None):
        """(effective address, writeback value or None) of a memory operand; extra: the post-index operand"""
        base = b.r(i, m.base)
        if b.rn(i, m.base) == 15: base = f'{(b.pc & ~3):#x}u'
        if m.index:
            idx = b.r(i, m.index)
            sh = m.lshift or 0
            st = getattr(i.operands[-1 if extra is None else -2], 'shift', None)
            off = f'({idx} << {sh})' if sh else idx
            if st is not None and st.type not in (0, A.ARM_SFT_LSL) and st.type in SHIFT:
                cy = b.T(); off = f'lr_sh({idx}, {SHIFT[st.type]}, {st.value if st.type != A.ARM_SFT_RRX else 1}, &{cy})'
                b.out.append(f'uint32_t {cy} = fC;'); b.flagr('C')
            elif st is not None and st.type == A.ARM_SFT_LSL and st.value and not sh: off = f'({idx} << {st.value})'
            sign = '-' if self.sub_index(i) else '+'
            ea = f'({base} {sign} {off})'
        else:
            ea = f'({base} + {m.disp & 0xffffffff:#x}u)' if m.disp else base
        if extra is not None:
            if extra.type == A.ARM_OP_IMM:
                d = extra.imm if not extra.subtracted else -extra.imm
                return base, f'({base} + {d & 0xffffffff:#x}u)'
            off = b.r(i, extra.reg)
            if extra.shift.type in SHIFT and extra.shift.value:
                cy = b.T(); b.out.append(f'uint32_t {cy} = fC;'); b.flagr('C')
                off = f'lr_sh({off}, {SHIFT[extra.shift.type]}, {extra.shift.value}, &{cy})'
            return base, f'({base} {"-" if extra.subtracted else "+"} {off})'
        return ea, (ea if i.writeback else None)

    @staticmethod
    def sub_index(i):
        return any(o.type == A.ARM_OP_MEM and o.subtracted for o in i.operands)

    # ---------------------------------------------------------------- the instructions
    def insn(self, b, i):
        nm = i.insn_name(); ops = i.operands
        if i.mnemonic.startswith('v'): nm = vbase(i)
        if nm == 'movs': nm = 'mov'          # capstone's name for Thumb's 16-bit movs rd, rm (sets_flags says the rest)
        if nm in NOPS: return
        if nm in BARRIERS: b.out.append('__atomic_thread_fence(__ATOMIC_SEQ_CST);'); return
        if nm in LOGIC or nm in ('mov', 'mvn'): return self.logic(b, i, nm)
        if nm in ARITH: return self.arith(b, i, nm)
        if nm in ('lsl', 'lsr', 'asr', 'ror', 'rrx'): return self.shift(b, i, nm)
        if nm == 'neg': return self.arith(b, i, 'rsb', neg=True)
        if nm == 'adr':      # Thumb (ARM's adr is add rN, pc, #imm): Align(pc, 4) + the offset
            v = ((b.pc & ~3) + (-ops[1].imm if ops[1].subtracted else ops[1].imm)) & 0xffffffff
            return b.w(b.rn(i, ops[0].reg), f'{v:#x}u')
        if nm == 'movt':
            n = b.rn(i, ops[0].reg); b.rd.add(n)
            return b.w(n, f'(r{n} & 0xffffu) | {(ops[1].imm & 0xffff) << 16:#x}u')
        if nm in ('mul', 'mla', 'mls', 'umull', 'smull', 'umlal', 'smlal', 'umaal'): return self.mul(b, i, nm)
        if nm in ('sdiv', 'udiv'):
            d, n, m = (b.rn(i, ops[0].reg), b.r(i, ops[1].reg), b.r(i, ops[2].reg))
            if nm == 'udiv': return b.w(d, f'{m} ? {n} / {m} : 0u')
            return b.w(d, f'{m} ? ({n} == 0x80000000u && {m} == 0xffffffffu ? 0x80000000u : (uint32_t)((int32_t){n} / (int32_t){m})) : 0u')
        if nm in ('clz', 'rbit', 'rev', 'rev16', 'revsh'):
            d, m = b.rn(i, ops[0].reg), b.r(i, ops[1].reg)
            return b.w(d, {'clz': f'{m} ? (uint32_t)__builtin_clz({m}) : 32u', 'rbit': f'lr_rbit({m})', 'rev': f'__builtin_bswap32({m})',
                           'rev16': f'lr_rev16({m})', 'revsh': f'(uint32_t)(int32_t)(int16_t)__builtin_bswap16((uint16_t){m})'}[nm])
        if nm in ('uxtb', 'uxth', 'sxtb', 'sxth', 'uxtab', 'uxtah', 'sxtab', 'sxtah', 'uxtb16', 'sxtb16', 'uxtab16', 'sxtab16'):
            return self.extend(b, i, nm)
        if nm in ('ubfx', 'sbfx', 'bfi', 'bfc'): return self.bitfield(b, i, nm)
        if nm in ('ssat', 'usat'): return self.sat(b, i, nm)
        if nm in ('qadd', 'qsub', 'qdadd', 'qdsub'): return self.qarith(b, i, nm)
        if nm.startswith(('smul', 'smla', 'smmul', 'smmla', 'smmls', 'smuad', 'smusd', 'smlad', 'smlsd')): return self.dsp(b, i, nm)
        if nm in ('uadd8', 'usub8', 'sadd8', 'ssub8', 'uadd16', 'usub16', 'sadd16', 'ssub16', 'uqadd8', 'uqsub8', 'uhadd8', 'sel', 'usad8', 'usada8'):
            return self.simd32(b, i, nm)
        if nm in ('b', 'bl', 'blx', 'bx', 'cbz', 'cbnz'): return self.branch(b, i, nm)
        if nm in ('tbb', 'tbh'): return self.tb(b, i, nm)
        if nm in LDST: return self.ldst(b, i, LDST[nm])
        if nm in ('ldrd', 'strd'): return self.ldstd(b, i, nm)
        if nm in ('ldm', 'ldmib', 'ldmda', 'ldmdb', 'stm', 'stmib', 'stmda', 'stmdb', 'push', 'pop'): return self.ldstm(b, i, nm)
        if nm in ('ldrex', 'ldrexb', 'ldrexh', 'ldrexd', 'strex', 'strexb', 'strexh', 'strexd'): return self.excl(b, i, nm)
        if nm == 'clrex': b.out.append('lr32_clrex();'); return
        if nm == 'svc': return self.svc(b, i)
        if nm in ('mrc', 'mcr'): return self.cp15(b, i, nm)
        if nm == 'mrs':
            b.flagr('N', 'Z', 'C', 'V')
            return b.w(b.rn(i, ops[0].reg), '(fN << 31 | fZ << 30 | fC << 29 | fV << 28 | c->q << 27 | c->ge << 16 | 0x10u)')
        if nm == 'msr': return self.msr(b, i)
        if nm in ('udf', 'bkpt'):
            # a program handler takes it (lr32_trap enters it, c->r[15] the handler); without one the process stops there
            b.out.append(f'{{ @ST@ c->r[15] = {key(i.address, b.t):#x}u; lr32_trap(c, {key(i.address, b.t):#x}u, {5 if nm == "bkpt" else 4}); MUSTTAIL return lr32_go(c); }}')
            b.end = True; return
        if nm.startswith('v'): return self.vfp(b, i, nm)
        raise Unlifted(nm)

    def setnz(self, b, v):
        b.flag('N', f'({v}) >> 31'); b.flag('Z', f'({v}) == 0u')

    def dest_pc(self, b, i, d, v):
        """a data-processing result written to pc: ARM state interworks (ALUWritePC), Thumb stays Thumb"""
        b.out.append(b.branch_reg(v, not b.t)); b.end = True

    def logic(self, b, i, nm):
        ops = i.operands; s = sets_flags(i)
        if nm in ('tst', 'teq'): n, o2 = b.r(i, ops[0].reg), ops[1]; d = None
        elif nm in ('mov', 'mvn'): d = b.rn(i, ops[0].reg); n = None; o2 = ops[1]
        elif len(ops) == 2: d = b.rn(i, ops[0].reg); n = b.r(i, ops[0].reg); o2 = ops[1]
        else: d = b.rn(i, ops[0].reg); n = b.r(i, ops[1].reg); o2 = ops[2]
        need = s or nm in ('tst', 'teq')
        if nm == 'mov' and o2.type == A.ARM_OP_IMM and i.mnemonic.startswith('movw'): need = False
        v, cy = self.flex(b, i, o2, need)
        if nm == 'mov': res = v
        elif nm == 'mvn': res = f'~{v}'
        else: res = f'({n} {LOGIC[nm]}{v})'
        t = b.T(); b.out.append(f'uint32_t {t} = {res};')
        if need:
            self.setnz(b, t)
            if cy is not None: b.flag('C', cy)
        if d is None: return
        if d == 15: return self.dest_pc(b, i, d, t)
        b.w(d, t)

    def arith(self, b, i, nm, neg=False):
        ops = i.operands; s = sets_flags(i) or nm in ('cmp', 'cmn')
        if nm in ('cmp', 'cmn'): d = None; n = b.r(i, ops[0].reg); o2 = ops[1]
        elif neg: d = b.rn(i, ops[0].reg); n = b.r(i, ops[1].reg); o2 = None
        elif len(ops) == 2: d = b.rn(i, ops[0].reg); n = b.r(i, ops[0].reg); o2 = ops[1]
        else: d = b.rn(i, ops[0].reg); n = b.r(i, ops[1].reg); o2 = ops[2]
        if n == f'{b.pc & 0xffffffff:#x}u' and b.t and nm in ('add', 'sub', 'addw', 'subw') and o2 is not None and o2.type == A.ARM_OP_IMM:
            n = f'{(b.pc & ~3) & 0xffffffff:#x}u'      # Thumb add/sub with pc and an immediate reads Align(pc, 4)
        v = '0u' if o2 is None else self.flex(b, i, o2, False)[0]
        a_, b_, cin = {'add': (n, v, '0u'), 'addw': (n, v, '0u'), 'cmn': (n, v, '0u'), 'adc': (n, v, 'fC'),
                       'sub': (n, f'~{v}', '1u'), 'subw': (n, f'~{v}', '1u'), 'cmp': (n, f'~{v}', '1u'), 'sbc': (n, f'~{v}', 'fC'),
                       'rsb': (f'~{n}', v, '1u'), 'rsc': (f'~{n}', v, 'fC')}[nm]
        if neg: a_, b_, cin = f'~{n}', '0u', '1u'
        if cin == 'fC': b.flagr('C')
        t = b.T()
        if s:
            b.out.append(f'uint32_t {t} = lr_awc({a_}, {b_}, {cin}, &fN, &fZ, &fC, &fV);')
            b.fwr.update('NZCV')
        else:
            b.out.append(f'uint32_t {t} = {a_} + {b_} + {cin};')
        if d is None: return
        if d == 15: return self.dest_pc(b, i, d, t)
        b.w(d, t)

    def shift(self, b, i, nm):
        ops = i.operands; s = sets_flags(i)
        d = b.rn(i, ops[0].reg)
        if len(ops) == 2 and ops[1].type == A.ARM_OP_REG and ops[1].shift.type not in (A.ARM_SFT_INVALID, 0):
            # ARM's lsl/lsr/asr/ror/rrx are mov with a shifted register: capstone hangs the shift on the operand
            t, cy = self.flex(b, i, ops[1], True)
            if s:
                self.setnz(b, t)
                if cy is not None: b.flag('C', cy)
            if d == 15: return self.dest_pc(b, i, d, t)
            return b.w(d, t)
        if nm == 'rrx': src, amt = b.r(i, ops[1].reg), '1'
        elif len(ops) == 2: src, amt = b.r(i, ops[0].reg), (f'({b.r(i, ops[1].reg)} & 0xffu)' if ops[1].type == A.ARM_OP_REG else str(ops[1].imm))
        else:
            src = b.r(i, ops[1].reg)
            amt = f'({b.r(i, ops[2].reg)} & 0xffu)' if ops[2].type == A.ARM_OP_REG else str(ops[2].imm)
        kind = {'lsl': 0, 'lsr': 1, 'asr': 2, 'ror': 3, 'rrx': 4}[nm]
        t, cy = b.T(), b.T(); b.flagr('C')
        b.out.append(f'uint32_t {cy} = fC; uint32_t {t} = lr_sh({src}, {kind}, {amt}, &{cy});')
        if s: self.setnz(b, t); b.flag('C', cy)
        if d == 15: return self.dest_pc(b, i, d, t)
        b.w(d, t)

    def mul(self, b, i, nm):
        ops = i.operands; s = sets_flags(i); R = lambda k: b.r(i, ops[k].reg)
        if nm in ('mul', 'mla', 'mls'):
            d = b.rn(i, ops[0].reg)
            n, m = (R(1), R(2)) if len(ops) >= 3 else (R(0), R(1))
            v = f'{n} * {m}' if nm == 'mul' else f'{n} * {m} + {R(3)}' if nm == 'mla' else f'{R(3)} - {n} * {m}'
            t = b.T(); b.out.append(f'uint32_t {t} = {v};'); b.w(d, t)
            if s: self.setnz(b, t)
            return
        lo, hi = b.rn(i, ops[0].reg), b.rn(i, ops[1].reg); n, m = R(2), R(3)
        t = b.T()
        if nm == 'umull': b.out.append(f'uint64_t {t} = (uint64_t){n} * {m};')
        elif nm == 'smull': b.out.append(f'uint64_t {t} = (uint64_t)((int64_t)(int32_t){n} * (int32_t){m});')
        elif nm == 'umlal': b.out.append(f'uint64_t {t} = (uint64_t){n} * {m} + ((uint64_t)r{hi} << 32 | r{lo});'); b.rd.update((lo, hi))
        elif nm == 'smlal': b.out.append(f'uint64_t {t} = (uint64_t)((int64_t)(int32_t){n} * (int32_t){m}) + ((uint64_t)r{hi} << 32 | r{lo});'); b.rd.update((lo, hi))
        elif nm == 'umaal': b.out.append(f'uint64_t {t} = (uint64_t){n} * {m} + r{hi} + r{lo};'); b.rd.update((lo, hi))
        b.w(lo, f'(uint32_t){t}'); b.w(hi, f'(uint32_t)({t} >> 32)')
        if s: b.flag('N', f'(uint32_t)({t} >> 63)'); b.flag('Z', f'{t} == 0')

    def extend(self, b, i, nm):
        ops = i.operands
        d = b.rn(i, ops[0].reg)
        acc = nm[3] == 'a'
        n = b.r(i, ops[1].reg) if acc else None
        mo = ops[2] if acc else ops[1]
        m = b.r(i, mo.reg)
        rot = mo.shift.value if mo.shift.type == A.ARM_SFT_ROR else 0
        if len(ops) > (3 if acc else 2) and ops[-1].type == A.ARM_OP_IMM: rot = ops[-1].imm
        v = f'lr_ror({m}, {rot})' if rot else m
        base = nm.replace('a', '', 1) if acc else nm
        if base.endswith('16'):
            if base == 'uxtb16': e = f'({v} & 0x00ff00ffu)'
            else: e = f'((uint32_t)(uint16_t)(int16_t)(int8_t)({v}) | (uint32_t)(uint16_t)(int16_t)(int8_t)({v} >> 16) << 16)'
            if acc: e = f'lr_add16({n}, {e})'
            return b.w(d, e)
        e = {'uxtb': f'({v} & 0xffu)', 'uxth': f'({v} & 0xffffu)', 'sxtb': f'(uint32_t)(int32_t)(int8_t){v}',
             'sxth': f'(uint32_t)(int32_t)(int16_t){v}'}[base]
        b.w(d, f'{n} + {e}' if acc else e)

    def bitfield(self, b, i, nm):
        ops = i.operands; d = b.rn(i, ops[0].reg)
        if nm == 'bfc':
            lsb, w = ops[1].imm, ops[2].imm; mask = ((1 << w) - 1) << lsb
            b.rd.add(d); return b.w(d, f'r{d} & {~mask & 0xffffffff:#x}u')
        n = b.r(i, ops[1].reg); lsb, w = ops[2].imm, ops[3].imm
        if nm == 'ubfx': return b.w(d, f'({n} >> {lsb}) & {(1 << w) - 1 & 0xffffffff:#x}u')
        if nm == 'sbfx': return b.w(d, f'(uint32_t)((int32_t)({n} << {32 - lsb - w}) >> {32 - w})')
        mask = ((1 << w) - 1) << lsb
        b.rd.add(d); b.w(d, f'(r{d} & {~mask & 0xffffffff:#x}u) | (({n} << {lsb}) & {mask & 0xffffffff:#x}u)')

    def sat(self, b, i, nm):
        ops = i.operands; d = b.rn(i, ops[0].reg); bits = ops[1].imm
        v, _ = self.flex(b, i, ops[2], False)
        if nm == 'ssat': lo, hi = -(1 << (bits - 1)), (1 << (bits - 1)) - 1
        else: lo, hi = 0, (1 << bits) - 1
        t = b.T()
        b.out.append(f'int64_t {t} = (int32_t){v}; if ({t} < {lo}ll) {{ {t} = {lo}ll; c->q = 1; }} else if ({t} > {hi}ll) {{ {t} = {hi}ll; c->q = 1; }}')
        b.w(d, f'(uint32_t){t}')

    def qarith(self, b, i, nm):
        ops = i.operands; d = b.rn(i, ops[0].reg); m, n = b.r(i, ops[1].reg), b.r(i, ops[2].reg)
        nn = f'lr_qadd({n}, {n}, &c->q)' if nm in ('qdadd', 'qdsub') else n
        b.w(d, f'lr_qadd({m}, {nn}, &c->q)' if nm in ('qadd', 'qdadd') else f'lr_qsub({m}, {nn}, &c->q)')

    def dsp(self, b, i, nm):
        """the signed multiplies of the DSP extension: halves (bb bt tb tt), words by halves (wb wt), the high word (smmul),
        dual (smuad smusd smlad smlsd, x: the second operand's halves swapped)"""
        ops = i.operands; R = lambda k: b.r(i, ops[k].reg); d = b.rn(i, ops[0].reg)
        half = lambda v, s: f'(int32_t)(int16_t)({v} >> 16)' if s == 't' else f'(int32_t)(int16_t){v}'
        if nm[:4] in ('smul', 'smla') and len(nm) == 6 and nm[4] in 'bt' and nm[5] in 'bt':
            p = f'{half(R(1), nm[4])} * {half(R(2), nm[5])}'
            if nm.startswith('smul'): return b.w(d, f'(uint32_t)({p})')
            t = b.T(); b.out.append(f'int64_t {t} = (int64_t)({p}) + (int32_t){R(3)}; if ({t} != (int32_t){t}) c->q = 1;')
            return b.w(d, f'(uint32_t){t}')
        if nm[:4] in ('smul', 'smla') and len(nm) == 6 and nm[4] == 'w':
            p = f'(int32_t)(((int64_t)(int32_t){R(1)} * {half(R(2), nm[5])}) >> 16)'
            if nm.startswith('smul'): return b.w(d, f'(uint32_t){p}')
            t = b.T(); b.out.append(f'int64_t {t} = (int64_t){p} + (int32_t){R(3)}; if ({t} != (int32_t){t}) c->q = 1;')
            return b.w(d, f'(uint32_t){t}')
        if nm.startswith(('smmul', 'smmla', 'smmls')):
            rnd = ' + 0x80000000ll' if nm.endswith('r') else ''
            p = f'(int64_t)(int32_t){R(1)} * (int32_t){R(2)}'
            if nm.startswith('smmul'): return b.w(d, f'(uint32_t)(({p}{rnd}) >> 32)')
            acc = f'((int64_t)(int32_t){R(3)} << 32)'
            return b.w(d, f'(uint32_t)(({acc} {"+" if nm.startswith("smmla") else "-"} {p}{rnd}) >> 32)')
        if nm.startswith(('smuad', 'smusd', 'smlad', 'smlsd')) and not nm.startswith(('smlald', 'smlsld')):
            x = nm.endswith('x'); m = R(2)
            mm = f'lr_ror({m}, 16)' if x else m
            p1 = f'{half(R(1), "b")} * {half(mm, "b")}'; p2 = f'{half(R(1), "t")} * {half(mm, "t")}'
            op = '+' if nm[3] == 'a' or nm.startswith('smuad') else '-'
            t = b.T(); acc = f' + (int32_t){R(3)}' if nm.startswith('sml') else ''
            b.out.append(f'int64_t {t} = (int64_t)({p1}) {op} (int64_t)({p2}){acc}; if ({t} != (int32_t){t}) c->q = 1;')
            return b.w(d, f'(uint32_t){t}')
        raise Unlifted(nm)

    def simd32(self, b, i, nm):
        """byte and halfword lanes in a core register (ARMv6 SIMD); the GE bits feed sel (glibc's string functions)"""
        ops = i.operands; d = b.rn(i, ops[0].reg); n, m = b.r(i, ops[1].reg), b.r(i, ops[2].reg)
        if nm in ('usad8', 'usada8'):
            return b.w(d, f'lr_usad8({n}, {m})' + (f' + {b.r(i, ops[3].reg)}' if nm == 'usada8' else ''))
        if nm == 'sel': return b.w(d, f'lr_sel({n}, {m}, c->ge)')
        return b.w(d, f'lr_{nm}({n}, {m}, &c->ge)')

    def branch(self, b, i, nm):
        ops = i.operands
        if nm in ('cbz', 'cbnz'):
            v = b.r(i, ops[0].reg)
            b.out.append(f'if ({v} {"==" if nm == "cbz" else "!="} 0u) ' + b.go_key(key(ops[1].imm, True)))
            return
        if nm == 'b':
            tk = key(ops[0].imm, b.t)
            if i.cc in (A.ARM_CC_AL, A.ARM_CC_INVALID):
                b.out.append(b.go_key(tk)); b.end = True
            else:
                b.flagr('N', 'Z', 'C', 'V')
                b.out.append(f'if ({COND[i.cc]}) ' + b.go_key(tk))
            return
        ret = key(b.next, b.t)
        if nm in ('bl', 'blx') and ops[0].type == A.ARM_OP_IMM:
            tt = (not b.t) if nm == 'blx' else b.t
            b.w(14, f'{ret:#x}u')
            b.out.append(b.go_key(key(ops[0].imm, tt))); b.end = i.cc in (A.ARM_CC_AL, A.ARM_CC_INVALID)
            return
        if nm == 'bx' and b.rn(i, ops[0].reg) == 15:          # bx pc: ARM at the next word, a direct transfer
            b.out.append(b.go_key(key(b.pc & ~3, False))); b.end = i.cc in (A.ARM_CC_AL, A.ARM_CC_INVALID); return
        v = b.r(i, ops[0].reg)
        if nm == 'blx':
            t = b.T(); b.out.append(f'uint32_t {t} = {v};'); b.w(14, f'{ret:#x}u')
            b.out.append(b.go_dyn(t))
        else:
            b.out.append(b.go_dyn(v))
        b.end = i.cc in (A.ARM_CC_AL, A.ARM_CC_INVALID)

    def tb(self, b, i, nm):
        m = i.operands[0].mem
        idx = b.r(i, m.index); base = i.address + 4
        e = f'(uint32_t)M[{base:#x}u + {idx}]' if nm == 'tbb' else f'(uint32_t)lr_ld16(M, {base:#x}u + 2u * {idx})'
        b.out.append(b.go_dyn(f'({base:#x}u + 2u * {e}) | 1u')); b.end = True

    def ldst(self, b, i, nm):
        ops = i.operands
        rt = b.rn(i, ops[0].reg)
        extra = ops[2] if len(ops) > 2 else None
        ea, wb = self.addr(b, i, ops[1].mem, extra)
        base = b.rn(i, ops[1].mem.base)
        a = b.T(); b.out.append(f'uint32_t {a} = {ea};')
        if nm.startswith('ldr'):
            e = {'ldr': f'lr_ld32(M, {a})', 'ldrb': f'(uint32_t)M[{a}]', 'ldrh': f'(uint32_t)lr_ld16(M, {a})',
                 'ldrsb': f'(uint32_t)(int32_t)(int8_t)M[{a}]', 'ldrsh': f'(uint32_t)(int32_t)(int16_t)lr_ld16(M, {a})'}[nm]
            v = b.T(); b.out.append(f'uint32_t {v} = {e};')
            if wb is not None and base != rt: b.w(base, wb.replace(ea, a) if extra is None else wb)
            if rt == 15:
                b.out.append(b.go_dyn(v)); b.end = i.cc in (A.ARM_CC_AL, A.ARM_CC_INVALID); return
            b.w(rt, v)
        else:
            v = b.r(i, ops[0].reg) if rt != 15 else f'{(b.pc) & 0xffffffff:#x}u'
            st = {'str': f'lr_st32(M, {a}, {v});', 'strb': f'M[{a}] = (uint8_t){v};', 'strh': f'lr_st16(M, {a}, (uint16_t){v});'}[nm]
            b.out.append(st)
            if wb is not None: b.w(base, wb.replace(ea, a) if extra is None else wb)

    def ldstd(self, b, i, nm):
        ops = i.operands
        r1, r2 = b.rn(i, ops[0].reg), b.rn(i, ops[1].reg)
        extra = ops[3] if len(ops) > 3 else None
        ea, wb = self.addr(b, i, ops[2].mem, extra)
        base = b.rn(i, ops[2].mem.base)
        a = b.T(); b.out.append(f'uint32_t {a} = {ea};')
        if nm == 'ldrd':
            x, y = b.T(), b.T(); b.out.append(f'uint32_t {x} = lr_ld32(M, {a}), {y} = lr_ld32(M, {a} + 4u);')
            if wb is not None: b.w(base, wb.replace(ea, a) if extra is None else wb)
            b.w(r1, x); b.w(r2, y)
        else:
            b.out.append(f'lr_st32(M, {a}, {b.r(i, ops[0].reg)}); lr_st32(M, {a} + 4u, {b.r(i, ops[1].reg)});')
            if wb is not None: b.w(base, wb.replace(ea, a) if extra is None else wb)

    def ldstm(self, b, i, nm):
        ops = i.operands
        if nm in ('push', 'pop'):
            base, regs, wb = 13, [b.rn(i, o.reg) for o in ops], True
            mode = 'db' if nm == 'push' else 'ia'; load = nm == 'pop'
        else:
            base = b.rn(i, ops[0].reg); regs = [b.rn(i, o.reg) for o in ops[1:]]; wb = i.writeback
            mode = nm[3:] or 'ia'; load = nm.startswith('ldm')
        n = len(regs)
        bv = f'r{base}'; b.rd.add(base)
        start = {'ia': bv, 'ib': f'{bv} + 4u', 'da': f'{bv} - {4 * n - 4}u', 'db': f'{bv} - {4 * n}u'}[mode]
        newb = f'{bv} + {4 * n}u' if mode in ('ia', 'ib') else f'{bv} - {4 * n}u'
        a = b.T(); nb = b.T(); b.out.append(f'uint32_t {a} = {start}, {nb} = {newb};')
        pcv = None
        for k, r in enumerate(sorted(regs)):
            if load:
                if r == 15: pcv = b.T(); b.out.append(f'uint32_t {pcv} = lr_ld32(M, {a} + {4 * k}u);')
                else:
                    tv = b.T(); b.out.append(f'uint32_t {tv} = lr_ld32(M, {a} + {4 * k}u);'); b.w(r, tv)
            else:
                v = f'r{r}' if r != 15 else f'{b.pc & 0xffffffff:#x}u'
                if r != 15: b.rd.add(r)
                b.out.append(f'lr_st32(M, {a} + {4 * k}u, {v});')
        if wb and not (load and base in regs): b.w(base, nb)
        if pcv:
            b.out.append(b.go_dyn(pcv)); b.end = i.cc in (A.ARM_CC_AL, A.ARM_CC_INVALID)

    def excl(self, b, i, nm):
        ops = i.operands
        sz = {'': 32, 'b': 8, 'h': 16, 'd': 64}[nm[5:]]      # ldrex / strex are both five letters
        if nm.startswith('ldrex'):
            m = ops[-1].mem; a = b.T(); b.out.append(f'uint32_t {a} = {b.r(i, m.base)} + {m.disp & 0xffffffff:#x}u;')
            if sz == 64:
                t = b.T(); b.out.append(f'uint64_t {t} = lr32_ldrex64(M, {a});')
                b.w(b.rn(i, ops[0].reg), f'(uint32_t){t}'); b.w(b.rn(i, ops[1].reg), f'(uint32_t)({t} >> 32)')
            else: b.w(b.rn(i, ops[0].reg), f'lr32_ldrex(M, {a}, {sz})')
            return
        st = b.rn(i, ops[0].reg); m = ops[-1].mem
        a = b.T(); b.out.append(f'uint32_t {a} = {b.r(i, m.base)} + {m.disp & 0xffffffff:#x}u;')
        if sz == 64:
            v = f'((uint64_t){b.r(i, ops[2].reg)} << 32 | {b.r(i, ops[1].reg)})'
            b.w(st, f'lr32_strex64(M, {a}, {v})')
        else: b.w(st, f'lr32_strex(M, {a}, {b.r(i, ops[1].reg)}, {sz})')

    def svc(self, b, i):
        imm = i.operands[0].imm if i.operands else 0
        if imm != 0: raise Unlifted('svc with a number (the old ABI)')
        b.out.append(f'{{ @ST@ c->r[15] = {b.next:#x}u; if (lr32_svc(c)) MUSTTAIL return lr32_go(c); }}')
        # every register may have changed (a signal frame, sigreturn): the block ends here, from cpu_t
        b.out.append(f'MUSTTAIL return {fname(b.next)}(c);' if b.next in self.keys else 'MUSTTAIL return lr32_go(c);')
        b.end = True

    def cp15(self, b, i, nm):
        f = [x.strip() for x in i.op_str.split(',')]
        if len(f) == 6 and f[0] == 'p15' and f[1] in ('#0', '0') and f[3] == 'c13' and f[4] == 'c0' and f[5] in ('#3', '3', '#2', '2'):
            if nm == 'mrc': return b.w(RN[f[2]], 'c->tp')
            raise Unlifted('mcr to the thread register')
        if nm == 'mcr' and len(f) == 6 and f[0] == 'p15' and f[3] == 'c7' and f[4] in ('c10', 'c5'):
            b.out.append('__atomic_thread_fence(__ATOMIC_SEQ_CST);'); return     # CP15 barriers (ARMv6 code)
        raise Unlifted(f'{nm} {i.op_str}')

    def msr(self, b, i):
        ops = i.operands; f = i.op_str.split(',')[0].strip().lower()
        if not f.startswith('apsr'): raise Unlifted('msr ' + f)
        v, _ = self.flex(b, i, ops[1], False); t = b.T(); b.out.append(f'uint32_t {t} = {v};')
        if 'nzcv' in f or f in ('apsr', 'apsr_f', 'apsr_nzcvq', 'apsr_nzcvqg'):
            b.flag('N', f'{t} >> 31'); b.flag('Z', f'({t} >> 30) & 1u'); b.flag('C', f'({t} >> 29) & 1u'); b.flag('V', f'({t} >> 28) & 1u')
            if 'q' in f.split('_')[-1] or f == 'apsr': b.out.append(f'c->q = ({t} >> 27) & 1u;')
        if f.endswith('g') or f == 'apsr_g': b.out.append(f'c->ge = ({t} >> 16) & 15u;')

    # ---------------------------------------------------------------- VFP
    @staticmethod
    def vreg(i, o):
        n = i.reg_name(o.reg)
        if n[0] in 'sd' and n[1:].isdigit(): return n[0], int(n[1:])
        if n[0] == 'q': raise Unlifted('NEON (q registers)')
        return None, n

    def vfp(self, b, i, nm):
        ops = i.operands; mn = i.mnemonic.split('.')
        dts = [x for x in mn[1:] if x]
        if any(d in ('i8', 'i16', 'i32', 'i64', 'u8', 's8', 'u16', 's16', '8', '16', 'p8') for d in dts) and nm not in ('vmov',):
            raise Unlifted('NEON')
        V = lambda k: self.vreg(i, ops[k])
        if 'f32' in dts and nm not in ('vcvt', 'vcvtr', 'vmov') and any(o.type == A.ARM_OP_REG and i.reg_name(o.reg)[0] == 'd' for o in ops):
            raise Unlifted('NEON (f32 lanes in d registers)')
        g = lambda kind, n: f'lr_gs(c, {n})' if kind == 's' else f'lr_gd(c, {n})'
        def put(kind, n, e):
            b.out.append(f'lr_ps(c, {n}, {e});' if kind == 's' else f'lr_pd(c, {n}, {e});')
        if nm == 'vmov': return self.vmov(b, i, ops, dts)
        if nm in ('vldr', 'vstr'):
            kind, n = V(0); m = ops[1].mem
            base = f'{(b.pc & ~3):#x}u' if b.rn(i, m.base) == 15 else b.r(i, m.base)
            a = b.T(); b.out.append(f'uint32_t {a} = {base} + {m.disp & 0xffffffff:#x}u;')
            if nm == 'vldr': b.out.append(f'c->vf.s[{n}] = lr_ld32(M, {a});' if kind == 's' else f'c->vf.d[{n}] = lr_ld64(M, {a});')
            else: b.out.append(f'lr_st32(M, {a}, c->vf.s[{n}]);' if kind == 's' else f'lr_st64(M, {a}, c->vf.d[{n}]);')
            return
        if nm in ('vldmia', 'vldmdb', 'vstmia', 'vstmdb', 'vpush', 'vpop', 'vldm', 'vstm'):
            if nm in ('vpush', 'vpop'): base, regs, wb, mode = 13, [V(k) for k in range(len(ops))], True, ('db' if nm == 'vpush' else 'ia')
            else: base, regs, wb, mode = b.rn(i, ops[0].reg), [V(k) for k in range(1, len(ops))], i.writeback, (nm[-2:] if nm[-2:] in ('ia', 'db') else 'ia')
            load = nm in ('vpop',) or nm.startswith('vldm')
            sz = 4 if regs[0][0] == 's' else 8; tot = sz * len(regs)
            b.rd.add(base)
            a = b.T(); b.out.append(f'uint32_t {a} = r{base}{" - " + str(tot) + "u" if mode == "db" else ""};')
            for k, (kind, n) in enumerate(regs):
                if load: b.out.append(f'c->vf.s[{n}] = lr_ld32(M, {a} + {k * sz}u);' if kind == 's' else f'c->vf.d[{n}] = lr_ld64(M, {a} + {k * sz}u);')
                else: b.out.append(f'lr_st32(M, {a} + {k * sz}u, c->vf.s[{n}]);' if kind == 's' else f'lr_st64(M, {a} + {k * sz}u, c->vf.d[{n}]);')
            if wb: b.w(base, f'r{base} {"-" if mode == "db" else "+"} {tot}u')
            return
        if nm in ('vadd', 'vsub', 'vmul', 'vdiv', 'vnmul'):
            (k0, d), (_, n), (_, m) = V(0), V(1), V(2)
            op = {'vadd': '+', 'vsub': '-', 'vmul': '*', 'vdiv': '/', 'vnmul': '*'}[nm]
            e = f'({g(k0, n)} {op} {g(k0, m)})'
            return put(k0, d, f'-{e}' if nm == 'vnmul' else e)
        if nm in ('vmla', 'vmls', 'vnmla', 'vnmls'):
            (k0, d), (_, n), (_, m) = V(0), V(1), V(2)
            ty = 'float' if k0 == 's' else 'double'
            p = b.T(); b.out.append(f'{ty} {p} = {g(k0, n)} * {g(k0, m)};')   # rounded product: not fused
            e = {'vmla': f'{g(k0, d)} + {p}', 'vmls': f'{g(k0, d)} - {p}', 'vnmla': f'-{g(k0, d)} - {p}', 'vnmls': f'-{g(k0, d)} + {p}'}[nm]
            return put(k0, d, e)
        if nm in ('vfma', 'vfms', 'vfnma', 'vfnms'):
            (k0, d), (_, n), (_, m) = V(0), V(1), V(2)
            f = 'fmaf' if k0 == 's' else 'fma'
            e = {'vfma': f'{f}({g(k0, n)}, {g(k0, m)}, {g(k0, d)})', 'vfms': f'{f}(-{g(k0, n)}, {g(k0, m)}, {g(k0, d)})',
                 'vfnma': f'{f}(-{g(k0, n)}, {g(k0, m)}, -{g(k0, d)})', 'vfnms': f'{f}({g(k0, n)}, {g(k0, m)}, -{g(k0, d)})'}[nm]
            return put(k0, d, e)
        if nm in ('vneg', 'vabs', 'vsqrt'):
            (k0, d), (_, m) = V(0), V(1)
            if nm == 'vsqrt': return put(k0, d, f'{"sqrtf" if k0 == "s" else "sqrt"}({g(k0, m)})')
            # sign bit only, NaNs keep their payload (VNEG/VABS are not arithmetic)
            if k0 == 's': return b.out.append(f'c->vf.s[{d}] = c->vf.s[{m}] {"^ 0x80000000u" if nm == "vneg" else "& 0x7fffffffu"};')
            return b.out.append(f'c->vf.d[{d}] = c->vf.d[{m}] {"^ 0x8000000000000000ull" if nm == "vneg" else "& 0x7fffffffffffffffull"};')
        if nm in ('vcmp', 'vcmpe'):
            k0, d = V(0)
            other = '0.0' if ops[1].type in (A.ARM_OP_FP, A.ARM_OP_IMM) else g(k0, V(1)[1])
            b.out.append(f'c->fpscr = (c->fpscr & 0x0fffffffu) | lr_fcmp({g(k0, d)}, {other});'); return
        if nm == 'vmrs':
            dst = i.reg_name(ops[0].reg)
            if dst in ('apsr_nzcv',):
                for k, f in enumerate('NZCV'): b.flag(f, f'(c->fpscr >> {31 - k}) & 1u')
                return
            return b.w(RN[dst], 'c->fpscr')
        if nm == 'vmsr':
            if i.reg_name(ops[0].reg) != 'fpscr': raise Unlifted('vmsr ' + i.op_str)
            b.out.append(f'c->fpscr = {b.r(i, ops[1].reg)}; lr32_fpscr(c);'); return
        if nm in ('vcvt', 'vcvtr'): return self.vcvt(b, i, nm, ops, dts)
        raise Unlifted(nm)

    def vmov(self, b, i, ops, dts):
        kinds = [(o.type, self.vreg(i, o) if o.type == A.ARM_OP_REG and i.reg_name(o.reg)[0] in 'sdq' and i.reg_name(o.reg)[1:].isdigit() else None) for o in ops]
        if any(k and k[0] == 'q' for _, k in kinds): raise Unlifted('NEON (q registers)')
        if len(ops) == 2 and ops[1].type == A.ARM_OP_FP:
            k0, d = kinds[0][1]
            if any(x.startswith('i') for x in dts): raise Unlifted('NEON')
            return b.out.append(f'lr_ps(c, {d}, (float){ops[1].fp!r});' if k0 == 's' else f'lr_pd(c, {d}, {ops[1].fp!r});')
        if len(ops) == 2 and ops[1].type == A.ARM_OP_IMM:
            raise Unlifted('NEON (vmov immediate)')
        if len(ops) == 2 and kinds[0][1] and kinds[1][1]:
            (k0, d), (k1, m) = kinds[0][1], kinds[1][1]
            if k0 == 's': return b.out.append(f'c->vf.s[{d}] = c->vf.s[{m}];')
            return b.out.append(f'c->vf.d[{d}] = c->vf.d[{m}];')
        if len(ops) == 2 and kinds[0][1] and not kinds[1][1]:      # vfp <- core
            k0, d = kinds[0][1]
            if k0 == 's': return b.out.append(f'c->vf.s[{d}] = {b.r(i, ops[1].reg)};')
            lane = ops[0].vector_index if ops[0].vector_index >= 0 else None
            if lane is None: raise Unlifted('vmov')
            return b.out.append(f'c->vf.s[{2 * d + lane}] = {b.r(i, ops[1].reg)};')
        if len(ops) == 2 and not kinds[0][1] and kinds[1][1]:      # core <- vfp
            k1, m = kinds[1][1]
            if k1 == 's': return b.w(b.rn(i, ops[0].reg), f'c->vf.s[{m}]')
            lane = ops[1].vector_index if ops[1].vector_index >= 0 else None
            if lane is None: raise Unlifted('vmov')
            return b.w(b.rn(i, ops[0].reg), f'c->vf.s[{2 * m + lane}]')
        if len(ops) == 3 and kinds[0][1] and kinds[0][1][0] == 'd':   # d <- r, r
            d = kinds[0][1][1]
            return b.out.append(f'c->vf.s[{2 * d}] = {b.r(i, ops[1].reg)}; c->vf.s[{2 * d + 1}] = {b.r(i, ops[2].reg)};')
        if len(ops) == 3 and kinds[2][1] and kinds[2][1][0] == 'd':   # r, r <- d
            m = kinds[2][1][1]
            b.w(b.rn(i, ops[0].reg), f'c->vf.s[{2 * m}]'); return b.w(b.rn(i, ops[1].reg), f'c->vf.s[{2 * m + 1}]')
        if len(ops) == 4 and kinds[0][1]:                             # s, s <- r, r
            b.out.append(f'c->vf.s[{kinds[0][1][1]}] = {b.r(i, ops[2].reg)}; c->vf.s[{kinds[1][1][1]}] = {b.r(i, ops[3].reg)};'); return
        if len(ops) == 4 and kinds[2][1]:                             # r, r <- s, s
            b.w(b.rn(i, ops[0].reg), f'c->vf.s[{kinds[2][1][1]}]'); return b.w(b.rn(i, ops[1].reg), f'c->vf.s[{kinds[3][1][1]}]')
        raise Unlifted('vmov ' + i.op_str)

    def vcvt(self, b, i, nm, ops, dts):
        if len(ops) != 2 or len(dts) != 2: raise Unlifted('vcvt (fixed point)')
        to, fr = dts
        (k0, d), (k1, m) = self.vreg(i, ops[0]), self.vreg(i, ops[1])
        src = {'f32': f'lr_gs(c, {m})', 'f64': f'lr_gd(c, {m})', 's32': f'(int32_t)c->vf.s[{m}]', 'u32': f'c->vf.s[{m}]'}.get(fr)
        if src is None: raise Unlifted(f'vcvt.{to}.{fr}')
        if to in ('f32', 'f64'):
            e = f'({"float" if to == "f32" else "double"}){src}'
            return b.out.append(f'lr_ps(c, {d}, {e});' if to == 'f32' else f'lr_pd(c, {d}, {e});')
        if to in ('s32', 'u32') and fr in ('f32', 'f64'):
            # VCVT rounds toward zero, VCVTR by FPSCR's mode; both saturate and give 0 for NaN (no C cast does)
            rnd = 'lr32_round_mode(c)' if nm == 'vcvtr' else '3'
            return b.out.append(f'c->vf.s[{d}] = lr_f2{to[0]}((double){src}, {rnd});')
        raise Unlifted(f'vcvt.{to}.{fr}')

# ==================================================================== selftest
# (name, mode, the instruction bytes as hex, what capstone must print first, initial state, expected state). State keys:
# rN, the flags N Z C V, Q, GE, dN (a double's bits), sN (a float's bits), m<addr> (a word in memory). Each snippet ends
# in bx lr (lr is set to a key no block has), so its block returns to the harness's lr32_go.
SEM = [
    ('adds: signed overflow sets V, not C', 'a', '020091e0', 'adds r0, r1, r2', dict(r1=0x7fffffff, r2=1), dict(r0=0x80000000, N=1, Z=0, C=0, V=1)),
    ('subs: a borrow clears C (ARM\'s carry is NOT borrow)', 'a', '020051e0', 'subs r0, r1, r2', dict(r1=0, r2=1), dict(r0=0xffffffff, N=1, Z=0, C=0, V=0)),
    ('subs: equal operands set Z and C', 'a', '020051e0', 'subs r0, r1, r2', dict(r1=5, r2=5), dict(r0=0, Z=1, C=1, N=0, V=0)),
    ('adcs: the carry in wraps to zero with C out', 'a', '0200b1e0', 'adcs r0, r1, r2', dict(r1=0xffffffff, r2=0, C=1), dict(r0=0, Z=1, C=1, V=0)),
    ('lsl by a register holding 32: zero, C from bit 0', 'a', '1102b0e1', 'lsls r0, r1, r2', dict(r1=0x80000001, r2=32), dict(r0=0, Z=1, C=1)),
    ('asr by a register holding 40: all sign bits, C = the sign', 'a', '5102b0e1', 'asrs r0, r1, r2', dict(r1=0x80000000, r2=40), dict(r0=0xffffffff, N=1, C=1)),
    ('rrx takes C in at the top and puts bit 0 out', 'a', '6100b0e1', 'rrxs r0, r1', dict(r1=3, C=1), dict(r0=0x80000001, C=1, N=1)),
    ('ror #4: C is the result\'s top bit', 'a', '6102b0e1', 'rors r0, r1, #4', dict(r1=8), dict(r0=0x80000000, C=1, N=1)),
    ('umlal adds the 64-bit product to r1:r0', 'a', '9203a1e0', 'umlal r0, r1, r2, r3', dict(r0=0xffffffff, r1=0, r2=2, r3=3), dict(r0=5, r1=1)),
    ('smull of a negative', 'a', '9203c1e0', 'smull r0, r1, r2, r3', dict(r2=0xfffffffe, r3=3), dict(r0=0xfffffffa, r1=0xffffffff)),
    ('clz of zero is 32', 'a', '110f6fe1', 'clz r0, r1', dict(r1=0), dict(r0=32)),
    ('uxtab rotates the byte operand first', 'a', '7204e1e6', 'uxtab r0, r1, r2, ror #8', dict(r1=0x100, r2=0xab00), dict(r0=0x1ab)),
    ('ubfx', 'a', '5102e7e7', 'ubfx r0, r1, #4, #8', dict(r1=0x12345678), dict(r0=0x67)),
    ('sbfx extends the field\'s sign', 'a', '5102a7e7', 'sbfx r0, r1, #4, #8', dict(r1=0xf80), dict(r0=0xfffffff8)),
    ('bfi keeps the other bits', 'a', '1104cfe7', 'bfi r0, r1, #8, #8', dict(r0=0xffffffff, r1=0x12), dict(r0=0xffff12ff)),
    ('ssat saturates and sets Q', 'a', '1100a7e6', 'ssat r0, #8, r1', dict(r1=300), dict(r0=127, Q=1)),
    ('usat of a negative is 0 and sets Q', 'a', '1100e8e6', 'usat r0, #8, r1', dict(r1=0xfffffffb), dict(r0=0, Q=1)),
    ('uadd8 sets GE per byte that carried', 'a', '920f51e6', 'uadd8 r0, r1, r2', dict(r1=0xff01ff01, r2=0x01010101), dict(r0=0x00020002, GE=0b1010)),
    ('sel picks bytes by GE', 'a', 'b20f81e6', 'sel r0, r1, r2', dict(r1=0xaaaaaaaa, r2=0x55555555, GE=0b1010), dict(r0=0xaa55aa55)),
    ('ldmib with writeback', 'a', '0600b0e9', 'ldmib r0!, {r1, r2}', dict(r0=0x2000, m0x2004=0x11, m0x2008=0x22), dict(r0=0x2008, r1=0x11, r2=0x22)),
    ('stmdb with writeback (push order)', 'a', '060020e9', 'stmdb r0!, {r1, r2}', dict(r0=0x2010, r1=1, r2=2), dict(r0=0x2008, m0x2008=1, m0x200c=2)),
    ('ldrd pre-indexed with writeback', 'a', 'd820e0e1', 'ldrd r2, r3, [r0, #8]!', dict(r0=0x2000, m0x2008=0xa, m0x200c=0xb), dict(r0=0x2008, r2=0xa, r3=0xb)),
    ('add pc, pc, r3, lsl #1 enters a ladder of loads and stores at the computed one', 'a', '83f08fe0083011e508300ce5043011e504300ce51eff2fe1',
     'add pc, pc, r3, lsl #1', dict(r3=2, r1=0x2010, r12=0x2110, m0x2008=0x11, m0x200c=0x22), dict(m0x2108=0, m0x210c=0x22)),
    ('a Thumb ladder entered at a computed step (mov pc) runs the steps from there, each under its IT condition', 't', '01a202ebc3039f46002918bf013000bf002918bf013000bf002918bf013000bf7047',
     'adr r2, #4', dict(r0=0, r1=1, r3=1), dict(r0=2)),
    ('Thumb-2 adc.w (S clear) leaves the flags as they were (capstone calls it flag-setting)', 't', '42eb0202', 'adc.w r2, r2, r2',
     dict(r2=0x80000000, C=0, Z=0, N=0, V=0), dict(r2=0, C=0, Z=0, N=0, V=0)),
    ('Thumb-2 adcs.w sets them', 't', '52eb0202', 'adcs.w r2, r2, r2', dict(r2=0x80000000, C=0), dict(r2=0, C=1, Z=1, V=1)),
    ('a relative-table switch takes the case its index names', 't', '022b11d802a151f823301944084700bf0d000000110000001500000001207047022070470320704709207047', 'cmp r3, #2', dict(r3=1, r0=0), dict(r0=2)),
    ('a relative-table switch past its bound takes the default', 't', '022b11d802a151f823301944084700bf0d000000110000001500000001207047022070470320704709207047', 'cmp r3, #2', dict(r3=7, r0=0), dict(r0=9)),
    ('an immediate capstone prints with its rotation (#16, #30) is the value it encodes (16 ror 30 = 0x40)', 'a', '100f81e2',
     'add r0, r1, #16, #30', dict(r1=0x100), dict(r0=0x140)),
    ('ldr with a subtracted scaled index', 'a', '020111e7', 'ldr r0, [r1, -r2, lsl #2]', dict(r1=0x2010, r2=2, m0x2008=0x77), dict(r0=0x77)),
    ('ldrsh sign-extends', 'a', 'f200d1e1', 'ldrsh r0, [r1, #2]', dict(r1=0x2000, m0x2000=0x80010000), dict(r0=0xffff8001)),
    ('ldrex then strex stores and reports 0', 'a', '9f3f91e1902f81e1', 'ldrex r3, [r1]', dict(r0=7, r1=0x2000, m0x2000=5), dict(r3=5, r2=0, m0x2000=7)),
    ('ldrexb then strexb store one byte', 'a', '9f3fd1e1902fc1e1', 'ldrexb r3, [r1]', dict(r0=0x1ff, r1=0x2000, m0x2000=0x11223344),
     dict(r3=0x44, r2=0, m0x2000=0x112233ff)),
    ('ldrexd then strexd store a doubleword', 'a', '9f2fb0e1924fa0e1', 'ldrexd r2, r3, [r0]', dict(r0=0x2000, m0x2000=1, m0x2004=2),
     dict(r2=1, r3=2, r4=0, m0x2000=1, m0x2004=2)),
    ('strex with no ldrex before it fails (1) and stores nothing', 'a', '902f81e1', 'strex r2, r0, [r1]', dict(r0=7, r1=0x2000, m0x2000=5), dict(r2=1, m0x2000=5)),
    ('vcvt.s32.f64 saturates', 'a', 'c10bbdee', 'vcvt.s32.f64 s0, d1', dict(d1=0x4202a05f20000000), dict(s0=0x7fffffff)),
    ('vcvt.s32.f64 of NaN is 0', 'a', 'c10bbdee', 'vcvt.s32.f64 s0, d1', dict(d1=0x7ff8000000000000, s0=5), dict(s0=0)),
    ('vcvt.s32.f64 truncates toward zero', 'a', 'c10bbdee', 'vcvt.s32.f64 s0, d1', dict(d1=0xc004000000000000), dict(s0=0xfffffffe)),
    ('vcmp with NaN then vmrs: unordered is C and V', 'a', '410bb4ee10faf1ee', 'vcmp.f64 d0, d1', dict(d0=0x7ff8000000000000, d1=0), dict(N=0, Z=0, C=1, V=1)),
    ('vneg flips the sign of a NaN and keeps its payload', 'a', '410bb1ee', 'vneg.f64 d0, d1', dict(d1=0x7ff8000000000123), dict(d0=0xfff8000000000123)),
    ('vmla.f64 adds the product', 'a', '020b01ee', 'vmla.f64 d0, d1, d2', dict(d0=0x3ff0000000000000, d1=0x4000000000000000, d2=0x4008000000000000), dict(d0=0x401c000000000000)),
    ('vmov r0, r1, d2 splits a double', 'a', '120b51ec', 'vmov r0, r1, d2', dict(d2=0x1122334455667788), dict(r0=0x55667788, r1=0x11223344)),
    ('Thumb IT: the condition holds, movne runs', 't', '012918bf0220', 'cmp r1, #1', dict(r0=0, r1=0), dict(r0=2)),
    ('Thumb IT: the condition fails, movne does not', 't', '012918bf0220', 'cmp r1, #1', dict(r0=0, r1=1), dict(r0=0)),
    ('Thumb 16-bit adds sets flags outside an IT block', 't', '8818', 'adds r0, r1, r2', dict(r1=0xffffffff, r2=1), dict(r0=0, Z=1, C=1)),
    ('Thumb tbb: case 1 of 3', 't', '0228dfe800f0020406000b2170470c2170470d217047', 'cmp r0, #2', dict(r0=1), dict(r1=12)),
]


def _snip(hexs, thumb):
    b = bytes.fromhex(hexs)
    return b + (b'\x70\x47' if thumb else b'\x1e\xff\x2f\xe1')    # bx lr


def selftest(run=True):
    import tempfile, shutil as _sh
    bad = []

    def arm(name, ok, got=''):
        print(('ok    ' if ok else 'FAIL  ') + name + ('' if ok else f'   [{got}]'))
        if not ok: bad.append(name)

    def lift(code, thumb, at=0x1000, extra=()):
        src = Src([(at, code)], [(at, at + len(code))], {key(at, thumb)} | set(extra))
        d = Disc(src); d.discover(); lf = Lifter(d)
        blocks = d.blocks(); lf.keys = {k for k, _ in blocks}
        return d, lf, {k: lf.block(k, ins) for k, ins in blocks}

    # ---- lift-level arms (no compiler)
    d, lf, bl = lift(bytes.fromhex('020821f2') + _snip('', False)[:4], False)
    arm('a NEON instruction stops by name (lr32_unlifted), never lifted as VFP', 'lr32_unlifted' in bl[0x1000] and 'NEON' in ' '.join(lf.unimpl), list(lf.unimpl))
    d, lf, bl = lift(_snip('012918bf0220', True), True)
    arm('an instruction inside an IT block is not a block entry, and runs under its condition',
        key(0x1004, True) not in d.entries and re.search(r'if \(!fZ\) \{ uint32_t (t\d+) = 0x2u; r0 = \1; \}', bl[key(0x1000, True)]) is not None,
        bl[key(0x1000, True)][-300:])
    d, lf, bl = lift(bytes.fromhex('000000ef') + _snip('', False), False)
    arm('svc ends its block and the next instruction is a block entry', key(0x1004, False) in d.entries and 'lr32_svc(c)' in bl[0x1000]
        and 'MUSTTAIL return B00001004a(c);' in bl[0x1000], bl[0x1000][-200:])
    d, lf, bl = lift(_snip('020091e0', False), False)
    d2, lf2, bl2 = lift(_snip('020081e0', False), False)
    arm('adds computes flags (lr_awc), add does not', 'lr_awc' in bl[0x1000] and 'lr_awc' not in bl2[0x1000])
    d, lf, bl = lift(bytes.fromhex('0228dfe800f0020406000b2170470c2170470d217047'), True)
    want = {key(0x100a, True), key(0x100e, True), key(0x1012, True)}
    arm('a tbb table bounded by its cmp gives its three cases, and the padding byte is not a case',
        want <= d.entries and key(0x1006, True) not in d.entries, sorted(hex(x) for x in d.entries))
    d, lf, bl = lift(bytes.fromhex('101b20ee') + _snip('', False), False)
    arm('vmov.32 d0[1], r1 (capstone calls it fmdhr) is lifted as VFP', 'c->vf.s[1] = r1;' in bl[0x1000], bl[0x1000][-200:])
    d, lf, bl = lift(bytes.fromhex('00f002f8') + _snip('', True)[:2] + b'\x00\x00' + _snip('', True), True)
    arm('bl in Thumb sets lr with the Thumb bit and goes straight to its target block',
        'r14 = 0x1005u' in bl[key(0x1000, True)] and 'MUSTTAIL return B00001008t(c)' in bl[key(0x1000, True)], bl[key(0x1000, True)][-200:])
    d, lf, bl = lift(bytes.fromhex('00f002f8') + _snip('', True)[:2] + b'\x00\x00' + _snip('', True), True, at=0xe0001000)
    arm('a call above 2 GB is followed (capstone gives the target as a negative number)',
        key(0xe0001008, True) in d.entries and 'B e0001008t'.replace(' ', '') + '(c)' in bl[key(0xe0001000, True)], sorted(hex(x) for x in d.entries))
    d, lf, bl = lift(bytes.fromhex('7847c046') + bytes.fromhex('1eff2fe1'), True, at=0xe0001000)   # bx pc; nop | (ARM) bx lr
    arm('Thumb bx pc goes to ARM code at the next word (a linker veneer): a known entry, and the block jumps there',
        key(0xe0001004, False) in d.entries and 'MUSTTAIL return B' + 'e0001004a(c)' in bl[key(0xe0001000, True)], bl[key(0xe0001000, True)][-200:])
    d, lf, bl = lift(bytes.fromhex('00c68fe2' '20ca8ce2' '98f1bce5'), False, at=0x20940)
    plt = '\n'.join(bl.values())
    arm('lld\'s ARM PLT entry (add ip, pc, #0, #12; add ip, ip, #32, #20; ldr pc, [ip, #0x198]!) adds 0x20000, and loads its GOT slot',
        '0x20948u + 0x0u' in plt and '0x20000u' in plt and '0x198u' in plt and '0x20u' not in plt, plt[-400:])
    got = bytes.fromhex('10a09fe5' '00608fe2' '06a08ae0' '0c009fe5' '00008ae0' '1eff2fe1' '00010000' '00000000' '19ffffff' '01207047')
    d, lf, bl = lift(got, False, at=0xe0001000)
    arm('an address made relative to a GOT the code computed first (ld.so\'s _start making _dl_fini: ldr sl; add r6, pc; add sl, sl, r6; '
        'ldr r0; add r0, sl, r0) is an entry, in the mode its bit 0 says', key(0xe0001024, True) in d.entries, sorted(hex(x) for x in d.entries))
    src = Src([(0xe0002000, bytes.fromhex('7047' '00bf' '01207047'))], [(0xe0002000, 0xe0002008)], {key(0xe0002000, True)}, ptrs={0xe0002005})
    d = Disc(src); d.discover()
    arm('a data word pointing into code (a fixed-address program\'s function table) makes an entry there', key(0xe0002004, True) in d.entries, sorted(hex(x) for x in d.entries))
    ac = bytes.fromhex('014b' '7b44' '7047' '00bf' '0a000000' '00000000' '0500a0e3' '1eff2fe1')
    d, lf, bl = lift(ac, True, at=0xe000a000)
    arm('Thumb code that computes an ARM function\'s address (ldr literal, add pc: how ld.so fills GOT[2]) makes that function an ARM entry',
        key(0xe000a010, False) in d.entries, sorted(hex(x) for x in d.entries))
    sw = bytes.fromhex('022b11d802a151f823301944084700bf0d000000110000001500000001207047022070470320704709207047')
    d, lf, bl = lift(sw, True, at=0xe0009000)
    cases = [key(0xe000901c + 4 * j, True) for j in range(3)]
    arm('a switch through a table of offsets from the table (adr, ldr.w [rB, rI, lsl #2], add, bx: GCC\'s PIC form) has its cases, '
        'its table is data, and its jump is not taken for an unexplained one', all(k in d.entries for k in cases) and 0xe0009010 in d.datab
        and not d.unexplained, (sorted(hex(x) for x in d.entries), d.unexplained))
    tl = bytes.fromhex('01a202ebc3039f46002918bf013000bf002918bf013000bf002918bf013000bf7047')
    d, lf, bl = lift(tl, True, at=0xe0015000)
    steps = [key(0xe0015008 + 8 * j, True) for j in range(3)]
    arm('a Thumb jump into a ladder (adr, add.w, mov pc: libgcc\'s division) in code with no function range: every step is an entry, no instruction inside an IT block is',
        all(k in d.entries for k in steps) and not any(key(0xe001500c + 8 * j, True) in d.entries for j in range(3)), sorted(hex(x) for x in d.entries))
    ladder = bytes.fromhex('83f08fe0' '083011e5' '08300ce5' '043011e5' '04300ce5' '1eff2fe1')
    d, lf, bl = lift(ladder, False, at=0xe0014a5c)
    arm('add pc, pc, r3, lsl #1 (glibc memcpy\'s ladder): every instruction after it to the run\'s end is an entry, the tail too',
        all(key(0xe0014a5c + 4 * j, False) in d.entries for j in range(1, 6)), sorted(hex(x) for x in d.entries))
    d, lf, bl = lift(bytes.fromhex('000000fa') + _snip('', False)[:4] + _snip('', True), False)
    arm('blx from ARM to a label switches to Thumb (the target key has bit 0)', key(0x1008, True) in d.entries, sorted(hex(x) for x in d.entries))

    th = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB); th.detail = True
    got = {hx: sets_flags(next(th.disasm(bytes.fromhex(hx), 0))) for hx in ('42eb0202', '52eb0202', '62eb0202', '8818', '0844')}
    itb = list(th.disasm(bytes.fromhex('18bf' + '8818'), 0))      # it ne; addne r0, r1, r2 (no flags inside an IT block)
    arm('the S bit is read from the mnemonic: adc.w and sbc.w do not set flags, adcs.w and 16-bit adds do, add inside an IT block does not',
        got == {'42eb0202': False, '52eb0202': True, '62eb0202': False, '8818': True, '0844': False} and not sets_flags(itb[1]), (got, itb[1].mnemonic))
    # ---- encodings: each SEM entry decodes to what it says, so a typo in this table fails here and not as a semantic arm
    enc_bad = []
    for name, mode, hx, first, _, _ in SEM:
        cs = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB if mode == 't' else capstone.CS_MODE_ARM)
        i = next(cs.disasm(bytes.fromhex(hx), 0x1000), None)
        if i is None or f'{i.mnemonic} {i.op_str}' != first: enc_bad.append((name, i and f'{i.mnemonic} {i.op_str}'))
    arm('every semantic arm\'s bytes are the instruction it names (capstone)', not enc_bad, enc_bad)

    # ---- semantic arms: the snippets lifted, compiled with a small harness, run, every expected value compared
    if not run or not shutil_which('clang'):
        print('la32 selftest: semantic arms not run (' + ('asked not to' if not run else 'no clang') + ')')
    else:
        T = tempfile.mkdtemp(prefix='la32-selftest.')
        try: _semantic(arm, T)
        finally: _sh.rmtree(T, ignore_errors=True)
    print('la32 selftest: ' + ('all passed' if not bad else f'FAILED {len(bad)}'))
    return 1 if bad else 0


def shutil_which(n):
    import shutil as _sh
    return _sh.which(n)


def _semantic(arm, T):
    import subprocess
    here = os.path.dirname(os.path.abspath(__file__)); lin = os.path.join(here, '..', '..', 'linux')
    chunks, seeds, cases = [], set(), []
    for k, (name, mode, hx, _, init, want) in enumerate(SEM):
        at = 0x8000 + 0x100 * k; th = mode == 't'      # code above the 0x2000 the memory arms use
        chunks.append((at, _snip(hx, th))); seeds.add(key(at, th)); cases.append((name, key(at, th), init, want))
    src = Src(chunks, [(a, a + len(b)) for a, b in chunks], seeds)
    d = Disc(src); d.discover(); lf = Lifter(d)
    files = lf.emit('sem', T)
    lines = ['#include "sem.h"', '#include <stdio.h>', '#include <stdlib.h>',
             'uint8_t *pe2_mem; volatile int lx32_sig_flag;',
             # the dispatcher: blocks of this unit by key, until the snippet's bx lr reaches the sentinel
             'extern const lr32_moddesc sem_mod;',
             'void lr32_go(cpu_t *c) { while (c->r[15] != 0xfffffff0u) { uint32_t k = c->r[15], j = 0;',
             '  while (j < sem_mod.count && sem_mod.map[j].key != k) j++;',
             '  if (j == sem_mod.count) { printf("no block %x\\n", k); return; } sem_mod.map[j].fn(c); return; } }',
             'void lr32_unlifted(cpu_t *c, uint32_t at, const char *w) { (void)c; printf("unlifted %x %s\\n", at, w); exit(2); }',
             'void lr32_trap(cpu_t *c, uint32_t k, int s) { (void)c; printf("trap %x %d\\n", k, s); exit(2); }',
             'int lr32_svc(cpu_t *c) { (void)c; return 0; }',
             'static int bad;', 'static void chk(const char *n, const char *w, uint64_t got, uint64_t want) {',
             '  if (got != want) { printf("FAIL %s: %s %llx, want %llx\\n", n, w, (unsigned long long)got, (unsigned long long)want); bad = 1; } }',
             # the code's own bytes are guest memory too (tbb reads its table from there)
             'static void load(void) {'] + [f'  {{ static const uint8_t b[] = {{{", ".join(str(x) for x in code)}}}; memcpy(pe2_mem + {at:#x}u, b, sizeof b); }}'
                                             for at, code in chunks] + ['}',
             'int main(void) { pe2_mem = calloc(1, 0x10000); cpu_t *c = calloc(1, sizeof *c);']
    flag = {'N': 'n', 'Z': 'z', 'C': 'c', 'V': 'v', 'Q': 'q', 'GE': 'ge'}

    def lval(k_):
        if k_ in flag: return f'c->{flag[k_]}'
        if k_[0] == 'r': return f'c->r[{int(k_[1:])}]'
        if k_[0] == 'd': return f'c->vf.d[{int(k_[1:])}]'
        if k_[0] == 's': return f'c->vf.s[{int(k_[1:])}]'
        if k_[0] == 'm': return f'*(uint32_t *)(pe2_mem + {int(k_[1:], 16)}u)'
        raise ValueError(k_)
    for name, k, init, want in cases:
        q = name.replace('"', "'").replace('\\', '')
        lines.append('  memset(c, 0, sizeof *c); memset(pe2_mem, 0, 0x10000); load(); c->r[14] = 0xfffffff0u; lr32_clrex();')
        for k_, v in init.items(): lines.append(f'  {lval(k_)} = {v:#x}ull;')
        lines.append(f'  {fname(k)}(c); bad = 0;')
        for k_, v in want.items(): lines.append(f'  chk("{q}", "{k_}", {lval(k_)}, {v:#x}ull);')
        lines.append(f'  if (!bad) printf("ok %s\\n", "{q}");')
    lines.append('  return 0; }')
    h = os.path.join(T, 'harness.c'); open(h, 'w').write('\n'.join(lines) + '\n')
    exe = os.path.join(T, 'sem')
    r = subprocess.run(['clang', '-O1', '-ffp-contract=off', '-Wno-everything', '-I', T, '-I', lin, h, os.path.join(lin, 'lr32_excl.c')]
                       + files + ['-o', exe], capture_output=True, text=True)
    if r.returncode: arm('the semantic harness builds', False, r.stderr[-600:]); return
    r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    got = r.stdout.splitlines()
    for name, k, init, want in cases:
        q = name.replace('"', "'").replace('\\', '')
        arm('lifted: ' + name, f'ok {q}' in got, next((g for g in got if q in g), r.stdout[-200:] or r.stderr[-200:]))


if __name__ == '__main__':
    if sys.argv[1:2] == ['--selftest']: sys.exit(selftest(run=os.environ.get('LA32_NORUN') != '1'))
    sys.exit(__doc__)
