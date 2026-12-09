"""la64.py: an arm64 Linux program's code -> LLVM IR over a guest register file (docs/LINUX.md 1, the arm64 route).

A Linux arm64 program cannot be re-linked into a Mac program as it is: the two AAPCS64 variants differ where it matters
(x18 is the platform's on macOS and the program's on Linux; variadic arguments travel in registers on Linux and on the
stack on Apple; long double is 128-bit on Linux and 64-bit on Apple; char is unsigned on both but va_list, TLS and
the system call instruction differ). So nothing of the Linux code runs as it was: every instruction is lifted, at
build time, into LLVM IR over a register file in memory (la_cpu, linux/la_cpu.h) and compiled by clang for the Mac's
processor (arm64-apple or x86_64-apple). Inside the program every convention stays Linux's, because the program's own
code implements it on the lifted registers; only the system call instruction (svc #0) and the thread pointer
(tpidr_el0) leave the program, into the Linux layer (linux/la_rt.c, linux/lx_sys.c).

The instruction semantics are a64sem.py (vendored, see vendor.py). This file decides what is a region (one LLVM
function per stretch of code from one start to the next), which addresses can be entered from outside a region
(starts, return addresses, the targets of branches between regions, every instruction of a region with an indirect
branch), and how control leaves a region: the registers it used go back to la_cpu, pc is set, and a guaranteed tail
call (musttail) goes to the target region or to la_go, the dispatcher. The host stack never grows with the guest's
calls, so longjmp, signal returns and threads see one flat dispatch loop.

Nothing runs at build time and nothing translates at run time: an address with no lifted code stops the program by
name (la_nocode), an instruction the semantics do not cover stops at that instruction by name (la_unlifted)."""
import sys; sys.dont_write_bytecode = True
import os, re, subprocess, struct

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import a64sem as S   # noqa: E402

# la_cpu (linux/la_cpu.h): the offsets the IR reads and writes. Changing one means changing both.
OFF_X, OFF_SP, OFF_PC, OFF_NZCV, OFF_TP, OFF_V, CPU_SIZE = 0, 248, 256, 264, 272, 288, 800
LA_BASE = 0x10000000000          # 1 TB, the same base as the x86-64 route (tools/elf2mac.py LX_BASE)

DATA = ('.word', '.short', '.byte', '.hword', '.xword', '<unknown>')
COND = re.compile(r'^(b|bc)\.(eq|ne|cs|hs|cc|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|al|nv)$')
TRAPS = {'brk': 5, 'udf': 4, 'hlt': 5, 'hvc': 4, 'smc': 4, 'eret': 4, 'dcps1': 4, 'dcps2': 4, 'dcps3': 4}
# system registers Linux user code may read; values a Linux kernel would give on a baseline Armv8.2 CPU
# DCZID_EL0 bit 4 (DZP): DC ZVA prohibited, so string functions use plain stores. CTR_EL0: 64-byte lines, both caches.
SYSREG_CONST = {'dczid_el0': 0x10, 'ctr_el0': 0x84448004, 'cntfrq_el0': 24000000, 'revidr_el1': 0, 'midr_el1': 0x410fd080,
                'mpidr_el1': 0x80000000}
# The hardware capabilities a lifted program is told it has (AT_HWCAP / AT_HWCAP2, Linux's bit numbers). Only what the
# lift carries on both slices and what tests/linux-a64/featdiff.py proved against this Mac's own processor, instruction
# by instruction (random registers and flags, every result register, NZCV and memory compared): a program that tests a
# bit picks the variant that uses it, so a bit offered for an instruction that is not carried, or carried wrong, would
# turn a working program into a stop or a wrong answer. Not offered: CPUID (no MIDR trap), SVE/SME (Apple has none
# outside streaming mode), PACA/PACG/BTI/MTE (protections the lifted code does not enforce), USCAT/SSBS/DIT (no
# instruction to carry), and every one whose probe failed (featdiff prints which).
HWCAP_BITS = {'FP': 0, 'ASIMD': 1, 'EVTSTRM': 2, 'AES': 3, 'PMULL': 4, 'SHA1': 5, 'SHA2': 6, 'CRC32': 7, 'ATOMICS': 8,
              'FPHP': 9, 'ASIMDHP': 10, 'CPUID': 11, 'ASIMDRDM': 12, 'JSCVT': 13, 'FCMA': 14, 'LRCPC': 15, 'DCPOP': 16,
              'SHA3': 17, 'SM3': 18, 'SM4': 19, 'ASIMDDP': 20, 'SHA512': 21, 'SVE': 22, 'ASIMDFHM': 23, 'DIT': 24,
              'USCAT': 25, 'ILRCPC': 26, 'FLAGM': 27, 'SSBS': 28, 'SB': 29, 'PACA': 30, 'PACG': 31}
HWCAP2_BITS = {'DCPODP': 0, 'SVE2': 1, 'FLAGM2': 7, 'FRINT': 8, 'I8MM': 13, 'BF16': 14, 'RNG': 16, 'BTI': 17}
HWCAP_ON = ('FP', 'ASIMD', 'AES', 'PMULL', 'SHA1', 'SHA2', 'CRC32', 'ATOMICS', 'FPHP', 'ASIMDHP', 'JSCVT', 'LRCPC',
            'DCPOP', 'SHA3', 'ASIMDDP', 'SHA512', 'ASIMDFHM', 'ILRCPC', 'FLAGM', 'SB')
# off, and why (tests/linux-a64/featdiff.py on Apple silicon): FCMA 6 of 1,200 results differ from the processor (fcmla NaN cases);
# ASIMDRDM, FRINT, SM3, SM4, I8MM, BF16 are not in the semantics
HWCAP2_ON = ('DCPODP', 'FLAGM2', 'RNG')
HWCAP = sum(1 << HWCAP_BITS[n] for n in HWCAP_ON)
HWCAP2 = sum(1 << HWCAP2_BITS[n] for n in HWCAP2_ON)

# the crypto and CRC instructions: the semantics lower them with x86-64 intrinsics; on the arm64 slice they are the
# same instruction again (aarch64 intrinsics)
A64_CRC = {'crc32b': ('crc32b', 'i32'), 'crc32h': ('crc32h', 'i32'), 'crc32w': ('crc32w', 'i32'), 'crc32x': ('crc32x', 'i64'),
           'crc32cb': ('crc32cb', 'i32'), 'crc32ch': ('crc32ch', 'i32'), 'crc32cw': ('crc32cw', 'i32'), 'crc32cx': ('crc32cx', 'i64')}
