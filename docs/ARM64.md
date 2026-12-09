# DAISY on arm64: native Apple silicon output

DAISY's output runs natively on Apple silicon: the rewritten code is compiled for arm64, and the same lift is compiled
for x86_64 for Intel Macs. This note describes how the arm64 output is made and checked.

## 1. The route: lift each basic block to C, compile with clang

The x86-64 path can re-emit most 32-bit instructions unchanged because the host CPU runs them. On arm64 every guest
instruction needs its meaning spelled out, so the rewriter's emitter is replaced by a lifter. Three routes were weighed:

| route | for | against |
|---|---|---|
| emit arm64 assembly directly | full control of registers | a register allocator, instruction selection and flag tricks written by hand; no optimizer |
| emit LLVM IR | the optimizer, exact types | IR is verbose to generate, version-sensitive (opaque pointers, intrinsics), hard to read when debugging |
| **emit C, compile with clang** | the same optimizer as IR; readable output; clang is already required (DAISY builds every app with it); `musttail` gives guaranteed tail calls | C's rules (aliasing, shifts) need care; compile time on big programs |

C was chosen. The output of `pe2mac/lift_a64.py` can be read next to the disassembly (each instruction is a comment
followed by its C), and the optimizer gets the same chance it would with hand-written IR.

**Discovery is shared.** The lifter imports the x86-64 rewriter's `PE` and `Rewriter` and runs the same `discover()`:
recursive descent, relocation candidates, Delphi tables, prologue scan. Both paths see exactly the same code, so a fix
to discovery helps both, and the two outputs can be compared instruction for instruction.

**One C function per basic block.** A block is `void B_<addr>(cpu_t *c)`. It loads the eight guest registers into C
locals, runs its instructions, stores them back and ends in a guaranteed tail call (`__attribute__((musttail))`):
to the next block for a direct branch, or to the dispatcher `a64_go` for a return or an indirect branch. A guest call is
a push of the return address and a jump, and a guest return is a pop and a dispatch, so the host stack never grows with
guest calls, recursion included. Inside a block the registers stay in arm64 registers; across blocks they go through
`cpu_t` (see 6 for the next step).