A64_DECL = ['declare <16 x i8> @llvm.aarch64.crypto.aese(<16 x i8>, <16 x i8>)',
            'declare <16 x i8> @llvm.aarch64.crypto.aesd(<16 x i8>, <16 x i8>)',
            'declare <16 x i8> @llvm.aarch64.crypto.aesmc(<16 x i8>)',
            'declare <16 x i8> @llvm.aarch64.crypto.aesimc(<16 x i8>)',
            'declare <16 x i8> @llvm.aarch64.neon.pmull64(i64, i64)', 'declare <8 x i16> @llvm.aarch64.neon.pmull.v8i16(<8 x i8>, <8 x i8>)'] + \
           [f'declare i32 @llvm.aarch64.{n}(i32, {t})' for n, t in A64_CRC.values()]
RT_DECL = ['declare i64 @la_get_fpsr()', 'declare void @la_set_fpsr(i64)', 'declare i64 @llvm.fshr.i64(i64, i64, i64)', 'declare i64 @la_rndr()', 'declare void @la_go(ptr)', 'declare i32 @la_svc(ptr, i64)', 'declare void @la_trap(ptr, i64, i32)',
           'declare void @la_unlifted(ptr, i64, ptr)', 'declare void @la_nocode(ptr, i64)', 'declare i64 @la_cntvct()']


# the x86-64 slice: the semantics lower AES, PMULL and CRC32C with these (every Intel Mac that runs macOS 14 has them)
X86_FEATURES = ['-msse4.2', '-maes', '-mpclmul']


def cflags(arch):
    return X86_FEATURES if arch == 'x86_64' else []


class Unlifted(Exception):
    pass


def objdump():
    for c in (os.environ.get('DAISY_OBJDUMP'), '/opt/homebrew/opt/llvm/bin/llvm-objdump'):
        if c and os.access(c, os.X_OK): return [c]
    return ['xcrun', 'objdump']


def disassemble(path, bias):
    """(address, mnemonic, operands) for every word of the executable sections, at the moved addresses: llvm-objdump
    resolves pc-relative operands (branch targets, adr, adrp pages, literal loads) at --adjust-vma, so every address
    the lifter sees is already where the program runs"""
    # --triple: the Apple syntax (`fadd.8h v0, v1, v2`, the arrangement on the mnemonic), which the semantics read;
    # the generic one (`fadd v0.8h, ...`) reaches only the scalar forms
    r = subprocess.run(objdump() + ['-d', '--triple=arm64-apple-macosx', f'--adjust-vma={bias:#x}', path], capture_output=True, text=True)
    if r.returncode: raise SystemExit(f'la64: objdump: {r.stderr.strip()[-500:]}')
    txt = re.sub(r'[ \t]*//[^\n]*', '', r.stdout)            # `// =64` notes
    # FEAT_FlagM's rmif/setf8/setf16 print no operands in Apple's syntax: read them from the word
    def flagm_ops(m):
        w, mn = int(m.group(2), 16), m.group(3)
        if mn == 'rmif': return f'{m.group(1)}rmif\tx{(w >> 5) & 31}, #{(w >> 15) & 63}, #{w & 15}'
        return f'{m.group(1)}{mn}\tw{(w >> 5) & 31}'
    txt = re.sub(r'^(\s*[0-9a-f]+:\s+([0-9a-f]{8})\s+)(rmif|setf8|setf16)[ \t]*$', flagm_ops, txt, flags=re.M)
    txt = re.sub(r'[ \t]*<[^>\n]*>', '', txt)                 # `<symbol+off>` notes after an address
    return S.parse(txt)


def branch_target(mn, ops):
    if not ops: return None
    m = re.match(r'^(0x[0-9a-f]+)$', ops[-1].strip())
    if not m: return None
    if mn in ('b', 'bl', 'cbz', 'cbnz', 'tbz', 'tbnz') or COND.match(mn): return int(m.group(1), 16)
    return None


# PRECISE: registers and pc in la_cpu before every instruction that can fault; BACKEDGE: a signal check on every loop
# branch. Both on in every build; the selftest turns each off once to show what it is for (its negative controls)
PRECISE, BACKEDGE = True, True


def faults(mn, ops):
    """an instruction that can take a memory fault: every load, store, atomic and exclusive (a memory operand), and
    DC ZVA. Prefetches never fault."""
    base = mn.partition('.')[0]
    if base in ('prfm', 'prfum', 'prfb', 'prfh', 'prfw', 'prfd'): return False
    if base == 'dc': return bool(ops) and ops[0].strip().lower() in ('zva', 'gzva', 'gva')
    return any('[' in o for o in ops)


def plan(insns, seeds, entry):
    """regions and entry points. seeds: addresses known to start code (symbols, pointers found in data and in
    adr/adrp pairs); returns (regions: [(start, [insn...])], entries: {address})"""
    code = [t for t in insns if t[1] not in DATA]
    at = {a for a, _, _ in code}
    starts = {entry} | {s for s in seeds if s in at}
    rets, cross = set(), []
    prev = None
    for a, mn, ops in insns:
        # the first word of each run of code (after data, or at a section's start) starts a region
        if mn not in DATA and (prev is None or prev[1] in DATA or a != prev[0] + 4): starts.add(a)
        prev = (a, mn, ops)
        if mn in DATA: continue
        t = branch_target(mn, ops)
        if mn == 'bl' and t in at: starts.add(t)
        if mn in ('bl', 'blr', 'blraa', 'blrab', 'blraaz', 'blrabz', 'svc'): rets.add(a + 4)
        # a system call a signal cut short restarts at its own svc (SA_RESTART); a fault resumes at the instruction
        # (retry) or the one after it (a handler that skips it), with the registers its signal frame gives back
        if mn == 'svc': rets.add(a)
        if faults(mn, ops) or mn in TRAPS: rets.update((a, a + 4))   # a trap's handler resumes past it, or at it
        if t is not None and mn != 'bl': cross.append((a, t))
    order = sorted(starts)
    regions, k, cur = [], 0, None
    region_of = {}
    for t in code:
        while k < len(order) and order[k] <= t[0]:
            cur = (order[k], []); regions.append(cur); k += 1
        if cur is None: continue
        cur[1].append(t); region_of[t[0]] = cur[0]
    regions = [r for r in regions if r[1]]
    entries = set(r[0] for r in regions) | {a for a in rets if a in region_of}
    for a, t in cross:
        if t in region_of and region_of.get(a) != region_of[t]: entries.add(t)
    for st, body in regions:
        if any(m in ('br', 'braa', 'brab', 'braaz', 'brabz') for _, m, _ in body):
            entries.update(a for a, _, _ in body)   # a jump table can land on any instruction of its region
    return regions, entries