**Code addresses stay the original guest addresses.** A call pushes the original return address, vtables and callback
tables keep their values, `push offset func` pushes the original. Every indirect transfer looks its target up in the
block map (a hash table built at startup from each module's sorted map). There are no fixups, and code that inspects
its own return addresses (SEH, Delphi exception tables, `GetModuleHandleEx(FROM_ADDRESS)`) sees real addresses, which
is closer to Windows than the x86-64 path, where those are new code addresses.

**Flags are lazy.** A flag-setting instruction records `(op, result, a, b, carry-in)` in locals; a reader (`jcc`,
`setcc`, `cmovcc`, `adc`, `pushfd`) asks for one condition through `f_cond`. `op` is a compile-time constant at nearly
every reader, so clang folds `cmp eax, ebx; jl` into one signed compare. `inc`/`dec` keep CF by saving the previous
carry; shifts by zero leave the flags alone; `popfd`, `sahf`, `bt`, rotates and float compares write a raw flag word.
The rules come from the arm2x86 work in the other direction: the carry of `adc`/`sbb` is derived with the carry-in
(`res < a` is only valid for a two-input add), and every flag is computed at the operation's width.

## 2. Guest memory, the stack, x87/SSE, the native bridge

**The 4 GB window.** Measured on Apple silicon (macOS 26): an arm64 binary with a page zero smaller than 4 GB is killed
at exec, and with the normal page zero nothing can be mapped below 4 GB (`mmap` fixed fails, `mach_vm_allocate` fails).
The x86-64 path's identity mapping is impossible natively. So guest memory is a 4 GB window at `pe2_mem`, 4 GB aligned
(guest address `x` is host `pe2_mem + x`). Generated code addresses memory as `M + (uint32_t)addr`, which arm64 encodes
as one `ldr w, [xM, wA, uxtw]`, and 32-bit wraparound is exact. The first 64 KB of the window is inaccessible, so a null
pointer faults as on Windows. The layout inside the window is the x86-64 path's: modules from 0x01000000, stubs at
0x1f000000, the heap 0x20000000-0x9f000000.

**The runtime sees the same addresses.** `runtime/pe2.h` keeps its two macros: `P(x)` (guest to host) becomes
`pe2_mem + x`, and `A32(p)` (host to guest) stays a truncation for any pointer into the window, because the window is
4 GB aligned. The runtime already funnels guest pointers through these (about 940 `P()` uses), so it ports without
touching the Windows API code.

**Runtime statics stay guest-visible.** On x86-64 the runtime binary is linked at 0xa0000000, so a pointer to a static
(`&g_iob[1]`, `&g_argc`, a ctype table) can be handed to the program as is. arm64 binaries are always position
independent and `-image_base` is ignored, so instead the runtime's own image is aliased into the window at 0xa0000000
with `mach_vm_remap(copy = FALSE)`: the same physical pages at a second address. A write through either address is seen
through the other (measured). `A32()` maps an image pointer to its alias; any other pointer outside the window is
reported once per call site (`pe2_a32_bad`) rather than silently truncated.

**The stack.** The guest stack lives in the window (the TEB's stack, from the low heap). `esp` is an ordinary 32-bit
local; `push`/`pop` are a 4-byte store or load and an add, so a 16-bit push, `pop [esp+x]` and `push esp` keep their x86
meaning.

**x87** is a stack of 8 doubles with `top`, tags, control and status words. arm64 has no 80-bit type, so precision is
double (as MSVC itself uses with its default 53-bit precision control); `fld`/`fstp tbyte` convert to and from the 80-bit
memory format. Rounding follows the control word's RC field for `fistp` and `frndint`. Float compares set C0/C2/C3 for
`fnstsw ax; sahf`, and `fcomi` writes ZF/PF/CF directly. **SSE/SSE2** registers are 16-byte unions in `cpu_t`; scalar
and packed float, integer, shuffle, pack/unpack and conversion instructions are plain C on the lanes, which clang turns
into NEON where it can. Out-of-range float to int conversion gives 0x80000000 as on x86, not arm64's saturation.

**The native bridge.** Import address table entries point into the stub range (0x1f000000 + 16 x index), not at code.
When the dispatcher meets an address there it does what `glue.s`'s `_pe2_bridge` does: stores ecx for thiscall natives,
moves x87 or SSE arguments into the TEB for natives that take them, calls `pe2_dispatch(index, esp + 4)` (the arguments
in guest memory, read through the unchanged `uint32_t *a` convention), puts edx:eax and any float result back, pops the
return address and the stdcall bytes, and dispatches to the return address. Missing functions return 0 and keep the
stack right, as before.

**Native to guest.** `pe2_call_game` keeps its signature. It builds the call on the guest stack with a sentinel return
address and runs the dispatcher until a return reaches the sentinel, which ends the tail-call chain. A nested call (a
native the program called, calling back: a window procedure, a `qsort` comparator) runs below the program's current
`esp` and restores the caller's registers afterwards. Thread starts use the new thread's own stack. Each thread has its
own `cpu_t`.

**Threads and atomics.** `lock` instructions, `xchg` with memory, `xadd` and `cmpxchg`/`cmpxchg8b` use C11 atomics
(sequentially consistent).

**Memory order.** x86 is TSO: stores are seen in program order and no access passes an older load; only a load may
pass an older store to another address. Programs rely on that without any `lock`: a spinlock released with a plain
`mov`, double-checked initialisation, job queues and ring buffers that publish data and then an index. arm64 lets
loads and stores pass each other, and the C compiler that builds the lifted code may keep a guest value in a register
across a loop. `DAISY_A64_ORDER`, read by the lifter, chooses how guest loads and stores are written:

| policy | loads | stores | what is left out |
|---|---|---|---|
| `tso` (default) | acquire (`ldapr`) | release (`stlr`) | nothing: this is x86's order |
| `nostack` | acquire, plain for the stack | release, plain for the stack | an instruction whose only memory accesses go through esp/rsp (and push, pop, call, ret) |
| `none` | plain | plain | everything: the weak order of before, for single-threaded programs and for measuring the cost |

An acquire load followed by release stores is exactly TSO on arm64: the release keeps every earlier access before
the store, the acquire keeps every later access after the load, and a release store followed by an acquire (RCpc)
load to another address may still be reordered, which is x86's store buffer. The ordered helpers are the plain ones
with an `o` (`LD32o`, `ST32o`, ... in `runtime/arm64/x86cpu.h`); the lifter renames an instruction's accesses to them
(`Lifter.ordered`). `ldapr`/`stlr` need natural alignment, so a misaligned access, and the two halves of a 16-byte
one, take a plain access with a fence on the ordering side (`dmb ishld` after a load, `dmb ish` before a store).
Accesses through a raw pointer (the `rep movs`/`stos` fast paths, 80-bit x87 operands, 32-byte vectors, gathers) get
a release fence before the instruction and an acquire fence after it. Locked instructions are sequentially consistent
already and are left alone. Not ordered by any policy: memory the runtime's native code touches (it uses its own
synchronisation).

`nostack` is cheaper and almost always right, but not always: a thread that waits on a flag in its own stack frame,
set through a pointer by another thread, and then reads the data published with it, reads both through rsp, and
neither is ordered (the litmus test MPSTACK). rbp-based accesses are always ordered (with frame-pointer omission rbp
is a general register). `tools/build.py` keeps a lifted 32-bit module while it is newer than its sources and does not
record the policy, so a change of policy needs a fresh output folder (or the module objects removed).

`tests/arm64/litmus.c` (built by `build.sh` into `<out>/litmus`, run by `litmus.sh`) checks the order with two
threads and plain `mov`s, many rounds: message passing (also with 16-byte SSE data), load buffering, 2+2W and a
spinlock released by a plain store must never show the forbidden outcome; store buffering, which x86 allows, is the
witness that the threads overlap, and the `none` policy is the negative control.

## 3. What in runtime/ is portable

Measured by compiling every file with `-target arm64-apple-macos13` (before any change, only two errors):

- **Portable as is**: every Windows API file (k32, files, threads, sync, user32/gui32, GDI, Direct3D 9, DirectDraw,
  OpenGL, DirectSound, XAudio2, Steam, the C runtime). They see guest memory through `P()`/`A32()`.
- **x86-only, replaced**: `glue.s` (by `runtime/arm64/glue.c`), the crash handler's register dump (`loader.c`, now per
  architecture), the "host code below 4 GB" check, and the low-memory reservations (`pe2_claim`, the heap scan in
  `lowheap.c`), which the window replaces.
- **Adjusted for the window**: "is this pointer in low memory" tests that compared with 4 GB (`w32heap.h`,
  `steam32.c`, `w32glue.m`'s `w32_low`).
- **Still to review**: `w32glue.m`'s `is_guest` (it mixes host text addresses and guest addresses), the 15 places that
  cast a guest address to a pointer without `P()`, and `long double` callers (arm64's `long double` is `double`).

## 4. Building

```sh
python3 tools/build.py <game folder> <output folder> <program.exe> --auto --arch arm64      # or universal
DAISY_ARCH=arm64 app/convert.sh <game>                                                     # the app's path
```

`--arch universal` lifts and links both and joins them with `lipo`. The default stays `x86_64` until the arm64 path is
proven on real programs. Each module's arm64 object is cached beside the x86-64 one (`<module>.a64.o`).

## 5. Checking it

`tests/arm64/build.sh <out>` builds the test programs with clang and lld-link: `con32.c` as a 32-bit console program
twice (SSE2 floating point, and x87 only), `con32.c` as `con64.exe`, `seh64.c` (exceptions, setjmp/longjmp, threads,
fibers, callbacks, floating point through natives), and `win.c` as `win32.exe`/`win64.exe` (a window and its messages,
GDI drawn into a memory bitmap and read back, BitBlt and StretchBlt, a Direct3D 9 clear and triangle read back from the
render target).

`tests/arm64/diff.sh <32-bit exe dir> <work> <64-bit exe dir>` converts each program through both paths on an Apple
silicon Mac, runs both (x86-64 under Rosetta), and requires identical output; `con32.c` built natively is a third
answer, and a deliberately changed line must be caught. Programs named `win*` open a window and are skipped unless
`WINDOWED=1`; `NORUN=1` converts without running (a headless Mac), and `tests/arm64/runwin.sh <work>` later runs and
compares what was built, on a Mac with a display. `wingui32` is `win32.exe` built with the full 32-bit window layer.

`tests/arm64/certify.py <work>` is the instruction certifier: 2,063 instruction forms (every width and operand kind
the lifter handles: integer, flags, string, stack, SSE/SSE2 to SSE4.2, AVX/AVX2/FMA/BMI, x87, and every branch: jcc, jmp, loop, jecxz/jrcxz, call,
indirect jumps and calls, ret), 16 register, flag, xmm, x87 and memory states each, run as x86 code (Rosetta) and as
lifted arm64 code. Every general register, the defined flags, DF, every xmm register, MXCSR's control bits, 512 bytes
of memory, the x87 stack (top, tags, values, the control word, C0-C3 where the manual defines them) and, for a branch,
which way it went are compared. Transcendental x87 results are compared to 4 ulp. 32-bit forms are checked against the
same text assembled for 64-bit mode with 32-bit operands. A changed register, a branch taken the other way and a changed
x87 register must each be caught. Not covered: cpuid/rdtsc and MXCSR exception flags. Where Rosetta disagrees with the
Intel manual (cmpxchg's CF/PF/AF/SF/OF) the certifier says it did not compare them. An Intel Mac would be the better
truth.

The SSE4.2 string compares (`pcmpestri`, `pcmpestrm`, `pcmpistri`, `pcmpistrm`, legacy and VEX, and the REX.W forms
that read their lengths from rax/rdx) are certified at every imm8 element format x aggregation x polarity, with bit 6
both ways, against states built to match (a small alphabet, terminators at chosen elements, a needle copied into the
haystack, explicit lengths around 0, 8 and 16 of both signs). They are lifted through `s42_*` in
`runtime/arm64/x86cpu.h`, written from the manual's definition, so `a64_cpuid` offers SSE4.2 and an image that uses
them keeps AVX.

`tests/arm64/cbcall.py <work>` checks entries into the program from native code: three Windows x64 callbacks (int
and double arguments, two of them on the stack, an integer and a double result) are lifted and called by native arm64
functions through a typed entry, an entry made from the lifter's reading of the function, and the fault fallback.
Each must give the right value, the direct entries must take no fault, and the integer-only entry (the old behaviour)
must come out wrong.

`tests/arm64/speed.py <work> <bench dir>` times `con32`/`con64` and `con32.c` built with `-DBENCH` (its kernels in a
loop) natively for arm64, natively for x86-64 under Rosetta, through the DAISY x86-64 path and through the arm64 path:
medians of 5 runs, every variant must print the same.