def code_pointers(insns, at):
    """code addresses the instructions themselves compute: adr, and adrp + add on the same register"""
    out, page = set(), {}
    for a, mn, ops in insns:
        if mn == 'adr' and len(ops) == 2:
            m = re.match(r'^(0x[0-9a-f]+)$', ops[1].strip())
            if m and int(m.group(1), 16) in at: out.add(int(m.group(1), 16))
        elif mn == 'adrp' and len(ops) == 2:
            m = re.match(r'^(0x[0-9a-f]+)$', ops[1].strip())
            if m: page[ops[0]] = int(m.group(1), 16)
        elif mn == 'add' and len(ops) == 3 and ops[1] in page and ops[2].startswith('#'):
            try: v = page[ops[1]] + S.imm(ops[2])
            except Exception: v = None
            if v in at: out.add(v)
        if ops and ops[0] in page and mn != 'adrp': page.pop(ops[0], None)
    return out


class GuestLifter(S.Lifter):
    """the vendored semantics with the guest-register-file frame: one LLVM function per region, `void (ptr %cpu)`.
    Data instructions go through the vendored lift() one at a time; control transfer, svc and the thread pointer
    are this class's."""

    def __init__(self, start, insns, entries, region_starts, arch):
        self.region_body = [t for t in insns if t[1] not in DATA]
        super().__init__(insns, f'R_{start:x}', known=())
        self.start, self.arch, self._run = start, arch, False
        self.entries = sorted(a for a, _, _ in insns if a in entries) or [start]
        self.region_starts = region_starts
        self.unlifted = []
        self.nexit = 0
        at = {a for a, _, _ in self.region_body}
        lab = set(self.entries)
        for a, mn, ops in self.region_body:
            t = branch_target(mn, ops)
            if t in at and mn != 'bl': lab.add(t)
            if t is not None and mn != 'bl' or mn in ('cbz', 'cbnz', 'tbz', 'tbnz') or COND.match(mn):
                lab.add(a + 4)
        self.my_labels = {a for a in lab if a in at}

    # the vendored lift() ends a run it did not terminate with abi_ret(); here the run goes on
    def abi_ret(self, x0=None):
        if self._run: return
        raise Unlifted('a return outside the guest frame')

    def one(self, ins):
        """one instruction through the vendored semantics; None, or why it could not be lifted"""
        mark, n = len(self.body), self.n
        self.insns, self.labels, self.lo, self.hi, self._run = [ins], set(), ins[0], ins[0], True
        try:
            self.lift()
        except Exception as ex:   # the semantics raise NotImplementedError by name; any other failure is the same gap
            del self.body[mark:]; self.n = n
            return f'{ins[1]} {", ".join(ins[2])}: {type(ex).__name__}: {str(ex)[:160]}'
        finally:
            self._run = False
        if self.arch == 'arm64' and any('@llvm.x86.' in ln for ln in self.body[mark:]):
            del self.body[mark:]; self.n = n
            return f'{ins[1]}: only an x86-64 lowering in the semantics'
        return None

    # ---------------------------------------------------------------- leaving the region
    def store_mark(self):
        self.nexit += 1; self.e(f';;LASTORE{self.nexit}')

    def pcptr(self):
        p = self.t(); self.e(f'{p} = getelementptr inbounds i8, ptr %cpu, i64 {OFF_PC}'); return p

    def flush(self, a):
        """the registers written since the last flush point go to la_cpu, and pc names this instruction: a fault here
        then finds la_cpu exactly as the program left it before the instruction (linux/la_rt.c host_fault)"""
        self.nflush = getattr(self, 'nflush', 0) + 1
        # which registers: what any path from the last fault point (or an entry, where la_cpu is the truth) wrote,
        # found by region() over the region's own flow once every instruction is lifted (flush_sets)
        self.flush_at[self.nflush] = a
        self.e(f';;LAFLUSH{self.nflush}|')
        self.e(f'store i64 {a}, ptr {self.pcptr()}')

    def backedge(self, target):
        """a branch back inside this region (a loop): when a signal is waiting the loop leaves through la_go, which
        delivers it (a loop with no call and no system call would otherwise never reach a delivery point); the label
        the branch takes"""
        self.nexit += 1; k = self.nexit
        f = self.t(); self.e(f'{f} = load atomic i32, ptr @lx_sig_flag monotonic, align 4')
        c = self.t(); self.e(f'{c} = icmp ne i32 {f}, 0')
        self.e(f'br i1 {c}, label %SG{k}, label %L{target:x}, !prof !0')
        self.body.append(f'SG{k}:')
        self.store_mark()
        self.e(f'store i64 {target}, ptr {self.pcptr()}')
        self.e('musttail call void @la_go(ptr %cpu)'); self.e('ret void')

    def leave(self, target):
        """to an address: a constant (int) or an IR value (str)"""
        if isinstance(target, int) and target in self.my_labels:
            if BACKEDGE and target <= getattr(self, 'cur_a', -1): self.backedge(target); return
            self.e(f'br label %L{target:x}'); return
        self.store_mark()
        self.e(f'store i64 {target}, ptr {self.pcptr()}')
        callee = f'@R_{target:x}' if isinstance(target, int) and target in self.region_starts else '@la_go'
        self.e(f'musttail call void {callee}(ptr %cpu)')
        self.e('ret void')

    def cond_br(self, c, taken, nxt):
        self.nexit += 1
        back = BACKEDGE and taken in self.my_labels and taken <= getattr(self, 'cur_a', -1)
        tl = f'K{self.nexit}_{taken:x}' if back else f'L{taken:x}' if taken in self.my_labels else f'X{self.nexit}_{taken:x}'
        # the not-taken path is the next instruction: in this region a label, or (the branch ends the region, or data
        # follows it) a transfer like any other (found by lifting Debian's arm64 libc: 0x1000045357c)
        nl = f'L{nxt:x}' if nxt in self.my_labels else f'Y{self.nexit}_{nxt:x}'
        self.e(f'br i1 {c}, label %{tl}, label %{nl}')
        if tl.startswith('K'):
            self.body.append(f'{tl}:'); self.backedge(taken)
        elif not tl.startswith('L'):
            self.body.append(f'{tl}:'); self.leave(taken)
        if not nl.startswith('L'):
            self.body.append(f'{nl}:'); self.leave(nxt)

    def control(self, a, mn, ops):
        """True when this instruction is a control transfer, svc or a system register this class lowers"""
        nxt = a + 4
        if mn.startswith('bc.'): mn = 'b.' + mn[3:]
        if mn == 'b':
            self.leave(branch_target(mn, ops)); return 'term'
        if mn == 'bl':
            self.wr('x30', str(nxt)); self.leave(branch_target(mn, ops)); return 'term'
        if mn in ('blr', 'blraa', 'blrab', 'blraaz', 'blrabz'):
            t = self.rd(ops[0]); self.wr('x30', str(nxt)); self.leave(t); return 'term'
        if mn in ('br', 'braa', 'brab', 'braaz', 'brabz'):
            self.leave(self.rd(ops[0])); return 'term'
        if mn in ('ret', 'retaa', 'retab'):
            self.leave(self.rd(ops[0] if ops else 'x30')); return 'term'
        if COND.match(mn):
            self.cond_br(self.cond(mn.split('.')[1]), branch_target(mn, ops), nxt); return 'term'
        if mn in ('cbz', 'cbnz'):
            v = self.rd(ops[0]); c = self.t(); self.e(f'{c} = icmp {"eq" if mn == "cbz" else "ne"} i64 {v}, 0')
            self.cond_br(c, branch_target(mn, ops), nxt); return 'term'
        if mn in ('tbz', 'tbnz'):
            v = self.rd(ops[0]); b = S.imm(ops[1])
            s = self.t(); self.e(f'{s} = lshr i64 {v}, {b}')
            m = self.t(); self.e(f'{m} = and i64 {s}, 1')
            c = self.t(); self.e(f'{c} = icmp {"eq" if mn == "tbz" else "ne"} i64 {m}, 0')
            self.cond_br(c, branch_target(mn, ops), nxt); return 'term'
        if mn == 'svc':
            # every register goes to la_cpu (the call reads x8 and x0-x5; clone and rt_sigreturn read them all);
            # nonzero back: control moved (a signal frame, rt_sigreturn), pc says where
            self.store_mark()
            r = self.t(); self.e(f'{r} = call i32 @la_svc(ptr %cpu, i64 {nxt})')
            c = self.t(); self.e(f'{c} = icmp ne i32 {r}, 0')
            k = self.n; self.e(f'br i1 {c}, label %SVM{k}, label %SVC{k}')
            self.body.append(f'SVM{k}:'); self.e('musttail call void @la_go(ptr %cpu)'); self.e('ret void')
            self.body.append(f'SVC{k}:')
            p = self.t(); self.e(f'{p} = getelementptr inbounds i8, ptr %cpu, i64 {OFF_X}')
            v = self.t(); self.e(f'{v} = load i64, ptr {p}'); self.wr('x0', v)
            return 'cont'
        if mn in TRAPS:
            self.store_mark()
            self.e(f'store i64 {a}, ptr {self.pcptr()}')
            self.e(f'call void @la_trap(ptr %cpu, i64 {a}, i32 {TRAPS[mn]})'); self.e('unreachable')
            return 'term'
        if mn in ('mrs', 'msr') and len(ops) == 2:
            sr = (ops[1] if mn == 'mrs' else ops[0]).strip().lower()
            if sr == 'tpidr_el0':
                p = self.t(); self.e(f'{p} = getelementptr inbounds i8, ptr %cpu, i64 {OFF_TP}')
                if mn == 'mrs':
                    v = self.t(); self.e(f'{v} = load i64, ptr {p}'); self.wr(ops[0], v)
                else:
                    self.e(f'store i64 {self.rd(ops[1])}, ptr {p}')
                return 'cont'
            if mn == 'mrs' and sr in ('cntvct_el0', 'cntpct_el0', 'cntvctss_el0', 'cntpctss_el0'):
                v = self.t(); self.e(f'{v} = call i64 @la_cntvct()'); self.wr(ops[0], v); return 'cont'
            if mn == 'mrs' and sr in SYSREG_CONST:
                self.wr(ops[0], str(SYSREG_CONST[sr])); return 'cont'
            if sr == 'fpsr':
                # the cumulative floating-point exception flags: the host's own (the lifted code's floating point is the
                # host's instructions), read and written through the runtime (linux/la_rt.c la_fpsr)
                if mn == 'mrs':
                    v = self.t(); self.e(f'{v} = call i64 @la_get_fpsr()'); self.wr(ops[0], v)
                else:
                    self.e(f'call void @la_set_fpsr(i64 {self.rd(ops[1])})')
                return 'cont'
            if mn == 'mrs' and sr in ('rndr', 'rndrrs'):
                # FEAT_RNG: a random number, and NZCV = 0000 (success)
                v = self.t(); self.e(f'{v} = call i64 @la_rndr()'); self.wr(ops[0], v)
                for f in 'NZCV': self.e(f'store i1 false, ptr %{f}')
                return 'cont'
        if mn in ('chkfeat', 'xpaclri'):
            # hint-space instructions: CHKFEAT on a processor without FEAT_CHK leaves x16 as it is (no feature, such as
            # the guarded control stack, is on); XPACLRI strips a code from x30, which the lifted code never signs
            return 'cont'
        if mn in ('cfinv', 'rmif', 'setf8', 'setf16', 'axflag', 'xaflag'):
            return self.flagm(mn, ops)
        if mn.partition('.')[0] in ('pmull', 'pmull2') and mn.partition('.')[2] == '8h' and self.arch != 'arm64':
            return self.pmull8(mn, ops)
        if self.arch == 'arm64':
            return self.a64_native(mn, ops)
        return None

    def flagm(self, mn, ops):
        """FEAT_FlagM: cfinv inverts C; rmif rotates a register right and copies its low four bits into the flags the
        mask names (N=8, Z=4, C=2, V=1); setf8/setf16 set N from the top bit of the low byte/half, Z from it being
        zero, V from that bit xor the next one up, and leave C"""
        if mn in ('axflag', 'xaflag'):
            # FEAT_FlagM2 (the Arm ARM): axflag N=0 Z=Z|V C=C&!V V=0; xaflag N=!C&!Z Z=Z&C C=C|Z V=!C&Z
            f = {}
            for k in 'NZCV': f[k] = self.t(); self.e(f'{f[k]} = load i1, ptr %{k}')
            op = lambda x: (self.e(f'{self.t()} = {x}'), f'%t{self.n}')[1]
            if mn == 'axflag':
                nv = op(f'xor i1 {f["V"]}, true')
                out = dict(N='false', Z=op(f'or i1 {f["Z"]}, {f["V"]}'), C=op(f'and i1 {f["C"]}, {nv}'), V='false')
            else:
                nc, nz = op(f'xor i1 {f["C"]}, true'), op(f'xor i1 {f["Z"]}, true')
                out = dict(N=op(f'and i1 {nc}, {nz}'), Z=op(f'and i1 {f["Z"]}, {f["C"]}'), C=op(f'or i1 {f["C"]}, {f["Z"]}'),
                           V=op(f'and i1 {nc}, {f["Z"]}'))
            for k in 'NZCV': self.e(f'store i1 {out[k]}, ptr %{k}')
            return 'cont'
        if mn == 'cfinv':
            c = self.t(); self.e(f'{c} = load i1, ptr %C'); n = self.t(); self.e(f'{n} = xor i1 {c}, true')
            self.e(f'store i1 {n}, ptr %C'); return 'cont'
        if mn == 'rmif':
            v, sh, mask = self.rd(ops[0]), S.imm(ops[1]) & 63, S.imm(ops[2]) & 15
            r = self.t(); self.e(f'{r} = call i64 @llvm.fshr.i64(i64 {v}, i64 {v}, i64 {sh})')
            for bit, f in ((3, 'N'), (2, 'Z'), (1, 'C'), (0, 'V')):
                if not mask >> bit & 1: continue
                a = self.t(); self.e(f'{a} = lshr i64 {r}, {bit}')
                b = self.t(); self.e(f'{b} = trunc i64 {a} to i1'); self.e(f'store i1 {b}, ptr %{f}')
            return 'cont'
        w = 8 if mn == 'setf8' else 16
        v = self.rd(ops[0])
        top = self.t(); self.e(f'{top} = lshr i64 {v}, {w - 1}')
        n = self.t(); self.e(f'{n} = trunc i64 {top} to i1')
        lo = self.t(); self.e(f'{lo} = and i64 {v}, {(1 << w) - 1}')
        z = self.t(); self.e(f'{z} = icmp eq i64 {lo}, 0')
        up = self.t(); self.e(f'{up} = lshr i64 {v}, {w}')
        u1 = self.t(); self.e(f'{u1} = trunc i64 {up} to i1')
        vv = self.t(); self.e(f'{vv} = xor i1 {u1}, {n}')
        self.e(f'store i1 {n}, ptr %N'); self.e(f'store i1 {z}, ptr %Z'); self.e(f'store i1 {vv}, ptr %V')
        return 'cont'

    def pmull8(self, mn, ops):
        """pmull/pmull2 .8h on the x86-64 slice: eight carry-less 8x8 -> 16-bit products, written out (the semantics'
        own x86 lowering of this form differed from the processor in tests/linux-a64/featdiff.py)"""
        hi = mn.startswith('pmull2')
        reg = lambda o: o.strip().split('.')[0]
        lanes = ', '.join(f'i32 {k + (8 if hi else 0)}' for k in range(8))
        xs = []
        for o in ops[1:3]:
            q = self.vrd(reg(o), '16b')
            h = self.t(); self.e(f'{h} = shufflevector <16 x i8> {q}, <16 x i8> poison, <8 x i32> <{lanes}>')
            z = self.t(); self.e(f'{z} = zext <8 x i8> {h} to <8 x i16>'); xs.append(z)
        acc = 'zeroinitializer'
        for i in range(8):
            sp = lambda v: '<' + ', '.join([f'i16 {v}'] * 8) + '>'
            b = self.t(); self.e(f'{b} = lshr <8 x i16> {xs[1]}, {sp(i)}')
            b1 = self.t(); self.e(f'{b1} = and <8 x i16> {b}, {sp(1)}')
            m = self.t(); self.e(f'{m} = sub <8 x i16> zeroinitializer, {b1}')
            a = self.t(); self.e(f'{a} = shl <8 x i16> {xs[0]}, {sp(i)}')
            t = self.t(); self.e(f'{t} = and <8 x i16> {a}, {m}')
            n = self.t(); self.e(f'{n} = xor <8 x i16> {acc}, {t}'); acc = n
        self.vwr(reg(ops[0]), '8h', acc)
        return 'cont'

    def a64_native(self, mn, ops):
        """the crypto and CRC instructions on the arm64 slice: the same instruction again. The disassembly is Apple's
        syntax: `aese.16b v0, v1`, `pmull2.1q v0, v1, v2`"""
        base, _, arr = mn.partition('.')
        reg = lambda o: o.strip().split('.')[0]
        if base in ('aese', 'aesd') and arr in ('16b', ''):
            d, k = self.vrd(reg(ops[0]), '16b'), self.vrd(reg(ops[1]), '16b')
            r = self.t(); self.e(f'{r} = call <16 x i8> @llvm.aarch64.crypto.{base}(<16 x i8> {d}, <16 x i8> {k})')
            self.vwr(reg(ops[0]), '16b', r); return 'cont'
        if base in ('aesmc', 'aesimc') and arr in ('16b', ''):
            s = self.vrd(reg(ops[1]), '16b')
            r = self.t(); self.e(f'{r} = call <16 x i8> @llvm.aarch64.crypto.{base}(<16 x i8> {s})')
            self.vwr(reg(ops[0]), '16b', r); return 'cont'
        if base in ('pmull', 'pmull2') and arr == '8h':
            hi = base == 'pmull2'
            xs = []
            for o in ops[1:3]:
                q = self.vrd(reg(o), '16b')
                lanes = ', '.join(f'i32 {k + (8 if hi else 0)}' for k in range(8))
                e = self.t(); self.e(f'{e} = shufflevector <16 x i8> {q}, <16 x i8> poison, <8 x i32> <{lanes}>'); xs.append(e)
            r = self.t(); self.e(f'{r} = call <8 x i16> @llvm.aarch64.neon.pmull.v8i16(<8 x i8> {xs[0]}, <8 x i8> {xs[1]})')
            self.vwr(reg(ops[0]), '8h', r); return 'cont'
        if base in ('pmull', 'pmull2') and (arr == '1q' or ops[0].strip().endswith('.1q')):
            ix = 1 if base == 'pmull2' else 0
            xs = []
            for o in ops[1:3]:
                q = self.vrd(reg(o), '2d')
                e = self.t(); self.e(f'{e} = extractelement <2 x i64> {q}, i32 {ix}'); xs.append(e)
            r = self.t(); self.e(f'{r} = call <16 x i8> @llvm.aarch64.neon.pmull64(i64 {xs[0]}, i64 {xs[1]})')
            self.vwr(reg(ops[0]), '16b', r); return 'cont'
        if mn in A64_CRC:
            n, ty = A64_CRC[mn]
            c = self.t(); self.e(f'{c} = trunc i64 {self.rd(ops[1])} to i32')
            v = self.rd(ops[2])
            if ty == 'i32':
                w = self.t(); self.e(f'{w} = trunc i64 {v} to i32'); v = w
            r = self.t(); self.e(f'{r} = call i32 @llvm.aarch64.{n}(i32 {c}, {ty} {v})')
            z = self.t(); self.e(f'{z} = zext i32 {r} to i64'); self.wr(ops[0], z); return 'cont'
        return None

    # ---------------------------------------------------------------- the function
    def region(self):
        term, dead = True, 0
        self.flush_at, info = {}, []
        for ins in self.region_body:
            a, mn, ops = ins
            if a in self.my_labels:
                if not term: self.e(f'br label %L{a:x}')
                self.body.append(f'L{a:x}:'); term = False
            elif term:
                dead += 1; self.body.append(f'D{dead}_{a:x}:'); term = False   # unreachable unless a label says so
            self.cur_a = a
            fp = PRECISE and faults(mn, ops)
            if fp: self.flush(a)
            mark, n = len(self.body), self.n
            try:
                how = self.control(a, mn, ops)
            except Exception as ex:
                del self.body[mark:]; self.n = n
                how, why = None, f'{mn} {", ".join(ops)}: {type(ex).__name__}: {str(ex)[:160]}'
                self.stop(a, why); how = 'term'
            if how is None:
                why = self.one(ins)
                if why: self.stop(a, why); how = 'term'
            info.append((a, mn, ops, fp, mark, how))
            term = how == 'term'
        if not term:
            # running off the region's end continues into the next one (the start that ended it)
            self.leave(self.region_body[-1][0] + 4)
        if PRECISE: self.flush_sets = self.dirty_flow(info)
        return self.frame()

    def dirty_flow(self, info):
        """each fault point's registers to store: those some path reaching it wrote since the last fault point or a
        system call (which stores them all), never from an entry (la_cpu is the truth there). A forward data-flow over
        the region's instructions to a fixed point (a loop goes round until its sets stop growing)"""
        reg = re.compile(r'^\s*store \S+(?: \S+)?, ptr %(x\d+|sp|v\d+|[NZCV])$')
        ends = [k[4] for k in info[1:]] + [len(self.body)]
        at = {a: k for k, (a, *_r) in enumerate(info)}
        writes, clean, succ = [], [], []
        for k, (a, mn, ops, fp, mark, how) in enumerate(info):
            seg = self.body[mark:ends[k]]
            last = max((j for j, ln in enumerate(seg) if ln.strip().startswith(';;LASTORE')), default=-1)
            writes.append({m.group(1) for ln in seg[last + 1:] for m in [reg.search(ln)] if m})
            clean.append(last >= 0 and mn == 'svc')               # svc stores every register before the call
            nx = []
            if how != 'term' and k + 1 < len(info): nx.append(k + 1)
            if how == 'term':
                m_ = 'b.' + mn[3:] if mn.startswith('bc.') else mn
                t = branch_target(m_, ops)
                if t in at and t in self.my_labels and m_ != 'bl': nx.append(at[t])
                if (COND.match(m_) or m_ in ('cbz', 'cbnz', 'tbz', 'tbnz')) and k + 1 < len(info): nx.append(k + 1)
            succ.append(nx)
        din = [set() for _ in info]
        changed = True
        while changed:
            changed = False
            for k in range(len(info)):
                base = set() if (info[k][3] or clean[k]) else din[k]
                out = base | writes[k]
                for j in succ[k]:
                    if not out <= din[j]: din[j] |= out; changed = True
        return {mid: din[at[a]] for mid, a in self.flush_at.items()}

    def stop(self, a, why):
        self.unlifted.append((a, why))
        self.store_mark()
        self.e(f'store i64 {a}, ptr {self.pcptr()}')
        self.e(f'call void @la_unlifted(ptr %cpu, i64 {a}, ptr @la_why_{self.start:x}_{len(self.unlifted) - 1})')
        self.e('unreachable')

    def frame(self):
        body = self.body
        text = '\n'.join(body)
        used = sorted(set(re.findall(r'ptr %(x\d+|sp|v\d+)\b', text)), key=lambda r: (r[0], int(r[1:]) if r[1:].isdigit() else -1))
        flags = sorted(set(re.findall(r'ptr %([NZCV])\b', text)))
        head = [f'define void @R_{self.start:x}(ptr %cpu) {{', 'entry:']
        for r in [f'x{i}' for i in range(31)] + ['sp']:
            if r in used: head.append(f'  %{r} = alloca i64')
        for i in range(32):
            if f'v{i}' in used: head.append(f'  %v{i} = alloca <{S.SVL_B} x i8>')
        for i in range(16):
            if re.search(rf'%p{i}\b', text): head += [f'  %p{i} = alloca i64', f'  store i64 0, ptr %p{i}']
        if re.search(r'%za\b', text): head += [f'  %za = alloca [{S.SVL_B} x <{S.SVL_B} x i8>]',
                                               f'  store [{S.SVL_B} x <{S.SVL_B} x i8>] zeroinitializer, ptr %za']
        if '%zt0' in text: head += [f'  %zt0 = alloca <{S.SVL_B} x i8>', f'  store <{S.SVL_B} x i8> zeroinitializer, ptr %zt0']
        if '%svcargs' in text: head.append('  %svcargs = alloca [9 x i64]')
        if '%vaconv' in text: head.append('  %vaconv = alloca [24 x i8], align 16')
        for f in 'NZCV':
            if f in flags: head.append(f'  %{f} = alloca i1')
        # the registers this region touches come in from la_cpu
        for r in used:
            off = self.off(r)
            head.append(f'  %in_{r}p = getelementptr inbounds i8, ptr %cpu, i64 {off}')
            if r[0] == 'v':
                head += [f'  store <{S.SVL_B} x i8> zeroinitializer, ptr %{r}', f'  %in_{r} = load <16 x i8>, ptr %in_{r}p, align 1',
                         f'  store <16 x i8> %in_{r}, ptr %{r}']
            else:
                head += [f'  %in_{r} = load i64, ptr %in_{r}p', f'  store i64 %in_{r}, ptr %{r}']
        for k, f in enumerate('NZCV'):
            if f in flags:
                head += [f'  %in_{f}p = getelementptr inbounds i8, ptr %cpu, i64 {OFF_NZCV + k}', f'  %in_{f}b = load i8, ptr %in_{f}p',
                         f'  %in_{f} = trunc i8 %in_{f}b to i1', f'  store i1 %in_{f}, ptr %{f}']
        head.append(f'  %pc0p = getelementptr inbounds i8, ptr %cpu, i64 {OFF_PC}')
        head.append('  %pc0 = load i64, ptr %pc0p')
        cases = ' '.join(f'i64 {a}, label %L{a:x}' for a in self.entries if a in self.my_labels)
        head.append(f'  switch i64 %pc0, label %nocode [ {cases} ]')
        out = []
        written = set(re.findall(r'^\s*store \S+(?: \S+)?, ptr %(x\d+|sp|v\d+|[NZCV])$', text, re.M))
        for ln in body:
            s = ln.strip()
            if s.startswith(';;LAFLUSH'):
                tag = s[len(';;LAFLUSH'):].partition('|')[0]
                want = self.flush_sets.get(int(tag), written)
                for r in [r for r in used if r in want]:
                    off = self.off(r)
                    out.append(f'  %f{tag}_{r}p = getelementptr inbounds i8, ptr %cpu, i64 {off}')
                    if r[0] == 'v':
                        out += [f'  %f{tag}_{r} = load <16 x i8>, ptr %{r}', f'  store <16 x i8> %f{tag}_{r}, ptr %f{tag}_{r}p, align 1']
                    else:
                        out += [f'  %f{tag}_{r} = load i64, ptr %{r}', f'  store i64 %f{tag}_{r}, ptr %f{tag}_{r}p']
                for k, f in enumerate('NZCV'):
                    if f in flags and f in want:
                        out += [f'  %f{tag}_{f}p = getelementptr inbounds i8, ptr %cpu, i64 {OFF_NZCV + k}',
                                f'  %f{tag}_{f} = load i1, ptr %{f}', f'  %f{tag}_{f}z = zext i1 %f{tag}_{f} to i8',
                                f'  store i8 %f{tag}_{f}z, ptr %f{tag}_{f}p']
                continue
            if s.startswith(';;LASTORE'):
                tag = s[len(';;LASTORE'):]
                for r in used:
                    off = self.off(r)
                    out.append(f'  %o{tag}_{r}p = getelementptr inbounds i8, ptr %cpu, i64 {off}')
                    if r[0] == 'v':
                        out += [f'  %o{tag}_{r} = load <16 x i8>, ptr %{r}', f'  store <16 x i8> %o{tag}_{r}, ptr %o{tag}_{r}p, align 1']
                    else:
                        out += [f'  %o{tag}_{r} = load i64, ptr %{r}', f'  store i64 %o{tag}_{r}, ptr %o{tag}_{r}p']
                for k, f in enumerate('NZCV'):
                    if f in flags:
                        out += [f'  %o{tag}_{f}p = getelementptr inbounds i8, ptr %cpu, i64 {OFF_NZCV + k}',
                                f'  %o{tag}_{f} = load i1, ptr %{f}', f'  %o{tag}_{f}z = zext i1 %o{tag}_{f} to i8',
                                f'  store i8 %o{tag}_{f}z, ptr %o{tag}_{f}p']
            else:
                out.append(ln)
        tail = ['nocode:', '  call void @la_nocode(ptr %cpu, i64 %pc0)', '  unreachable', '}']
        whys = [f'@la_why_{self.start:x}_{k} = private unnamed_addr constant [{len(w) + 1} x i8] c"{ir_str(w)}\\00"'
                for k, (_, w) in enumerate(self.unlifted)]
        return '\n'.join(whys + head + out + tail) + '\n'

    @staticmethod
    def off(r):
        if r == 'sp': return OFF_SP
        if r[0] == 'x': return OFF_X + 8 * int(r[1:])
        return OFF_V + 16 * int(r[1:])


def ir_str(s):
    return ''.join(c if 0x20 <= ord(c) < 0x7f and c not in '"\\' else f'\\{ord(c) & 0xff:02X}' for c in s.encode('ascii', 'replace').decode())


def module_head(arch):
    triple = 'arm64-apple-macosx14.4.0' if arch == 'arm64' else 'x86_64-apple-macosx14.4.0'
    # every unit carries the same head: a function it defines must stay inside the unit, or two units (the program and
    # a kit library, linked into one Mac program) define it twice (__arm2x86_call_arm, found linking Debian's glibc)
    head = re.sub(r'^define (?!internal |private |linkonce)', 'define internal ', S._module_head(), flags=re.M)
    decl = RT_DECL + (A64_DECL if arch == 'arm64' else [])
    have = set(re.findall(r'^declare [^@]*@([\w.]+)\(', head, re.M))
    extra = [d for d in decl if re.search(r'@([\w.]+)\(', d).group(1) not in have]
    # lx_sig_flag (linux/la_rt.c): some thread may have a deliverable signal; !0: a loop's check is rarely taken
    return (f'target triple = "{triple}"\n' + head + '\n'.join(extra) + '\n@lx_sig_flag = external global i32\n'
            '!0 = !{!"branch_weights", i32 1, i32 4000}\n')


def lift(insns, seeds, entry, arch, shard=1500, tab='la_entries'):
    """the IR: [(name, text)] shards, plus the table of entries (@<tab>, its length @<tab>_n) and the list of what was
    not lifted"""
    regions, entries = plan(insns, seeds, entry)
    starts = {st for st, _ in regions}
    head = module_head(arch)
    shards, cur, unl, nins = [], [], [], 0
    decl_regions = []
    for st, body in regions:
        g = GuestLifter(st, body, entries, starts, arch)
        cur.append(g.region()); unl += g.unlifted; nins += len(g.region_body)
        if len(cur) >= shard:
            shards.append(cur); cur = []
    if cur: shards.append(cur)
    names = [f'R_{st:x}' for st, _ in regions]
    out = []
    for k, fns in enumerate(shards):
        defined = set(re.findall(r'^define void @(R_[0-9a-f]+)\(', ''.join(fns), re.M))
        ext = '\n'.join(f'declare void @{n}(ptr)' for n in names if n not in defined)
        out.append((f'la{k}.ll', head + ext + '\n' + '\n'.join(fns)))
    # entry address -> region function, sorted (la_go searches it)
    region_of = {}
    for st, body in regions:
        for a, _, _ in body: region_of[a] = st
    ent = sorted(a for a in entries if a in region_of)
    rows = ',\n  '.join(f'{{ i64, ptr }} {{ i64 {a}, ptr @R_{region_of[a]:x} }}' for a in ent)
    decls = '\n'.join(f'declare void @{n}(ptr)' for n in names)
    out.append((f'{tab}.ll', f'target triple = "{"arm64" if arch == "arm64" else "x86_64"}-apple-macosx14.4.0"\n' + decls +
                f'\n@{tab} = constant [{len(ent)} x {{ i64, ptr }}] [\n  {rows}\n]\n@{tab}_n = constant i64 {len(ent)}\n'))
    span = (min(a for a, _, _ in insns), max(a for a, _, _ in insns) + 4) if insns else (0, 0)
    return out, dict(regions=len(regions), entries=len(ent), instructions=nins, unlifted=unl, span=span)


# ---------------------------------------------------------------- the image
R_AARCH64_RELATIVE, R_AARCH64_IRELATIVE, R_AARCH64_ABS64, R_AARCH64_GLOB_DAT = 1027, 1032, 257, 1025


def image(e, data):
    """the program laid out at its run-time address: (bias, lo, size, img, seeds, problems). e: tools/elf2mac.py's Elf"""
    loads = [p for p in e.phdrs if p['type'] == 1]
    lo = min(p['vaddr'] for p in loads) & ~0xfff
    hi = (max(p['vaddr'] + p['memsz'] for p in loads) + 0xfff) & ~0xfff
    bias = LA_BASE - lo
    img = bytearray(hi - lo)
    for p in loads:
        r = p['vaddr'] - lo; img[r:r + p['filesz']] = data[p['offset']:p['offset'] + p['filesz']]
    xr = [(p['vaddr'] - lo, p['vaddr'] - lo + p['memsz']) for p in loads if p['flags'] & 1]
    incode = lambda v: any(a <= v - LA_BASE < b for a, b in xr)
    seeds, problems = set(), {}
    if e.type == 3:
        # position-independent: R_AARCH64_RELATIVE is written (value = base + addend), so a static-pie C library that
        # applies it again itself gets the same value; IRELATIVE is the library's own job (its resolvers are seeds)
        rela = []
        for tag, sz in ((7, 8), (23, 2)):     # DT_RELA/DT_RELASZ, DT_JMPREL/DT_PLTRELSZ
            if tag in e.dyn and sz in e.dyn:
                o = e.off(e.dyn[tag][0])
                if o is not None: rela += [struct.unpack_from('<QQq', data, o + 24 * k) for k in range(e.dyn[sz][0] // 24)]
        for off, info, add in rela:
            t = info & 0xffffffff
            if t == R_AARCH64_RELATIVE:
                struct.pack_into('<Q', img, off - lo, (add + bias) & (2 ** 64 - 1))
                if incode(add + bias): seeds.add(add + bias)
            elif t == R_AARCH64_IRELATIVE:
                if incode(add + bias): seeds.add(add + bias)
            elif t:
                problems.setdefault(f'relocation type {t}', []).append(off)
        if 36 in e.dyn:   # DT_RELR: added by the program's own start-up code, never written here (it would add twice)
            problems.setdefault('RELR relocations (the program applies them itself)', []).append(e.dyn[36][0])
    else:
        # fixed-address: every aligned quadword in the writable and read-only data that holds an address inside the
        # image moves, except the tail of a string (tools/elf2mac.py DiscElf.relocate does the same for x86-64)
        span_lo, span_hi = lo, hi
        for p in loads:
            if p['flags'] & 1: continue
            a0, a1 = p['vaddr'] - lo, p['vaddr'] - lo + p['filesz']
            for a in range(a0 + (-a0 & 7), a1 - 7, 8):
                v = struct.unpack_from('<Q', img, a)[0]
                if not span_lo <= v < span_hi: continue
                if a and 0x20 <= img[a - 1] < 0x7f:
                    bs = v.to_bytes(8, 'little').rstrip(b'\0')
                    if bs and all(0x20 <= c < 0x7f for c in bs): continue
                struct.pack_into('<Q', img, a, v + bias)
                if incode(v + bias): seeds.add(v + bias)
    for s in e.symbols('.symtab'):
        nm, val, sz, typ, bind, shn = s
        if typ == 2 and val and shn and incode(val + bias): seeds.add(val + bias)
    return bias, lo, len(img), img, seeds, problems
