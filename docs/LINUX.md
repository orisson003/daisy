# DAISY for Linux programs: ELF onto Intel and Apple-silicon Macs

A Linux program (ELF x86-64 or arm64, loose or inside an AppImage, .deb, .rpm, tarball, snap
or Flatpak) becomes a native Mac program. As with Windows programs: the code is rewritten ahead of time, never
emulated, never translated while it runs. This note is the design of what is built.

## Where each piece lives

| piece | file |
|---|---|
| identify ELF and packages, JSON like intake | `tools/elf2mac.py identify` |
| unpack every package kind to a folder, rank the program to run | `tools/elf2mac.py unpack` / `rank` |
| system call table (x86-64 and arm64 numbers, one list) | `tools/elf2mac.py` `SYSCALLS` -> `linux/lx_sysnr.h` |
| the Linux layer: start-up, dispatcher, system calls | `linux/lx.h`, `linux/lx_rt.c`, `linux/lx_sys.c` |
| threads, fork, signals | `linux/lx_sig.c` (+ `LinuxLifter` in `tools/elf2mac.py`) |
| lift: static x86-64 ELF -> native arm64 Mac program | `tools/elf2mac.py build` |
| lift: static arm64 ELF -> native arm64 and x86_64 Mac program (route `lift-arm64`) | `tools/elf2mac.py build_a64`, `tools/a64lift/la64.py`, `linux/la_rt.c`, `linux/la_cpu.h` |
| lift: dynamic arm64 ELF (route `lift-arm64-dynamic`): build-time linker for AArch64 relocations, TLS variant I, bridges with AAPCS64 on the Linux side | `tools/elf2mac.py` `MACH`, `Link`, `build_a64`; `linux/la_rt.c`; `linux/lx_bridge.c` `la_bridge` |
| arm64 userland kit (Debian 13 libc6, libgcc-s1, libstdc++6 arm64, pinned) | `tools/elf2mac.py` `USERLAND_A64`, `userland_kit(mach='arm64')` |
| build-time dynamic linker: program + DT_NEEDED libraries as one lifted image | `tools/elf2mac.py` `Link`, `build --root` |
| glibc userland: ld.so lifted as one more module (section 2a) | `tools/elf2mac.py` `Link` (place-only), `linux/lx_sys.c` `vcall`, `linux/lx_rt.c` |
| Flatpak: an installed app's folder (with its runtime) | `tools/elf2mac.py` `flatpak_app`, `flatpak_runtime`, `unpack`; `tools/intake.py`; `app/convert.sh --kit` |
| intake hook: Linux drops routed to elf2mac, `kind: linux` | `tools/intake.py` `linux()`, `app/convert.sh` |
| dead loads keep their fault (precise mode) | `pe2mac/lift_a64.py` `Lifter.kept` |
| 32-bit ARM programs (armhf, armel): static and glibc sets, A32 and Thumb-2 with VFPv3 | `tools/a32lift/la32.py`, `tools/elf2mac.py` `build_arm`, `ArmImage`, `LinkArm`, `ARM_SYSCALLS` -> `linux/lr32_sysnr.h`; `linux/lr32_*.{h,c}` with the i386 layer built `LX32_ARM` |
| lift: riscv64 and ppc64le ELF, static and glibc (routes `lift-riscv64`, `lift-ppc64le`, each `-dynamic`) | `tools/glift/{core,rv64,ppc64}.py`, `tools/elf2mac.py build_a64` (`LIFT_ISA`), `linux/la_rt.c` built with `LA_ISA_RV64` / `LA_ISA_PPC64`, `linux/{rv_cpu.h,rv_fp.c,pp_cpu.h,pp_vec.c}` |
| riscv64 and ppc64el userland kits (Debian 13 libc6, libgcc-s1, libstdc++6, pinned) | `tools/elf2mac.py` `USERLAND_RV64`, `USERLAND_PPC64`, `RV64_DEV`, `PPC64_DEV`, `glift_sysroot` |
| i386 (32-bit x86) programs: static and glibc sets, the i386 layer | `tools/elf2mac.py` `build32`, `ElfImage32`, `Link32`, `Disc32`/`Lifter32`; `linux/lx32*.{h,c}`; `I386_SYSCALLS` -> `linux/lx32_sysnr.h` |

Tests (`tests/linux/build.sh <work>`): Linux programs with no C library, built by clang and ld.lld:
- `hello.c` as a fixed-address ELF and as a static-pie: prints its argv, reads a pointer table, grows brk, maps and
  unmaps memory, reads `fs:` after `arch_prctl`, calls uname and clock_gettime, does SSE double arithmetic, opens a
  file with Linux's AT_FDCWD, gets -ENOENT back as -2, sees its XDG folders under ~/Library, exits 42.
- `thread.c`: two threads (clone, and clone3 as glibc 2.34+ calls it first) with their own stacks and thread
  pointers, 100000 `lock xadd` each on a shared counter (200000 after), joined through the CLEARTID futex; gettid is
  not the pid in a thread, set_tid_address gives the pid on the main thread; then fork, the child's exit 7 read back
  by wait4. Five runs in a row, same result.
- `sig.c`: SIGSEGV from a load through 0xdead0000: the handler sees si_addr, SEGV_MAPERR and the exact rip, points
  rbx at good memory, returns, the load runs again and reads 1234 (retry); SIGFPE from `div` by zero: the handler
  moves rip past it and sets rax (skip); kill and tgkill to itself (SI_USER with the pid, SI_TKILL) taken before the
  call returns; r8, r9 and xmm0 the handler clears are back after rt_sigreturn; the signal is blocked in its own
  handler and unblocked after; SA_ONSTACK runs on the sigaltstack; a blocked signal waits and is taken when
  unblocked; alarm(1) brings SIGALRM from the Mac kernel. Negative control: the same fault with no handler kills the
  program (exit 139).
- `dyn/`: a PIE with PT_INTERP and DT_NEEDED liba.so, libb.so in a package folder. Start-up order is the program's
  preinit array, then libb's constructor, then liba's (it needs libb); b_func@LIBB_1 and b_func@@LIBB_2 bind by
  version; a data pointer in liba to b_func binds by name; an ifunc's resolver runs at start-up; the program's own
  TLS (local-exec), libb's TLS through __tls_get_addr, the same word through liba's initial-exec TPOFF64, liba's own
  general-dynamic TLS; libb's data and its RELATIVE pointer table. Negative control: without libb.so the link stops
  and names it.

## 1. The route by machine

| program | Apple silicon | Intel Mac | state |
|---|---|---|---|
| x86-64 ELF | lifted to arm64 by `pe2mac/lift_a64.py`, the same lifter as Windows 64-bit (B1) | the same lifted C compiled for x86_64 (one lift, `lipo` both); later the code kept as is with system call sites redirected (below) | runs: the `tests/linux` suite on Apple silicon (its Vulkan arm to run again after a fix), the static suite on Intel. OPEN: a dynamic glibc program from a package (.deb: Blob Wars) fails in the lifted ld.so (`_dl_map_object_from_fd`, a library's l_addr + l_ld unmapped); the dynamic/glibc suite on Intel not yet run |
| arm64 ELF | lifted arm64 -> LLVM IR -> arm64 (`tools/a64lift/la64.py`); never re-linked, below | the same lift compiled for x86_64 (one lift per slice, `lipo` both) | runs: static, static-pie and dynamic; a glibc program PASS on Apple silicon |
| i386 ELF | the 32-bit lifter (`lift_a64.py`, bits 32: the 32-bit Windows and Mac routes' own) with the Linux i386 ABI, in a 4 GB window (section 8b) | the same lifted C compiled for x86_64 | runs: a glibc program (libc, libm, pthreads, TLS) PASS on Apple silicon |
| 32-bit ARM ELF (armhf, armel) | A32 and Thumb-2 with VFPv3 lifted to C (`tools/a32lift/la32.py`, section 8d) in a 4 GB window, the i386 layer built for ARM | the same lifted C compiled for x86_64 | the static probe runs on both, equal to the Mac's own; the glibc set lifts and its run fails: ld.so's functions whose addresses only a data table holds are not yet found (OPEN, the discovery of data-word code pointers); NEON stops by name |
| riscv64 ELF (RV64GC + Zba, Zbb, Zbs, Zicond) | decoded and lifted to LLVM IR here (`tools/glift/rv64.py`), section 1b | the same lift compiled for x86_64 | runs: no-libc probes, fixed and static-pie, both slices; the glibc proof (`tests/linux-glift/glibc/proof.sh`), static and dynamic, PASS on Apple silicon; on Intel not yet run |
| ppc64le ELF (ELFv2, POWER8: VMX and VSX) | decoded and lifted to LLVM IR here (`tools/glift/ppc64.py`), section 1b | the same lift compiled for x86_64 | runs: no-libc probes, fixed and static-pie, both slices; the glibc proof (`tests/linux-glift/glibc/proof.sh`), static and dynamic, PASS on Apple silicon; on Intel not yet run |
| mips64el ELF (n64, MIPS64r2) | decoded and lifted to LLVM IR here (`tools/glift/mips64.py`), section 1c | the same lift compiled for x86_64 | runs: the no-libc probe, both slices; the glibc proof, static and dynamic, PASS on Apple silicon; on Intel not yet run |
| mipsel ELF (o32, MIPS32r2, FPXX) | the mips64el front end in window mode, on the 32-bit layer (`linux/lm32_rt.c`), section 1c | the same lift compiled for x86_64 | runs: the no-libc probe, both slices; the glibc proof static PASS on Apple silicon; dynamic failed (ld.so's lazy resolver found no map: return addresses above 2 GB were not sign-extended), fixed in 6982b39, its rerun pending |
| big-endian mips and ppc64 (ELFv1), sparc ELF; n32, FP32 and microMIPS objects | - | - | identified and refused by name; what a route needs is in section 1c |
| Flatpak (installed app, `.flatpak` bundle, `.flatpakref`) | the app's ELF by its machine's route above, its runtime's libraries beside it (`tools/ostree.py`, signatures by `tools/openpgp.py`) | the same | read and checked in the selftests (GLib reads the test data as GVariant normal form); a real Flathub app not yet converted |

**The lift (x86-64).** `ElfImage` lays an ELF out the way `Disc64` reads a PE (image by address, base, entry,
sections, empty PE directories), so the 64-bit discovery and emission run unchanged. `DiscElf` seeds discovery from
the entry point, function symbols, and every pointer into code that relocations or data hold, then runs `Disc64`'s
recursive descent and jump-table reading. `LinuxLifter` changes exactly two ABI facts: `syscall` becomes
`lx_syscall(c, next)` (registers synced to `cpu_t` and reloaded, as `cpuid` is), and `fs:` (Linux's thread pointer)
reads `c->fsbase` where Windows reads `gs:`. Everything else (flags, SSE, x87, locked instructions, block chaining,
original guest addresses) is the shared lifter's, certified by `tests/arm64/certify.py`.

**Moving the image.** Apple silicon reserves the first 4 GB, so a Linux program's addresses move to 1 TB
(`LX_BASE`, the arm64 base `tools/daisy64.py` uses). Static-pie and PIE programs move exactly by their relocations
(RELA is written as base + addend, so a static-pie glibc that applies them again gets the same values). A
fixed-address program (ET_EXEC, how `gcc -static` links) has no relocations left; it moves the way `Disc64.rebase`
moves a MinGW program without relocations: aligned quadwords in its data that hold image addresses move (except
string tails), and so do its code's absolute operands (`Lifter.ea`/`rd` via `moved`, plus `mov r32, imm32` and
`push imm32` in `LinuxLifter`). That is a heuristic; a program linked with `--emit-relocs` or as static-pie is exact.

**Intel, kept as is (later, a speed step).** The x86-64 code would run in place, as Windows x86-64 programs do on
Intel today. A `syscall` site is 2 bytes and cannot hold a jump; with Linux numbers in rax the Mac kernel sees an
invalid call class. Whether that arrives as a catchable SIGSYS with the registers in the signal context (then the
handler runs the Linux call and resumes at rip+2) must be measured on an Intel Mac before it is relied on.

**arm64, lifted.** A re-link was the first design and is wrong: Linux's AAPCS64 is
not Apple's. x18 is the program's on Linux and the platform's on macOS (the kernel may clear it); variadic arguments
travel in registers on Linux and on the stack on Apple, and Linux's `va_list` is a five-field structure where Apple's
is a pointer; `long double` is 128-bit on Linux and 64-bit on Apple; the thread pointer and the system call
instruction differ. So the code is rewritten like the x86-64 route's, never run as it was:

- `tools/a64lift/a64sem.py` is the instruction semantics of the arm64 -> LLVM IR lifter, vendored (comments and
  docstrings removed by `tools/a64lift/vendor.py`, its own 360-arm selftest kept and run by elf2mac's).
- `tools/a64lift/la64.py` gives it a guest frame: every register lives in `la_cpu` (`linux/la_cpu.h`); code is cut into
  regions (one LLVM function each, from one start to the next: the entry point, function symbols, `bl` targets, code
  pointers found in data and in `adr`/`adrp`+`add` pairs); a region loads the registers it uses, runs, stores them
  back and leaves by a guaranteed tail call (`musttail`) to the target region or to `la_go`, the dispatcher. Entry
  points are region starts, return addresses, targets of branches between regions, and every instruction of a region
  with an indirect `br` (a jump table can land anywhere in it). The host stack never grows with the guest's calls.
- Inside the program every Linux convention stays as it was, because the program's own code implements it on the
  lifted registers: x18 is an ordinary register, variadic calls and `va_list` are Linux's, `long double` is libgcc's
  soft-float on the program's own memory, `char` stays unsigned. Only three things leave the program: `svc #0`
  (`la_svc`: `x8` through `lx_a64_ids` to `lx_sys`, the same layer the x86-64 route uses, with `lx_abi_a64` set for
  what differs: the four open flags arm64 numbers differently, the 128-byte `struct stat`, uname's machine), the
  thread pointer (`tpidr_el0` reads and writes `la_cpu.tp`), and the generic timer (`cntvct_el0` at 24 MHz).
- `la_rt.c` is the start-up (image at 1 TB as for x86-64, the arm64 Linux stack and auxiliary vector with
  `AT_HWCAP` from `la64.HWCAP`), threads (`clone`, `clone3`: the generic argument order flags, stack, ptid, tls,
  ctid; CLEARTID futex wake), `fork`/`wait4`, and signals (handlers run on the guest stack with an arm64
  `rt_sigframe`: siginfo, ucontext with the registers and an `fpsimd_context`; the return goes through a fixed address
  `la_go` turns into `rt_sigreturn`).
- Signals, precisely: before every instruction that can fault (a load, store, atomic,
  exclusive, DC ZVA) the lift stores its pc and the registers some path wrote since the last such point (`la64.flush`,
  the set from a data-flow over the region, `dirty_flow`), and that instruction and the next are entry points. A host
  SIGSEGV/SIGBUS inside lifted code with a program handler leaves the lifted frames (`siglongjmp` to the thread's
  `la_run`) and the handler gets an arm64 frame with `si_addr`, `fault_address`, pc on the faulting instruction and
  every register as the program left it; it can skip, retry or longjmp. `brk` and `udf` go to SIGTRAP/SIGILL handlers
  the same way. A fault in the layer itself, or with no handler, or blocked, stops by name (exit 128 + signal).
  Handlers run on the sigaltstack with SA_ONSTACK (`sigaltstack`: EPERM while on it, ENOMEM under 5120 bytes,
  SS_DISABLE; `uc_stack` filled). Asynchronous signals are taken at the next region jump, on every loop back-edge
  (`lx_sig_flag`, `la64.backedge`), and on the way back from a system call; a posted signal wakes the thread(s) out of a
  blocking Mac call (SIGINFO via `pthread_kill`, Mac handlers installed without SA_RESTART), and with the program's
  SA_RESTART the call runs again from its svc with x0 restored, else it returns -EINTR. Proof:
  `tests/linux-a64/sigprobe.c` on both slices, with three negative controls (no handler: exit 139; no back-edge check:
  the spinning loop never takes the signal; no flush: the frame's x19/pc are wrong).
- The x86_64 slice is compiled with SSE4.2, AES-NI and PCLMUL (the semantics lower CRC32C, AES and PMULL with them; every
  Intel Mac macOS 14 runs on has them). On the arm64 slice those instructions are lowered to the arm64 intrinsics.
- Fails loud, never quiet: an instruction the semantics do not cover becomes `la_unlifted` at that address (named in the
  build log and at run time); a computed transfer to an address with no lifted code stops in `la_nocode` with the
  address and x30; a fault with no program handler stops with the address.

**Dynamic arm64 programs.** The same build-time linker as x86-64 (`Link`),
told the machine by the program's ELF header (`MACH`): relocation numbers by meaning (RELATIVE 1027, ABS64 257,
GLOB_DAT 1025, JUMP_SLOT 1026, COPY 1024, TLS_DTPMOD64 1028, TLS_DTPREL64 1029, TLS_TPREL64 1030, TLSDESC 1031,
IRELATIVE 1032), Debian's aarch64 library folders, and the kit's slots (`KIT_SLOTS_A64`, ld-linux-aarch64.so.1 first).
- With glibc (every real program): placed, not relocated, as for x86-64 (section 2a): ld.so is lifted with the rest and
  does relocations, TLS (variant I), TLS descriptors, IRELATIVE, the inits and dlopen itself at run time; the process
  starts at ld.so's entry with AT_BASE, and `vcall` (lx_sys.c) answers its open/read/mmap of the build set's files.
  Each kit library in its slot is its own unit, lifted once and kept in the lift cache (`...linux-lift-a64`); the
  program and the package's libraries are one more unit; `la_go` finds the unit by address (`la_units`).
- Without glibc: relocated here. TLS variant I: a 16-byte TCB at tp, the program's block at tp + 16 rounded up to its
  alignment, each library's after it (`tpoff` positive). A TLS descriptor gets the runtime's static resolver
  (`LX_STUB_TLSDESC`: x0 = the descriptor's second word) and the offset from tp. IRELATIVE resolvers (and ifuncs reached
  through GLOB_DAT/JUMP_SLOT) run at start-up with x0 = AT_HWCAP | _IFUNC_ARG_HWCAP and x1 = the `__ifunc_arg_t`, then
  the inits, then the entry (`la_rt.c` main, guest calls through `la_guest_call` and the HOST_RET stub).
- Bridged libraries: the stub is `mov x16, x8; mov x8, LX_BRIDGE_NR + id; svc #0; ret`, built for aarch64, and
  `la_bridge` (lx_bridge.c) reads Linux's AAPCS64 and calls the Mac function with the host's rules. The classes come
  from the headers read with clang's aarch64 Linux layouts (`c_api(..., mach='arm64')`): `L` long double (binary128 in a
  q register on Linux; a double on Apple arm64, x87 extended in memory on Intel), `wN`/`WN` a floating-point aggregate
  of N floats/doubles (one v register per member on both arm64 sides; packed in xmm0/xmm1 on Intel, refused over 16
  bytes there), `X<size>;` a result over 16 bytes through x8 (the stub keeps it in x16), integers past the eighth packed
  at natural size on Apple arm64 and in 8-byte slots on Intel, char unsigned. A printf-like call (`F.`) is read by its
  format: each conversion from the next x or v register or the caller's stack (Linux's variadic rule), passed on Apple
  arm64 as 8-byte stack slots (Apple's variadic rule) and on Intel as registers then an overflow block in order (SysV);
  a conversion only glibc has (%m) is formatted by the program's own vsnprintf through a Linux `va_list`
  (`__stack, __gr_top, __vr_top, __gr_offs, __vr_offs`). A structure of mixed float and integer members by value is
  refused by name at build time.
- Proof without glibc (`tests/linux-a64/dyn`, in the selftest, Apple silicon, both slices, the x86_64 one under
  Rosetta): the program and its own library (TLS read through a descriptor and initial-exec from the program, an ifunc
  picked by AT_HWCAP, an init array, data through the GOT, a function-pointer table) and a bridged library answered by
  a Mac dylib: long double in and out, a three-float and a two-double aggregate in and out, a 40-byte result through
  x8, a ninth argument on the stack, and `br_format(buf, n, "%d|%s|%.2f|%Lf|%ld|%c|%x", ...)`. Output equal to
  `dynprog.expect`, exit 9.
- glibc, measured here without running it: `tests/linux-a64/glibc/gprog.c` (printf, malloc, libm, two pthreads with
  TLS and a mutex, dlopen of `libgplug.so`, long double printf) builds against the pinned sysroot (`a64_sysroot`), and
  `Link` places it with ld.so, libc, libm in their slots and finds `libgplug.so` to dlopen, nothing unresolved. Every
  distinct instruction shape of Debian 13's arm64 ld.so (433), libm (497) and libc (933) lifts and compiles on both
  slices (`tests/linux-a64/shapes.py`), except the guarded-control-stack, MOPS and POE instructions, which only run when
  AT_HWCAP2 offers those (it does not) and stop by name if reached. Lifting all of libc (~300,000 instructions) and
  running the program: `DAISY_PY=<python 3.9+> sh tests/linux-a64/glibc/proof.sh` on a build Mac (one command: fetches the
  pinned arm64 kit, takes the prebuilt test program in `tests/linux-a64/glibc/prebuilt` (no cross compiler or ld.lld
  needed; `DAISY_A64_REBUILD=1` rebuilds it), lifts, runs, compares, prints PASS or the diff; stops first when swap is
  over 85% or free memory under 10%). A first
  partial run lifted libm (77,590 instructions, 18 s) and libc (299,878; 24 not lifted, all guarded-control-stack and
  MOPS forms) and stopped compiling libc on a conditional branch whose not-taken path starts the next region; fixed
  (`GuestLifter.cond_br`, with a selftest arm).

**Bridges for x86-64 programs: every SysV case.** `c_api` reads the headers with the program's
own x86-64 Linux layouts and classifies each structure by value per eightbyte (`sysv_classes`): `E<size>:<classes>:<host
aggregate>;` up to 16 bytes (each eightbyte INTEGER `i` or SSE `s`, and `f<n>`/`d<n>` when the Mac's arm64 ABI passes it
as an aggregate of floats), `M<size>,<align>;` over 16 bytes or with a long double (on the stack by value as an
argument; through the hidden pointer in rdi as a result, rax naming it), `L` a long double (x87 80-bit in a 16-byte stack
slot; returned in st(0)). `lx_bridge` reads the arguments by SysV (registers, then the stack in argument order) and
places them by the host's ABI: Apple arm64 (x0-x7, v0-v7, aggregates of floats one member per v register, other
aggregates in x registers, larger ones by reference, the stack packed) or SysV again on an Intel Mac (six general,
eight SSE, then stack words; a long double native). Results come back to rax/rdx and xmm0/xmm1 by class. Proof:
`tests/linux/brx` (floats and doubles interleaved with integers, three floats, two doubles, a double+long, a float+int, a
40-byte structure as argument and result, long double in and out, a ninth argument on the stack) on both slices, in the
selftest when capstone is there. Also found: since the arm64 route's merge every x86-64 Linux build failed to link
(`la_guest_call` from `la_bridge`); weak stand-ins in `lx_bridge.c` now. On arm64, a structure up to 16 bytes mixing
float and integer members is carried in x registers (both AAPCS64s agree), no longer refused.

**The processor features offered (AT_HWCAP, `la64.HWCAP_ON`).** FP, ASIMD, AES, PMULL, SHA1, SHA2, CRC32, ATOMICS (LSE),
FPHP, ASIMDHP, JSCVT, LRCPC, DCPOP, SHA3, ASIMDDP, SHA512, ASIMDFHM, ILRCPC, FLAGM, SB; AT_HWCAP2: DCPODP, FLAGM2, RNG.
Each one but RNG is proved by `tests/linux-a64/featdiff.py` against the processor: its
instructions run natively and lifted, 300 random register, flag and memory states each, every result compared, on the
arm64 slice and the x86_64 slice. Found and fixed by it: the semantics' x86 lowering of `pmull .8h` and their
`axflag`/`xaflag` (rewritten in la64), and FlagM's operands, which Apple's disassembly syntax does not print (read from
the word). RNG (`rndr`) has no reference on an M1 and is offered as what it is: random bits and NZCV 0000. Not offered:
FCMA (6 of 1,200 `fcmla` results differ in NaN cases: the selftest's negative control), ASIMDRDM, FRINT, SM3, SM4,
I8MM, BF16 (not in the semantics), CPUID, SVE/SME, PACA/PACG/BTI/MTE, USCAT, SSBS, DIT. FPSR is the host's own
(`la_get_fpsr`/`la_set_fpsr`: FPSR on arm64, MXCSR's flags on Intel), FPCR goes to the host's rounding and flush-to-zero
(`__arm2x86_set_fpcr`). The larger NEON operations (SHA, FMLAL, BFDOT, FCVTXN) are C, vendored with the semantics
(`linux/la_neon.c`).

Proof (`tools/elf2mac.py --selftest`): `tests/linux-a64/a64probe.c`, an arm64 Linux
program with no C library (clang `--target=aarch64-linux-gnu` + ld.lld, `tests/linux-a64/build.sh`), fixed-address and
static-pie, lifted and run natively: argv, recursion, variadic integers and doubles past the eight registers, a
function-pointer table in data, a switch, unsigned `char`, x18 written and read, `tpidr_el0` written and read, double
arithmetic, a jump table of label addresses (`br`), a SIGUSR1 handler through `rt_sigaction` + `kill`, a `clone`
thread joined through the CLEARTID futex, exit_group(7). Every line equals `tests/linux-a64/a64probe.expect`, on the
arm64 slice and on the x86_64 slice (under Rosetta here).

## 1b. riscv64 and ppc64le

The arm64 route's design with front ends of our own (no vendored semantics exist for these): `tools/glift/core.py`
is the frame both share, `rv64.py` and `ppc64.py` decode machine words into instructions and write each one's IR over
a register file in memory (`linux/rv_cpu.h`, `linux/pp_cpu.h`). Native only: everything is decoded, lifted and
compiled at build time; an address with no lifted code stops by name (`la_nocode`), an instruction without semantics
stops at itself by name (`la_unlifted`), and nothing runs the Linux code as it was.

**The frame (`core.py`).** A region is one LLVM function from a start (entry, symbol, FDE, call target, code pointer
found in data or computed in the code) to the next; it enters through a switch on `pc` over its entry points (its
start, cross-region branch targets, return addresses, every instruction of a region with a computed jump, and for
precise signals every instruction that can fault and the one after it). Integer registers (and POWER's CR fields,
XER bits, LR, CTR) are SSA values inside a region; floating-point and vector registers stay in `la_cpu`. A dirty-flow
analysis writes back, before each instruction that can fault, the registers written since the last such point and
the pc (`PRECISE`); loop back-edges test `lx_sig_flag` (`BACKEDGE`); every exit is a guaranteed tail call into the
target region or `la_go`. The code is read from the executable sections (the first PT_LOAD of these files also holds
headers and read-only data), decoded linearly from each section start, restarting at every FDE and symbol start.

**riscv64 (`rv64.py`).** RV64GC: I, M (division by zero and the overflowing division as the specification defines,
never a host trap), A (lr/sc as a compare-and-swap on the address and value lr read, AMOs as LLVM atomics), F and D
(the canonical NaN for every NaN result, NaN-boxed singles with an unboxed one read as the canonical NaN, fmin/fmax
preferring the number and ordering -0 below +0, conversions rounded by `rm` then saturated with NaN to the largest
value; a static rounding mode other than the dynamic one computes in `linux/rv_fp.c` with the host's mode set for that
one operation), C (each compressed form decoded as the instruction it stands for), Zicsr (fflags, frm and fcsr on the
host's flags and rounding; cycle, time and instret on one 24 MHz clock), Zifencei; and Zba, Zbb, Zbs, Zicond.
AT_HWCAP has IMAFDC; the Z extensions are answered by `riscv_hwprobe` (`linux/la_rt.c`), which also says misaligned
access is fast. A fixed-address program moves to the route's base; its absolute addresses built with `lui` (the medlow
code model) move with it when the `lui` falls inside the program's span widened by the low 12 bits' reach. Checked:
the decoder agrees with llvm-objdump on every instruction of Debian's riscv64 libc, libm, libstdc++ and ld.so
(722,000 instructions, names and lengths; `fence.tso` reads as `fence`).

**ppc64le (`ppc64.py`, `linux/pp_vec.c`).** ISA 2.07 user mode, the level Debian's ppc64el is built for: fixed point
with CR, XER (SO, OV, CA) and every record and overflow form, the branch unit with every BO form, loads and stores in
every width, update, indexed and byte-reversed form, `lmw`/`stmw`, `larx`/`stcx.` (byte to doubleword, a
compare-and-swap like riscv64's), `dcbz` on the 128-byte line AT_DCACHEBSIZE names, the FPU (FPSCR's rounding mode on
the host's, its sticky bits from the host's flags), AltiVec and VSX through `linux/pp_vec.c` (384 operations, the
table read back from llvm-mc's encodings). The program is told exactly that (AT_HWCAP: 64-bit, FPU, AltiVec, VSX,
ISA 2.05/2.06; AT_HWCAP2: ISA 2.07, isel; AT_PLATFORM power8), never POWER9 or later, DFP, transactional memory or
vector crypto, so glibc's ifuncs pick POWER8/POWER7 code: the POWER9-and-later and TM instructions in Debian's
libraries are decoded and stop by name, and are never reached. `sc` answers errors as POWER does (r3 the errno,
CR0.SO set). The thread pointer is r13 (glibc puts it 0x7000 past the TCB). Signal frames are the kernel's layout
(`ucontext` with `gp_regs`, `fp_regs`, `v_regs` and the VSX low halves; a 512-byte gap below the stack pointer for the
ABI's red zone; the handler's r12 its entry). The Linux layer converts what POWER numbers differently: open flags,
`MAP_NORESERVE`, the SOL_SOCKET options RCVLOWAT to PEERCRED, and the terminal ioctls (POWER's termios has other
bits, another `c_cc` order and the speeds). Checked: decoding Debian's ppc64el libc, libm, libstdc++ and ld.so
(1,160,000 instructions) leaves only POWER9/10 float128, paired vector, prefixed and TM instructions undecoded.

**Runtime.** `linux/la_rt.c` is one file for the three lifted routes: the registers it touches are named through
`LA_SP`, `LA_TP`, `LA_LR`, `LA_A`, `LA_SYSNR` (each register file defines them), and what differs is in `#if` blocks
(system call numbering: riscv64 the generic table with arm64, ppc64 `lx_ppc_ids` from `PPC64_NR`; the struct
sigaction, which has no restorer on riscv64; each kernel's signal frame; the auxiliary vector). The arm64 build of it
compiles to the same code as before but for its "not in the layer yet" message.

**glibc.** A dynamic program goes through `Link` with Debian's ld.so lifted and relocating at run time (section 2a),
from the pinned riscv64 and ppc64el kits (`USERLAND_RV64`, `USERLAND_PPC64`).

**Libraries without glibc, bridges, stand-ins.** A program with its own libraries and no glibc is
relocated at build time by `Link`, as on arm64, with each psABI's TLS (`MACH` `tcb`, `tpbias`, `dtv`): riscv64's tp is
the first block's start and DTPREL is biased by 0x800; ppc64's r13 is 0x7000 past the first block and DTPREL is biased
by 0x8000 (`__tls_get_addr`, `linux/la_rt.c`, adds the bias back); IRELATIVE resolvers get AT_HWCAP (and HWCAP2).
The Mac-library bridges (SDL2, GL, EGL, Vulkan, X11, ALSA, PulseAudio) and the absent stand-ins (Wayland, GBM, DRM)
are stub libraries written by `elf_so` (Apple's clang has no riscv64 or ppc64le target, so no assembler or linker is
involved): a riscv64 stub is `mv t0, a7; li a7, LX_BRIDGE_NR + id; ecall; ret` (the eighth argument kept in t0), a
ppc64le one `lis/ori r0, LX_BRIDGE_NR + id; sc; blr`, with the symbol versions the program asks for.
`linux/lg_bridge.c` reads each machine's convention by the classes `c_api` derives for it: riscv64 LP64D (a0-a7 and
the stack, fa0-fa7 with NaN-boxed floats, one or two floating-point members flattened into fa registers, three or
four floats as integer-register bytes handed to the Mac as an aggregate of floats, over 16 bytes by reference, a large
result into the caller's buffer named by the first argument); ppc64le ELFv2 (parameter save area slots with r3-r10 the
first eight, f1-f13 in double format with their slots skipped, homogeneous aggregates of up to four members one per
FPR, a large result through r3); printf-like calls formatted natively when the format allows, else by the program's
own vsnprintf over a va_list built from its registers and stack. Refused by name at build time, each with its reason:
long double (riscv64 binary128 in a register pair; ppc64le IBM or IEEE by build), riscv64's float-plus-integer and
three-or-four-double structures by value, ppc64le's structures over 16 bytes by value and floating-point aggregates
of five to eight members; and, as on the other routes, a callback's floating-point arguments are not carried.
Big-endian ppc64 (ELFv1: function descriptors, a TOC per call, big-endian memory) is identified with its machine and
refused by name (`big_endian_elf`): a route for it would be a front end of its own (every load and store byte-swapped,
every indirect call through a descriptor), not done.

Proof (`tools/elf2mac.py --selftest`): `tests/linux-rv64/rvprobe.c` and
`tests/linux-ppc64/ppprobe.c`, programs with no C library (clang `--target=riscv64-linux-gnu` and
`powerpc64le-linux-gnu` + ld.lld; `build.sh` beside each, `prebuilt/` for a Mac without those targets), fixed-address
and static-pie, lifted and run here: recursion, varargs, a pointer table in data, a jump table, CRC-32, the
specification's edge cases (riscv64: division by zero and overflow, mulh*, Zba/Zbb/Zbs/Zicond, lr/sc and AMOs, NaN
canonicalisation and boxing, saturating conversions, fmin/fmax on zeros and NaN, fflags, frm; ppc64le: carries,
`srawi` with CA, `rlwinm` with a wrapping mask, `rldimi`, `cntlzw` of 0, `popcntb`, `cmpb`, `bpermd`, `isel`, CR
logic, `lbarx`, `fctiwz` of NaN, `fsel`, `fcmpu` unordered, VMX add/perm/compare with CR6, VSX loads in
little-endian element order, the time base, `sc`'s error convention), a SIGUSR1 handler, exit 7. Every line equals
the `.expect` beside the source, on the arm64 slice and on the x86_64 slice (under Rosetta here); negative controls:
a planted wrong semantics (riscv64's canonical NaN, ppc64le's `cmpb`) turns that check BAD and the probe fails. With
the kits in the cache, one instance of every instruction shape in Debian's libc, libm and libstdc++ is lifted and
compiled (195 riscv64 shapes, 359 ppc64le shapes, all compile; only POWER9-and-later and TM stop by name).
Not run here (no heavy lifts): `tests/linux-glift/glibc/proof.sh <riscv64|ppc64le> <static|dynamic>`, the same
glibc program as the arm64 proof (printf, malloc, libm, two pthreads with TLS and a mutex, dlopen) static and on the
lifted ld.so, prebuilt for both machines.

## 1c. mips64el, and what remains of the other machines

**mips64el (n64).** `tools/glift/mips64.py`: MIPS64 release 2 as Debian 12's mips64el is built (the port left Debian
with 13, so its kit is bookworm's, `USERLAND_MIPS64`: libc6 2.36-9+deb12u14, gcc-12 runtime 12.2.0-14+deb12u1, pinned
the same way). Every branch and jump has a delay slot: the slot is decoded with it as one eight-byte instruction whose
IR reads the branch's operands, runs the slot, then transfers (a likely branch runs its slot only when taken; a branch
in a slot is refused by name); a fault in the slot is reported at the branch, as the kernel reports it. HI/LO, the
release 2 bit-field, rotate and byte-swap instructions, lwl/lwr/ldl/ldr and the stores (`linux/mp_fp.c`), ll/sc and
lld/scd as compare-and-swap, the trapping add forms and the conditional traps (break 6/7 and code 7 are SIGFPE), the
FPU in 64-bit mode with FCSR's eight condition codes, the legacy default NaN (0x7ff7ffffffffffff), conversions whose
invalid result is the largest positive value, madd/msub rounded twice (release 2 does not fuse), and rdhwr $29 for
the thread pointer set_thread_area sets. j/jal name their 256 MB region at the file's own addresses. Absolute
addresses in code are not moved: Debian's code is position-independent (addresses from the GOT, which is data and moves
with the image; $gp from t9, which the runtime sets at the entry and for every guest call); non-PIC code builds one
with a lui/daddiu/dsll chain no single instruction shows, so such a fixed-address program stops at the first one, by
name. A static-pie is relocated by its own start-up (MIPS has REL relocations and an implicit local GOT; glibc's
`_dl_relocate_static_pie` applies them against the address it finds itself at), so the build writes nothing in it.

What leaves the program: `syscall` with v0 the number (5000 + n), a0-a5, the result in v0 and a3 the error flag;
MIPS numbers much of the ABI its own way, converted around lx_sys by `linux/mp_abi.c`: errno past 34, open and mmap
flags, socket types and SOL_SOCKET (0xffff) options, resource numbers, the terminal ioctls and termios (23 control
characters, three local-mode bits), struct stat (32-bit device numbers and times); and in `linux/la_rt.c`
(LA_ISA_MIPS64): the signal numbers (SIGUSR1 16, SIGCHLD 18, SIGSTOP 23, ...), sigaction (flags first, a 128-bit mask),
stack_t (sp, size, flags), siginfo (code before errno), the n64 signal frame, restart (v0 the number again, a3 as it
was). A dynamic program goes through `Link` with ld.so (`ld.so.1`) lifted; relocations are ld.so's alone (Module.rela
reads none), so a program with libraries and no glibc, and the Mac-library bridges and stand-ins, are refused by name.

Proof (`tools/elf2mac.py --selftest`): `tests/linux-mips64/mpprobe.c`, position-independent
code linked at a fixed address (clang `--target=mips64el-linux-gnuabi64 -march=mips64r2`, no C library), lifted and run
on the arm64 slice and on the x86_64 slice: every check equal to `mpprobe.expect` (delay slots taken and nullified,
dmultu/mult into HI/LO, addu's sign extension, dext/dins/ext, wsbh/dsbh/dshd, rotations, clz/clo, unaligned words and
doublewords, atomics, the legacy NaN, an invalid trunc.w.d, trunc.l.d, an unfused madd.d, c.lt/c.un with bc1t/bc1f,
rdhwr after set_thread_area, openat's error as v0 = 2 with a3 = 1, EINVAL as 22, SIGUSR1 = 16), exit 7; a planted
wrong NaN is caught. The decoder agrees with llvm-objdump on Debian 12's libc (364,000 instructions; it names dext's
and dins's long-field forms dextm/dextu/dinsm/dinsu), and one instance of each of the 815 instruction shapes in its
libc, libm and libstdc++ lifts and compiles. Not run here (no heavy lifts): `tests/linux-glift/glibc/proof.sh mips64el
static|dynamic`, prebuilt against bookworm's glibc.

**What remains, refused by name until done.**
- *mipsel (o32, 32-bit)* - done, see below.
- *Big-endian ppc64 (ELFv1).* Three pieces, each across the whole route: (1) big-endian memory: every load and store
  in the lifted IR byte-swapped (the decoder and semantics of ppc64.py stay; `core.Ctx.ld/st` take a swap), and the
  image laid out from big-endian bytes; (2) function descriptors: a function pointer is the address of a descriptor in
  `.opd` (entry, TOC, environment), so every indirect call loads its target and r2 from it, entry points are read from
  `.opd`, and a guest call or callback from the Mac goes through one; (3) the layer: every structure the Linux layer
  reads or writes in the program's memory (stat, timespec, sockaddr, iovec, msghdr, termios, siginfo, the signal
  frame, the auxiliary vector and the initial stack, and the bridges' arguments) written big-endian - which is the
  shared `lx_sys.c`, `lx_common.c` and `la_rt.c` gaining a byte-order seam they do not have. The same seam would carry
  big-endian MIPS and s390x. Not done: it is a route of its own, not a variant of ppc64le.

**mipsel (o32).** MIPS32 release 2 is the 32-bit subset of MIPS64 release 2, and a MIPS64 processor runs it with every
32-bit value sign-extended in its 64-bit registers: so the mips64el front end lifts it unchanged, in window mode
(`core.WINDOW`): every address is an offset into the 32-bit layer's 4 GB window (`pe2_mem`), and the signal flag is
that layer's. The program runs on the shared 32-bit Linux layer (`linux/lx32_*.c`, the i386 and ARM routes'), built
with `LX32_MIPS`: its register file is mips64el's plus what the layer keeps per thread (`linux/lm32_cpu.h`);
`linux/lm32_rt.c` is the dispatcher over the glift entry tables, the system call and the conversions. o32's
`syscall`: v0 the number (4000 + n, turned into the layer's i386 number by name: `MIPS_O32_SYSCALLS`,
`linux/lm32_sysnr.h`), a0-a3 and the fifth to eighth arguments at sp + 16, the result in v0 with a3 the error flag;
64-bit arguments start at an even register (pread64, pwrite64, truncate64, ftruncate64, fadvise64 carry a padding
word), mmap's offset is in bytes, pipe answers both descriptors in v0 and v1, set_thread_area sets UserLocal (rdhwr
$29) and cacheflush answers 0. What MIPS numbers differently is shared with the n64 route (`linux/mp_conv.h`: errno,
open/mmap/socket flags, socket options and SOL_SOCKET, resource numbers, terminal ioctls and termios, fcntl commands);
o32's own layouts are rebuilt in a scratch page of the window (stat64, statfs64, flock and flock64, sigaction,
stack_t, siginfo, the signal sets of 128 bits). The layer numbers signals generically inside; signal numbers, sets and
wait statuses are converted at the system call and in the frames. The frames are o32's (sigframe with the sigcontext
at 24, rt_sigframe with siginfo at 24 and the ucontext at 152, the sigcontext's FPU registers 64-bit). The kernel's
start state: sp, v0 = 0, t9 = pc = the entry. Placement is the i386 route's: a fixed-address program at its own
address (nothing moved, so non-PIC code is fine here), a static-pie and the package's libraries placed, Debian 12's
mipsel libraries in kit slots (`USERLAND_MIPSEL`, cached per slot), linked at run time by the lifted `ld.so.1`.
Refused by name: n32 (EF_MIPS_ABI2), MIPS16 and microMIPS code, FP32 objects (FR=0: a double in an even/odd pair of
32-bit registers; Debian builds FPXX, which runs with 64-bit FPU registers). Memory faults stop naming the
instruction (the lift is precise) but are not delivered to the program's handler, as on the other 32-bit routes.

Proof (`tools/elf2mac.py --selftest`): `tests/linux-mipsel/mlprobe.c` (clang
`--target=mipsel-linux-gnu -march=mips32r2 -mfpxx`, no C library, fixed-address) on the arm64 slice and on the x86_64
slice: equal to `mlprobe.expect` (the MIPS32 checks above plus pipe's v0/v1, mmap2's stack arguments, fstat64's o32
layout, rt_sigaction's o32 structure, SIG_BLOCK = 1 and SIGUSR1's mask bit 15), exit 7; a planted wrong NaN caught;
one instance of each of the 657 instruction shapes in Debian 12's mipsel libc, libm, libstdc++ and ld.so lifts and
compiles in window mode. Not run here (no heavy lifts): `tests/linux-glift/glibc/proof.sh mipsel static|dynamic`,
prebuilt against bookworm's glibc (`-mfpxx`, PIE).

## 2a. glibc: ld.so is lifted, not replaced

Measured on Debian 13's packages (libc6 2.41-12+deb13u5, libstdc++6 and libgcc-s1 14.2.0-19, hello 2.10-5; unpacked
with `elf2mac.py unpack`): libc.so.6 takes 20 symbols from ld-linux-x86-64.so.2, libm only `_rtld_global_ro`,
libstdc++ and libgcc_s only `__tls_get_addr`:

    __libc_enable_secure __libc_stack_end __rseq_offset __rseq_size __tls_get_addr __tunable_get_val
    __tunable_is_initialized _dl_allocate_tls _dl_allocate_tls_init _dl_argv _dl_audit_preinit _dl_audit_symbind_alt
    _dl_catch_exception _dl_deallocate_tls _dl_find_dso_for_object _dl_rtld_di_serinfo _dl_signal_error
    _dl_signal_exception _rtld_global _rtld_global_ro

Two of them are ld.so's whole state: `_rtld_global` (the link-map list per namespace, the load lock, the static TLS
size and the dtv slot list `pthread_create` sizes a thread's TLS from) and `_rtld_global_ro` (page size, hwcaps, the
x86 cpu_features that libc's own ifunc resolvers read, and pointers to ld.so's functions: `_dl_open`, symbol lookup,
`_dl_find_object`). Their layouts are glibc's private ABI and change between versions. Answering them with stubs
from the build-time linker would mean rewriting ld.so's start-up for one glibc version: link maps, TLS slot info,
cpu_features from cpuid, tunables. Lifting ld.so reuses glibc's own code for all of it, and for what comes after
start-up as well (`pthread_create`'s TLS through `_dl_allocate_tls`, `dlopen`, `dl_iterate_phdr`, `_dl_find_object`
for the unwinder). So for a glibc program:
- ld-linux-x86-64.so.2 is one more module of the build set (it is in libc's DT_NEEDED), placed and lifted like the
  others; the program is entered at ld.so's entry with the kernel's auxiliary vector plus AT_BASE (ld.so's address);
  ld.so relocates itself, then the program and its libraries, at run time.
- So the build-time linker places but does not relocate a glibc set: the image keeps the files' own bytes, and the
  relocations are read only to find code for the lifter (function pointers in data).
- ld.so maps each library with open/read/fstat/mmap. The Linux layer answers that for the modules of the build set
  and nothing else: the open of a build-set library (by soname, whatever folder ld.so tries, `/etc/ld.so.cache`
  absent) gives a descriptor on the file shipped in the app; the first mmap of it returns the module's placed address
  (lifted code exists only there); MAP_FIXED file mappings inside it copy the file's bytes, anonymous ones zero bss;
  mprotect and munmap inside a placed module change nothing (the pages stay read-write: code is never run from
  them). A library outside the build set cannot be mapped (there is no code for it) and fails as a missing library.
- Programs with no glibc (static, musl, Go, the `dyn` test) keep the build-time relocation of section 2.

**Built and run, steps (a)-(d):**
- (a) `Link` sees `ld-linux*` in the closure and switches to placing only: the image holds the files' bytes, TLS,
  IRELATIVE and the init list are left to ld.so, and `_relocate` runs as a seed pass (RELATIVE and IRELATIVE targets,
  what every symbol reference binds to; `__tls_get_addr` binds to ld.so's own). A glibc set's libraries are not seeded
  with all their exports (libc has ~3,000): only what a relocation binds to, plus what ld.so looks up by name
  (`GLIBC_BYNAME`: `__libc_early_init` and the malloc family). Landing pads from every module's `.eh_frame`/LSDA are
  seeds too (`eh_targets`). Discovery gained two shapes glibc uses: computed-goto tables relative to a label other
  than the table (vfprintf), and copy loops at a fixed stride with no table (`__memmove_ssse3`: base + 64 or 96 x k).
  EVEX (AVX-512) variants reached through ifunc resolvers are stops, never chosen. hello + libc + ld.so: ~231,000
  instructions, 3.5 minutes, 850 MB.
- (b) `linux/lx_sys.c` `vcall`: the protocol above, with each library's file embedded in the program
  (`__TEXT,__lxfiles`, `lx_mod` table in `lx_image.c`), so nothing is looked up beside the program at run time. fstat
  gives each a distinct device/inode.
- (c) `lx_rt.c`: AT_BASE = ld.so's bias, AT_PHDR/AT_ENTRY the program, no AT_SYSINFO_EHDR, entry at ld.so's `_start`.
  Two facts found by running it: cpuid must name MMX (ld.so refuses libraries marked for the x86-64 baseline without
  it: "CPU ISA level is lower than required"), and LD_BIND_NOW is set for the process (a lazy PLT slot points into the
  middle of a PLT entry, and ld.so's lazy resolver uses fxsave, which the lifter does not offer).
- (d) Debian's `hello` prints "Hello, world!", `--version` prints this build's own text (its format gets an empty
  VERSION string and the year 2025, read from its code), `-g`, `--help` and an unknown option behave as its code says;
  `LD_PRELOAD=` a library outside the build set gets ld.so's "cannot be preloaded" and the program goes on. A C program
  built by clang against Debian's headers and crt files (printf, malloc/free small and over the mmap threshold, four
  pthreads with TLS and a mutex) passes (`tests/linux/glibc/cprog.c`). A C++ program (`cxxprog.cpp`: iostream,
  std::string/vector, three std::threads, an exception thrown three frames down and caught in main with each frame's
  destructor run by libgcc_s's unwinder) passes; its lift is program + libstdc++ + libm + libgcc_s + libc + ld.so,
  ~498,000 instructions, 6.7 minutes, 820 MB. `rdsspq`/`incsspq` (CET shadow-stack hints libgcc's unwinder runs) are
  NOPs, as on a CPU without CET.
- LD_BIND_NOW is not used (the lifter has fxsave/fxrstor/xsave/xrstor, and each lazy
  PLT slot's first target is a seed), dlopen works for libraries the build finds, and libc is lifted once (below).
- **The lift cache.** A glibc set's kit libraries (`KIT_SLOTS`: ld.so, libc, libm, libgcc_s, libstdc++, libpthread, ...)
  sit at fixed slots from LX_BASE, the same address in every program, and each is lifted as its own unit with all its
  exports as seeds (complete for any program); the program and the package's own libraries are one more unit after
  the slots (PROG_AT, +64 MB). Calls between units go through GOTs and PLTs, so through `a64_go`, which now searches
  every unit's block map (`lx_img_desc.maps`). A unit's compiled objects are kept in `DAISY_LIFT_CACHE` (default
  `~/Library/Caches/DAISY/linux-lift`) under a key of the library's bytes, its slot, and a fingerprint of the lifter,
  the runtime headers, the seeding code, clang's version and flags; an entry is written whole or not at all. The
  image is written per module (`lx_chunk`), so the gaps between slots cost nothing in the program. Measured: libc
  whole is 329,160 instructions (286 s lifted and compiled, 900 MB); ld.so 35,535 (31 s); the first glibc program
  320 s; the second (Debian's hello) 3.3 s and 216 MB.
- **dlopen.** The build adds to the build set every library the program may dlopen that the package or kit holds:
  `lib*.so*` names in the program's and the package's own libraries' strings and in its settings files (.desktop,
  .conf, .ini, .cfg, .json, .xml), and `--dlopen a.so,b.so`; each is placed, shipped and lifted with every export as a
  seed (dlsym). ld.so's dlopen then opens, maps, relocates and initialises it through the layer as at start-up; a
  library not in the set fails with ld.so's own "cannot open shared object file" (`tests/linux/glibc/dlprog.c`).
- **--kit.** The userland kit (Debian's packages unpacked) is a second folder searched after the package's.
- Not yet: libraries named only at run time (computed names, plugin folders listed with readdir), the vDSO.



- **Static.** The image is mapped at its base (a hint, never MAP_FIXED; a refusal is reported), brk follows
  it (1 GB reserved), and the stack is the one a Linux kernel builds: argc, argv, envp, then the auxiliary vector
  (AT_PHDR/PHENT/PHNUM, AT_PAGESZ 4096, AT_ENTRY, AT_RANDOM, AT_PLATFORM "x86_64", AT_HWCAP, ids, AT_EXECFN), rsp
  16-byte aligned on argc, rdx 0. All image pages are read-write: code is never run from them, so there is no W^X.
- **Dynamic (works for libraries in the package).** DAISY is the dynamic linker, at build time (`Link` in
  `tools/elf2mac.py`, `build <program> <out> --root <unpacked package>`):
  - the DT_NEEDED closure is found breadth first (ld.so's global scope order) through DT_RUNPATH/DT_RPATH with
    `$ORIGIN`, the program's and the needing library's folder, the usual library folders, then anywhere in the
    package by name; a missing library stops the build by name (glibc's own are said to come from the userland kit);
  - the program lands at LX_BASE (it must be PIE; a fixed-address dynamic program is refused for now), each library
    after it on a 2 MB boundary, all in one image lifted as one program (one block map, calls between libraries are
    ordinary lifted calls through their GOTs);
  - relocations are applied at build time: RELATIVE (and packed DT_RELR), 64, GLOB_DAT, JUMP_SLOT (eagerly, no lazy
    binding), COPY, PC32/32/32S, DTPMOD64, DTPOFF64, TPOFF64; a symbol binds to the first definition in scope order
    with the version the reference names (`.gnu.version_r`), an unversioned reference to the default (non-hidden)
    version; an undefined weak symbol stays 0; anything unresolved is listed as a PROBLEM at build time;
  - what must happen at run time is left as tables (`lx_link` in `linux/lx.h`): IRELATIVE relocations and references
    to ifunc symbols (resolver run at start-up, its result stored), the start-up list (the program's
    DT_PREINIT_ARRAY, then every library's DT_INIT and DT_INIT_ARRAY, dependencies first, as `_dl_init`; the
    program's own init array is its libc's to run, as with glibc 2.34+), and the static TLS layout (variant II: the
    program's block right below tp, then each library's; the thread control block at tp: fs:0 and fs:0x10 point at
    itself, fs:0x28 stack guard and fs:0x30 pointer guard random);
  - the runtime (`lx_rt.c`) runs that list as a chain of guest calls with no host recursion (each step returns to a
    stub address, `LX_STUB_*`, that a64_go answers), then enters the program with rdx 0. `__tls_get_addr` is such a
    stub: module and offset -> fs base + the module's fixed offset.
  Not yet: `dlopen`/`dlsym` from the built set (and libraries named in the program's strings), DT_FINI/DT_FINI_ARRAY
  at exit, `dl_iterate_phdr`, TLS for threads a libc creates (glibc allocates it with ld.so's
  `_dl_allocate_tls`), and ld.so's private interface that glibc's libc.so.6 calls (`_rtld_global`, `_rtld_global_ro`,
  `__libc_stack_end`, `_dl_find_object`, `__tls_get_addr`'s dtv): with the userland kit either ld-linux-x86-64.so.2 is
  linked in as one more lifted library with its relocation pass done here, or these are answered by stubs.

## 3. The two boundaries: the kernel and libc

**Kernel boundary: system calls.** Every Linux system call lands in `lx_sys(id, args, cpu)` by name; the
x86-64 and arm64 numberings are two arrays onto the same names (`lx_sysnr.h`, generated). This alone runs static
programs, Go programs (Go makes its own system calls, no libc) and a static glibc. What differs and is converted:

| Linux | macOS | rule |
|---|---|---|
| errno 35+ (EAGAIN 11, ENOSYS 38, ETIMEDOUT 110, ...) | EAGAIN 35, ENOSYS 78, ETIMEDOUT 60 | `lx_errno`: 1-34 equal, the rest by name; result = -errno |
| open flags O_CREAT 0x40, O_TRUNC 0x200, O_APPEND 0x400, O_NONBLOCK 0x800, O_DIRECTORY 0x10000, O_CLOEXEC 0x80000 | 0x200, 0x400, 0x8, 0x4, 0x100000, 0x1000000 | `open_flags`, both ways for F_GETFL |
| AT_FDCWD -100, AT_SYMLINK_NOFOLLOW 0x100, AT_REMOVEDIR 0x200, AT_EMPTY_PATH 0x1000 | -2, 0x20, 0x80, (fstat) | `dfd`, `at_flags` |
| mmap MAP_ANONYMOUS 0x20, MAP_FIXED_NOREPLACE 0x100000, PROT_EXEC | MAP_ANON 0x1000, (hint + check), dropped | `LX_mmap` |
| 4 KB pages | 16 KB on Apple silicon | munmap: whole host pages inside; mprotect: widen to grant, narrow to revoke |
| struct stat (144 bytes, x86-64) | struct stat | `put_stat` (arm64 Linux's 128-byte layout with lx_abi_a64, `put_stat_a64`) |
| clock ids 0-9 | REALTIME, UPTIME_RAW (MONOTONIC: no sleep), MONOTONIC (BOOTTIME) | `clock_id` |
| RLIMIT_NOFILE 7, NPROC 6, MEMLOCK 8, AS 9; RLIM_INFINITY ~0 | 8, 7, 6, 5; 2^63-1 | `rlim_res`, `lx_rlim` |
| futex WAIT/WAKE/WAIT_BITSET | `os_sync_wait_on_address` (macOS 14.4) | `futex` |
| arch_prctl ARCH_SET_FS | `c->fsbase` | per thread `cpu_t` |
| uname, sysinfo, getdents64, termios (TCGETS/TCSETS), TIOCGWINSZ | sysctl, readdir, tcgetattr | built field by field |
| signal numbers (SIGBUS 7, SIGUSR1 10, SIGCHLD 17, ...) | 10, 30, 20 | `l2m` in `lx_sig.c`; 16, 30 and 32-64 exist only inside the program |
| wait4 status, struct rusage (8-byte microseconds) | same encoding; 4-byte tv_usec | killing signal's number converted; rusage field by field |

Not yet (named once on stderr, -ENOSYS): epoll (kqueue), eventfd, inotify (kqueue/FSEvents), statx, mremap, msync,
memfd_create, setitimer, tkill. execve, sockets, timers, timerfd and rt_sigtimedwait: section 8c.

**libc boundary (D2).** Two ways, chosen per library:
1. **Lift glibc with the program** (first): then glibc speaks only system calls and everything above it (struct
   layouts, `__errno_location`, stdio, locale, `pthread_mutex_t` sizes, symbol versions) is exactly glibc's. The cost is
   speed in memcpy/malloc-heavy code and the LGPL: glibc is shipped as the source-built Linux userland kit, downloaded
   once like the .NET kit, with its source offer.
2. **Native glibc functions on libSystem** (speed step, by measurement): a function that needs no glibc-private
   state (`memcpy`, `strlen`, `sin`, `qsort`) is bound to the Mac's own, called through the SysV bridge below. Never
   for anything whose layout differs (FILE, pthread types, `struct stat`, locale, `jmp_buf`).
   Symbol versions: the layer exports name@version; a program asking for a newer GLIBC_x.y than the kit has is named
   at intake (`glibc_min`). errno is Linux's numbering in the glibc TLS slot; TLS is the program's own (PT_TLS,
   fs-relative), set up as glibc does.

**libstdc++ / libgcc_s are always lifted with the program.** std::string, exceptions and type_info layouts are
libstdc++'s; mixing them with the Mac's libc++ misreads every string (the arm2x86 lesson). The unwinder reads
`.eh_frame` and walks the guest stack, which works because return addresses stay the original guest addresses.

**The SysV native bridge (D2).** Where a native Mac library stands in (SDL2, GL, audio), the lifted call lands in the
dispatcher like a Windows import does today, and a thunk made at build time from the C prototype (the SysV twin of
`tools/a64thunks.py`: rdi, rsi, rdx, rcx, r8, r9, xmm0-7, then the stack; al = vector registers used for varargs; the
SysV va_list is gp_offset/fp_offset/overflow/save area) calls the arm64 function. Callbacks go the other way through a
nested `a64_go` (as `a64_call64`).

## 4. Threads, futex, signals

- **Threads.** `clone(CLONE_VM|CLONE_THREAD|...)` and `clone3` -> a Mac pthread (4 MB host stack, for
  runtime calls only) with its own register file: the parent's registers, rax 0, rsp the new stack, fs base the new
  TLS (CLONE_SETTLS), rcx/r11 as the syscall leaves them, entering the lifted code at the instruction after the
  syscall, which the lifter makes a block start. PARENT_SETTID/CHILD_SETTID write the tid; at exit (the `exit`
  call ends one thread) the CHILD_CLEARTID word is zeroed and its futex woken (pthread_join and Go depend on it); the
  last thread out ends the process with its status. gettid is a per-thread id (the main thread's is the pid);
  set_tid_address records the CLEARTID word.
- **fork:** `fork`, `vfork` and `clone` without CLONE_VM are the Mac fork (the image and the lifted code are
  copied with the process; only the calling thread exists in the child, as on Linux); `wait4` converts the status
  and rusage. A vfork-style clone (CLONE_VM | CLONE_VFORK: glibc's posix_spawn, so system and popen) is a fork child
  too (it went down the thread path, and the child's execve replaced the whole program). `execve`: section 8c.
- **futex (works for one process).** WAIT/WAKE/BITSET on `os_sync_wait_on_address`.
- **Signals (works, `linux/lx_sig.c`).** `rt_sigaction` keeps the kernel's struct (handler, flags, restorer, mask)
  and sets the Mac twin's disposition (SIG_IGN, SIG_DFL, or a handler that only marks the signal pending).
  `rt_sigprocmask` keeps the per-thread blocked set; `sigaltstack` a per-thread alternate stack. Delivery builds the
  Linux `rt_sigframe` on the guest stack (or the alternate stack with SA_ONSTACK, below the 128-byte red zone, the
  frame aligned as after a call): return address = sa_restorer (no SA_RESTORER is refused, as x86-64 Linux does),
  ucontext with the x86-64 mcontext (gregs, eflags from the lazy flags, trapno, err, cr2, fpstate pointer), the
  blocked set, siginfo, and the 512-byte FXSAVE area (x87 converted to 80-bit, mxcsr, xmm0-15). The handler runs as
  lifted code with rdi/rsi/rdx = signal, siginfo, ucontext; its sa_mask and the signal itself (unless SA_NODEFER)
  are blocked meanwhile; SA_RESETHAND honoured. `rt_sigreturn` loads every register, the flags, the FPU state and
  the mask back from the frame, and the syscall tells the lifted code to dispatch on the restored rip.
  - Where a signal is taken: at the return of any system call (a kill/tgkill to itself, a signal that cut a blocking
    call short with EINTR; with SA_RESTART the restartable calls run again: rip goes back to the syscall instruction,
    a block start) and at a64_go (any indirect branch) behind one global flag, since mid-block the registers live in
    host locals. A loop with neither waits.
  - Faults: the lifter's precise mode (on by default now) stores the changed registers and the instruction's address
    in cpu_t before each access that can fault, so a Mac SIGSEGV/SIGBUS inside the lifted code (between the
    `lx_lift_begin`/`lx_lift_end` markers) becomes a Linux SIGSEGV with the exact context (below 4 GB SEGV_MAPERR,
    else ACCERR as the Mac says). Division by zero (#DE), int3, ud2 and hlt come through `a64_trap` with the
    registers synced and become SIGFPE (FPE_INTDIV), SIGTRAP (rip after the int3), SIGILL, SIGSEGV. The frame is
    built after leaving the Mac handler and dispatch restarts from the thread's base (`_longjmp`), so faults never
    pile up host stack.
  - Returning into the middle of a block: each block has a resume table (`LinuxLifter.block`): every instruction that
    can fault, every division, and the instruction after each. a64_go hands an address that is not a block start to
    the block before it; the block jumps to the label with all registers loaded from cpu_t, or stops the program
    naming the address. A normal entry costs one load and a branch not taken.
  - Signals with no Mac twin (16, 30, real-time 32-64, glibc's 32/33) work between threads of the program (tgkill)
    and to itself; sent to another process they are refused (EINVAL). A queued signal for another thread also sends
    it SIGINFO (unused by the mapping) to break it out of a blocking call.
  - Not yet: synchronous SIGBUS (a mapped file past its end), the kernel's restart_syscall for nanosleep without a
    handler, siginfo for SIGCHLD, rt_sigqueueinfo, signalfd, real-time signal queuing (one pending per number).

## 5. /proc, /sys, /dev, paths

- Made on open: `/proc/self/exe` (the Mac program; the program's files sit beside it in Contents/MacOS, as for
  .NET programs), `/proc/cpuinfo` (the cpuid features the lifter offers), `/proc/meminfo`,
  `/sys/devices/system/cpu/online|possible`. Next: `/proc/self/maps` (mach_vm_region), `/proc/self/fd/N` (F_GETPATH),
  `/proc/self/stat`, `/proc/stat`, `/etc/os-release`. `/dev/null`, `/dev/urandom`, `/dev/tty` exist on the Mac;
  `/dev/shm` -> shm_open; `/dev/input`, `/dev/dri`, `/dev/snd` are reached only through libraries (below).
- **XDG:** XDG_CONFIG_HOME, XDG_DATA_HOME, XDG_STATE_HOME -> `~/Library/Application Support/<program>/...`,
  XDG_CACHE_HOME -> `~/Library/Caches/<program>`, XDG_RUNTIME_DIR -> $TMPDIR; set only when the user has not.
  Programs that ignore XDG and write `~/.game` keep doing so (same home).
- **Package prefixes:** a package's files go into the app (`Contents/Resources/root`, its "/"),
  and an absolute path the program reads by (open, openat, stat, lstat, newfstatat, access, faccessat, readlink,
  chdir; stat64/statx on the 32-bit layer) that the Mac does not have but the package does is the package's copy
  (`lxc_pkg_path`): `/usr/share/games/<pkg>`, `/usr/share/fonts/...`, `/usr/share/locale/.../<pkg>.mo`, `/opt/<pkg>`,
  `/etc/<pkg>.conf`. Every path the Mac has stays the Mac's (`/etc/hosts`, `/tmp`, the home folder); writes go where the
  program names them.
- **A .deb's dependencies:** a .deb carries none of the packages its `Depends` names (its data
  package, the libraries it links). intake unpacks it with them (`deb_deps`): the closure of `Pre-Depends`/`Depends`
  (alternatives: the first Debian has; virtual names: their provider) from Debian 13's Packages index of one pinned
  snapshot (`DEBIAN_SNAPSHOT`, its SHA-256 in `DEBIAN_INDEX`, the file InRelease of 2026-11-21 lists), each package
  fetched from snapshot.debian.org and checked against the size and SHA-256 that index gives it, unpacked into the same
  folder. Not fetched: glibc's set (the userland kit) and what the bridges and absent stand-ins answer (SDL2, GL, X11,
  xcb, ALSA, PulseAudio, Vulkan, Wayland, GBM, DRM, `DEB_SKIP`). At most 400 packages and 2 GB.
- **Bridge headers in the kit:** the x86-64 and arm64 userland kits carry the C headers every
  bridge reads its API from (libsdl2-dev, libgl-dev, libegl-dev, libglx-dev, mesa-common-dev, the X11/xcb/ALSA/
  PulseAudio/Vulkan -dev packages, libc6-dev, linux-libc-dev: `BRIDGE_DEV_AMD64`/`_ARM64`), so a .deb that needs SDL2
  builds on a Mac with none of them. SDL's va_list and scanf functions (SDL_vsnprintf, SDL_vsscanf, SDL_sscanf,
  SDL_vasprintf), which the bridge cannot hand to the Mac's SDL, are answered by the program's own glibc (`GUEST_LIBC`:
  the stub jumps to it through its PLT).

## 5b. GTK 3

What a Debian GTK 3 program needs on the Mac, found by linking mousepad (Debian 13, amd64) offline with its 133
packages (45 MB): 72 modules, nothing unresolved, once the following were in place.
- **Done:** the X extensions the X11 layer does not offer are absent libraries (XFixes, Xcursor, Damage, Composite,
  Xinerama, xcb RENDER and MIT-SHM, Xlib-xcb, SM, ICE, XScreenSaver, XTest; `ABSENT_PREFIX` names what each answers), so
  GDK and cairo learn they are not there and take core Xlib (core cursors, one screen, images through XPutImage/MIT-SHM).
  Xlib's internals and XSync that GDK and cairo import but the bridge's headers do not declare (`_XReply`, `_XGetRequest`,
  `XESetCloseDisplay`, `XSynchronize`, `XSync*`, `xcb_send_request` and the like) answer 0 (`BRIDGE_ZERO`). The runtime
  sets, when unset, GDK_BACKEND=x11, NO_AT_BRIDGE=1, GTK_A11Y=none, GTK_IM_MODULE=gtk-im-context-simple and
  GSETTINGS_BACKEND=keyfile. libsystemd0 and libxkbcommon0 are fetched (DT_NEEDED), daemons are not.
  Fonts: fontconfig reads /etc/fonts and /usr/share/fonts from the package through the path map; its cache goes to
  XDG_CACHE_HOME. D-Bus: with no session bus GApplication runs non-unique.
- **Done (batch 2):** what Debian's maintainer scripts make, made at unpack (`deb_postinst`): the GSettings schemas
  compiled by `tools/gschema.py` (a GVDB writer in Python: the same file layout as GLib's compiler, keys as children of
  the item "", enums and choices as strinfo tables, ranges; GLib's own gsettings reads all 92 keys of mousepad's and
  GTK's schemas back identical to glib-compile-schemas' file, and the same enum and range answers), and gdk-pixbuf's
  loaders.cache naming librsvg's svg loader (fetched with a GTK or gdk-pixbuf program: Debian recommends it), which the
  build set then takes in (a dlopen name read from the package's .cache files). png and jpeg are built into gdk-pixbuf.
  DAISY_X11_TRACE=1 names each X function the program calls that the X11 layer does not carry (answered 0, or missing),
  once, as it is first called; =2 names every one.
- **Next (not done):** the X11 layer's coverage of what GTK 3 calls at run time (XKB, visuals with depth 32,
  properties, selections, XIM answered absent), measured on the first run with DAISY_X11_TRACE=1; GDK's async requests
  (`_XGetRequest` answered 0) if a path reaches them.
- **After the first run.** One batch from that run's stops and an offline
  census of the closure (tools/lx_census.py for X; every libc wrapper the closure imports checked against the 64-bit
  table). System calls added: statx (its device given as the major and minor that makedev turns back into stat's
  st_dev), statfs and fstatfs (ext4's magic on a local volume, NFS's on a remote one), eventfd and eventfd2 (an 8-byte
  counter over a pipe, readable while above zero: GLib's GWakeup), epoll on kqueue (ET = EV_CLEAR, ONESHOT =
  EV_DISPATCH, the 12-byte packed event on x86-64), memfd_create (an unlinked temporary file), ftruncate/truncate,
  fchmod/chmod/fchmodat, the chown family, fdatasync, sync/syncfs, link/linkat, symlink/symlinkat, utimensat (UTIME_NOW
  and UTIME_OMIT renumbered), renameat2 (NOREPLACE, EXCHANGE), flock, fchdir, sendfile (read and write), the xattr
  family (ENOATTR as ENODATA), getresuid/getresgid, getgroups, the session and group calls, getcpu, getrusage, times,
  get/setpriority, the scheduler queries, mlock, itimers, fadvise64 (advice only), fallocate (EOPNOTSUPP: glibc writes
  the blocks). Refused on purpose, ENOSYS with no "not in the layer" line, each caller having another way: inotify (GLib's
  file monitor polls instead), close_range, copy_file_range, pidfd_open, signalfd, capget; splice answers EINVAL (GLib
  copies by read and write). X: connection watches (accepted, never called: the display is in-process), XAddExtension
  and XESet* (cairo's close hook), XInitExtension (absent), the modifier map, XGetWMNormalHints, pixmap cursors, request
  sizes and serials, XI2 event data (none), iconify/withdraw/reparent/restack, XmbSetWMProperties and the text list,
  XKB reported absent (the core keyboard map) with its other calls answering "no". The census's remaining list is the
  XInput, RandR, RENDER, SHAPE and MIT-SHM calls, whose libraries are absent stand-ins answering 0 (each extension's
  query says "not present" first). Not in the table yet (no caller expected): waitid, recvmmsg/sendmmsg, mount and the
  namespace calls, setuid and friends. Proof: tests/linux/fscalls.c in the x86-64 suite (a no-libc probe of each call).
- **A read-only review of linux/ and elf2mac, fixed in one batch.** One errno table (lx_common.c) with
  macOS's 11 as Linux's EDEADLK (35), and ETIME, EOWNERDEAD, ENOTRECOVERABLE, ENOATTR->ENODATA added; 64-bit record
  locks (F_GETLK/SETLK/SETLKW, the OFD ones as the process's); SA_RESTART for sockets, flock, getrandom; mmap off the
  16 KB page grid (a 4 KB file offset or fixed address) made of whole host pages filled from the file, and
  MAP_SHARED_VALIDATE; MADV_DONTNEED zeroes; epoll waits pump the Mac's events, and take no more kernel events than
  they report (edge-triggered ones are never dropped); futex REQUEUE wakes val + val2 (not all), process-shared futexes
  wait as shared addresses, a zero timeout times out, LOCK_PI/TRYLOCK_PI/UNLOCK_PI (no priority inheritance); SysV
  segments freed at IPC_RMID + last detach (256 of them); /proc/self/maps, status, stat, cmdline, fd (a folder of links)
  and readlink of fd/N, a fuller meminfo, cpuinfo per machine; O_DSYNC kept apart from O_SYNC, O_TMPFILE an unlinked
  file in the folder; select/pselect/ppoll round a sub-millisecond wait up; kill(0) reaches the process group, wait4's
  stopped status and ru_maxrss (KB) converted; dup3 onto itself EINVAL; the lift cache keys of the x86-64, i386 and ARM
  routes cover discovery's starting points; a static-pie's DT_RELR read for code (its words left to the program's own
  start-up, which adds the bias). X: replies to intern-atom and get-image through the reply ring (1,024 outstanding);
  only the main thread pumps AppKit, the event queue is locked and another thread waits on a condition, window calls
  from another thread go to the main one; grabs route events (and another app's activation closes a popup); EWMH
  _NET_WM_STATE (full screen, maximized, hidden), _NET_WM_MOVERESIZE move, _NET_ACTIVE_WINDOW, WM_CHANGE_STATE;
  destroying a window destroys its children with Unmap/DestroyNotify and ends focus and grabs on it; a button's state
  is X's (before the event); the wheel by its size on both axes; STRING as Latin-1. 32-bit: renameat2 flags, the 16-bit
  ids' overflow value, eventfd, epoll and memfd_create (i386, ARM, MIPS), page-aligned shared mappings mapped for real.
  Kept as they are, said so: dup3's O_CLOEXEC is set just after the dup (macOS has no dup3); the eight resize edges of
  _NET_WM_MOVERESIZE (no Mac call).
- **The second mousepad run (rc 75), and what followed.** "signal handler returned inside lifted code where no resume
  point is at 0x10006033430" was no signal: that address is libpango-1.0.so.0 + 0x33430, case 4 of a switch in a static
  function (the one that fills an item's properties from its attributes) whose table base (lea r8) is loaded at the
  function's top, before a loop, an early ret and the other switch: no resolver found it, the case was never a block,
  and a jump into a block's middle took the runtime's signal-return path. Now: DiscElf.hoisted_tables walks back to
  that lea (any other write to the register stops it; selftest arm with its negative control), and the runtime takes
  the in-block path only after rt_sigreturn (lx_resuming); any other jump there is named as code that was not lifted.
  mousepad's plug-ins ("Failed to load plugin") were not in the link: it lists usr/lib/<triplet>/mousepad/plugins and
  opens each by path, so no name of them is in its bytes; a program's own folder of that shape is now linked. mremap
  (64-bit): shrink in place, grow in place when the next host pages are free, else move. Every system call number in
  the tables (x86-64, generic, i386, ARM EABI, MIPS o32 and n64, ppc64) is checked against Debian's linux-libc-dev
  (tests/linux/sysnr_check.py; armhf's index checked against InRelease): 1,052 numbers, none differ. 32-bit record
  locks are the Mac's (the 32-bit and 64-bit struct flock of each ISA, MIPS's command numbers); 32-bit SysV shared
  memory (shmget/shmat/shmdt/shmctl and ipc()) is an unlinked file mapped MAP_SHARED into the window per attach.
- **The Mac libraries behind the bridges, outside DAISY.app.** SDL2 2.32.10 and MoltenVK 1.4.2 - the
  universal (x86_64 + arm64) files the app ships in its Frameworks - are pinned in tools/elf2mac.py MAC_LIBS (each
  release archive's SHA-256 and the library's inside it; the disk image attached read-only, never shown) and fetched
  into DAISY's cache (~/Library/Caches/DAISY/mac-libs, DAISY_MAC_LIBS) by any build that bridges them; linux/
  lx_bridge.c looks there after the app's own folders. The Intel suite needs no DAISY_SDL2 any more. The other bridges
  are the system's (OpenGL.framework) or the layer's own (X11, ALSA, PulseAudio); EGL has no Mac library DAISY ships.
  GTK 3 printing: the Print to File back-end is linked (PDF, PostScript, SVG through cairo); CUPS's is not, and GTK
  skips a back-end that does not load, so the dialog lists no printers from it rather than failing.
- **Fast rebuild.** The x86-64 route's program unit (the program and the package's libraries, placed for
  it) is in the lift cache too, keyed on every module's bytes and place, discovery's starting points inside them and
  the relocated image they hold, beside the lifter fingerprint (lift_a64.py, lx_cpu.h, the runtime headers, the
  discovery code, the compiler and flags). A change to the Linux layer alone (linux/*.c and .m, the X11 layer) changes
  none of that: a conversion again reuses every lifted object and only compiles the layer, links and signs. The build
  says "lift: N of N units reused from the cache". Debian packages fetched for a .deb's closure are kept by their
  SHA-256 (~/Library/Caches/DAISY/debs, DAISY_DEB_CACHE; checked again on use), so the closure is not downloaded
  again either.

## 5c. Qt 5 and Qt 6

Two Linux-only Qt text editors from Debian 13 amd64: **JuffEd** 0.10 (Qt 5.15, 94 packages, 39 MB) and **FeatherPad**
1.6.1 (Qt 6, 93 packages, 37 MB). Found offline with `tools/lx_census.py` (reads the files: nothing compiled, linked
or run), on each program's closure plus the plug-ins Qt loads by listing its folders (platforms/libqxcb.so,
imageformats/*, iconengines/*): JuffEd 76 modules (53 lifted, 4 bridged, 13 absent), FeatherPad 68 (46, 5, 12); with
the changes below, nothing unresolved and nothing the X11 layer does not answer.
- **Done (tools/elf2mac.py):** XCB's protocol extensions are absent libraries (RandR, SHAPE, SYNC, XFixes, Xinerama,
  XInput, XKB, GLX, and xkbcommon-x11), each answering its names (`ABSENT_PREFIX`), their packages not fetched; Qt then
  takes core requests (the core keyboard map: Qt builds its xkb keymap from it; core input; one screen; images by
  PutImage). The XCB helpers (icccm, image, keysyms, util, render-util, cursor) send core requests only and are lifted.
  A program on QtGui gets the xcb platform plug-in and the package's image-format and icon-engine plug-ins in its link
  (Qt finds plug-ins by listing folders, so no name of them is in the program).
- **The X11 layer and the system calls (linux/lx_*.c, the Linux layer's owner applies it):** 88 core XCB functions Qt's
  xcb plug-in and the helpers call (extension data "not present", setup formats, depths and the TrueColor visual,
  window attributes and configuration, geometry, trees, coordinates, the pointer, focus, grabs, properties, atom names,
  selections between the program's own windows, pixmaps, PutImage of 32-bit ZPixmaps and bitmaps, colormaps, cursors,
  fonts, the core keyboard and modifier maps, queued events), FocusIn/Out, Enter/Leave, PropertyNotify, the selection
  events and ReparentNotify in XCB's form, 11 Xlib calls Qt 5's closure makes (XDrawRectangles,
  XCreateBitmapFromData, GC settings that draw solid, XmbTextListToTextProperty, ...); `ppoll` (Qt's event loop waits
  through it: qt_safe_poll); and the runtime's Qt defaults when unset: QT_QPA_PLATFORM=xcb, QT_XCB_GL_INTEGRATION=none,
  QT_ACCESSIBILITY=0, QT_X11_NO_MITSHM=1. With DAISY_X11_TRACE=1 the layer prints each xcb_map_window and each
  xcb_put_image with how many of its pixels differ from the first (the test's evidence that the program drew).
- Fonts: fontconfig and FreeType lifted, /etc/fonts and the DejaVu fonts from the package through the path map. D-Bus:
  libdbus lifted, no session bus (QtDBus reports it and the editors go on).
- **Second batch.** Done in tools/elf2mac.py: a closure with QtGui also fetches Qt's SVG image and
  icon plug-ins (qt6-svg-plugins, libqt5svg5: FeatherPad's icons are SVG), which the link then includes with the other
  plug-ins. For the Linux layer's owner (a second patch, on the first): the clipboard and the Mac's pasteboard both ways
  (a copy in the program: the layer asks the owner for UTF8_STRING at once and puts the answer on the pasteboard; while
  the program owns nothing, or once another Mac app copied, the pasteboard is the owner and answers TARGETS,
  UTF8_STRING, STRING and text/plain itself; the program gets SelectionClear when it loses the clipboard); Command is
  X's Control and Control is Super, in the key table and the state bits, so Command-C, -V and -S do in a Linux editor
  what they do in a Mac one; and a test hook (DAISY_X11_TEST: typing, keys, clicks, a resize as the Mac makes one, the
  pasteboard set and read, the window's pixels to a PPM). Resizing itself was already there (the Mac window's
  resize is ConfigureNotify, the buffer kept, Expose).

Run commands (an Apple-silicon Mac; the lift is long):

    python3 tools/elf2mac.py unpack juffed_<ver>_amd64.deb /Volumes/<disk>/qt5/juffed        # fetches the closure
    python3 tools/elf2mac.py build /Volumes/<disk>/qt5/juffed/usr/bin/juffed /Volumes/<disk>/qt5/out --root /Volumes/<disk>/qt5/juffed --arch arm64 --name JuffEd
    DAISY_X11_TRACE=1 DAISY_X11_HIDDEN=1 /Volumes/<disk>/qt5/out/JuffEd /tmp-free/hello.txt   # 20 s, then stopped
    (FeatherPad the same, with featherpad_1.6.1-1_amd64.deb)

`tests/linux/qt/run.sh [work] [juffed featherpad]` does all of it and judges each criterion below, the "shown" run
through LaunchServices when this user is at the console (the hidden one always). Pass criteria, each from the run's own output: the link reports nothing unresolved; the program is still running at
20 s (no "stops by name", no fault); stderr has `x11: xcb_map_window` for its main window at a size over 200x200 and at
least one `x11: xcb_put_image` into that window with over 1,000 pixels unlike the first (the editor drew its menu,
toolbar and the file's text); Qt printed no "could not load the Qt platform plugin". With the second batch also: the file the editor opened starts with what
was typed and saved (Command-S); after Select All + Copy the Mac's pasteboard holds the file's text; text put on the
pasteboard is in the saved file after Paste + Save; the window's picture after a resize to 900x700 is 900x700 and not
blank; and the same with the window shown. Not yet: images and rich text on the clipboard (text only), INCR transfers
over 256 KB, drag and drop, the primary selection.

## 6. Display, graphics, sound, input, fonts

| Linux | onto | reuse in DAISY |
|---|---|---|
| **SDL2 / SDL3 / SDL 1.2** (most Linux games) | a native arm64+x86_64 Mac SDL2 (zlib licence) in the app, through the SysV bridge; SDL 1.2 via sdl12-compat; the program's own libSDL2.so is not lifted | SDL structs are the same on every platform for one version (SDL_SysWMinfo excepted); SDL_RWops and audio/thread callbacks bridge both ways. **SDL2 works**, below |
| GLFW, GLUT | native Mac builds, same way | |
| OpenGL through GLX | contexts drawing into IOSurfaces shown on a layer | `w64/glcore.h` (shared by wgl.m and gl32.m); glXGetProcAddress -> the same generated table (`gl_gen64.h`) |
| EGL / GLES | ANGLE on Metal (BSD) | |
| Vulkan | MoltenVK or KosmicKrisp on Metal; SPIR-V -> MSL by SPIRV-Cross harvested at build time (B4 rule) | |
| X11 (Xlib/xcb) | an in-process X client library on AppKit: windows = NSWindow, events from NSEvent, XImage/XPutImage -> CGImage, keysyms from key codes; no X server, no XQuartz (details below) | `win.h` window creation off the main thread (mkns) |
| Wayland | wl_surface -> NSWindow with a CAMetalLayer, xdg-shell -> window management, wl_seat -> input | |
| ALSA, PulseAudio, PipeWire | AudioQueue output (and input) | the WASAPI device in `w64/game.m` |
| OpenAL | OpenAL Soft (LGPL) built for the Mac | `runtime/openal32.c` |
| evdev/udev gamepads | GameController.framework, through SDL's own Mac backend | |
| fontconfig + FreeType | lifted with the program, with a generated fonts.conf listing /System/Library/Fonts, /Library/Fonts, ~/Library/Fonts | |
| GTK 3/4, Qt 5/6 | lifted with the program onto the X11 layer first; native Mac Qt (same version) later | |

**The bridge (`BRIDGES` in tools/elf2mac.py, `linux/lx_bridge.c`).** A bridged soname is never the
package's file: the build generates a stub library of that soname (clang + ld.lld) exporting every function the C
headers in the kit declare (`c_api`: Debian's libsdl2-dev, 877 SDL functions), each `mov eax, LX_BRIDGE_NR + id;
syscall; ret`. ld.so loads it as any library; `lx_syscall` sends the number to `lx_bridge`, which calls the Mac
function of that name (dlsym on the Mac library: `$DAISY_SDL2`, beside the program, `../Frameworks`,
`$DAISY_FNALIBS/osx` from tools/fnalibs.sh, then /opt/homebrew/lib and /usr/local/lib) with the arguments moved by
their class: integers and pointers from rdi rsi rdx rcx r8 r9 and the stack to x0-x7, float/double from xmm0-7 to
v0-7, narrow integers extended (SysV leaves their upper bits undefined, Apple's ABI does not), function pointers
replaced by host trampolines that run the guest function through `lx_guest_call` (the thread's registers saved, the
function run below the caller's frame with a stub return address, the registers restored). Pointers pass as they are:
the program's memory is the process's. Variadic functions, structures by value (SDL_GUID) and va_list are refused by
name at build time (34 of 877) and stop the program by name if called. Proven by `tests/linux/glibc/sdlprog.c` built
against Debian's libsdl2-dev: the Mac's SDL 2.32 (Homebrew's sdl2-compat in this run; the FNA kit's SDL2 when present)
opens a window, the Metal renderer clears it to 0x2080c0 and fills a rectangle, SDL_RenderReadPixels reads
ff2080c0 and ffff1000 back, float scale arguments and float results through pointers round-trip, and an event watch
(a callback from the Mac's SDL into lifted code) runs once; SDL_SetError (variadic) stops with its name.
**Second round.**
- *GL, EGL, Vulkan.* libGL.so.1 (Debian's libgl-dev headers: gl.h, glext.h, glx.h, khrplatform.h; 3,027 functions)
  goes to Apple's OpenGL.framework; the context is the Mac's (SDL_GL_CreateContext makes it; DAISY's own GL layer in
  `w64/` serves WGL programs and is not needed under SDL). libEGL.so.1 (157) and libvulkan.so.1 (vulkan_core.h, 670;
  `VK_DEFINE_HANDLE` types are 64-bit) are bridged the same way, Vulkan to MoltenVK or a Vulkan loader when the Mac has
  one. Every stub's guest address is in the table (`lx_bridge_fn.stub`), so SDL_GL_GetProcAddress, glXGetProcAddress
  (ARB), eglGetProcAddress, vkGetInstanceProcAddr/vkGetDeviceProcAddr and SDL_Vulkan_GetVkGetInstanceProcAddr hand
  out pointers the program can call, and NULL for a name the Mac's library lacks (glSpecializeShader on Apple's GL 2.1).
  Bridging SDL2 places the GL and Vulkan stubs too (a stub needs no relocation, so it works whether or not ld.so loaded
  its library). With no Vulkan on the Mac, VkResult functions answer VK_ERROR_INITIALIZATION_FAILED and the
  GetProcAddr calls NULL, as a Linux box without a driver does. Integer arguments past the eighth go on the Mac's
  stack packed at their natural size (Apple's rule; glTexImage2D has nine), and stub libraries get the symbol
  versions the program asks for (ALSA_0.9, PULSE_0). Proven: `sdlgl.c` (GL 2.1 Metal on an Apple-silicon Mac) clears a
  framebuffer object to (0.2, 0.4, 0.6) and draws a red triangle; glReadPixels reads 336699ff and ff0000ff; the
  framebuffer functions came only from SDL_GL_GetProcAddress, glClearColor from glXGetProcAddressARB, glGetString from
  eglGetProcAddress. `vkprog.c` with no MoltenVK installed: told "no driver", not stopped; the MoltenVK path
  itself is untested.
- *Callbacks on the Mac library's threads.* The first callback on a thread the program did not create gets a guest
  thread there (`foreign_thread`, lx_rt.c): registers, a 1 MB stack, and glibc TLS made by ld.so's own
  `_dl_allocate_tls` run on a zeroed provisional block, given pthread_create's header (self pointers, the main
  thread's stack and pointer guards). SDL_AudioSpec's callback (inside the structure) is swapped for a trampoline.
  Proven in `sdlprog.c`: SDL's audio callback ran 37 times in 400 ms on its own thread, with the userdata and the
  4,096-byte length SDL promised, writing errno (TLS); a timer callback ran its 5 times on SDL's timer thread.
- *Floating-point callbacks and printf-like calls.* Trampolines take six integer and eight floating-point arguments
  (arm64 keeps the two kinds in their own registers, so one shape receives any callback) and come in two pools, integer
  and floating-point results. Not proven by a test: no function in these libraries takes a callback with float
  arguments. A printf-like variadic (a format, then ...) is formatted by the program's own vsnprintf, from a SysV va_list
  built from the registers and stack the caller left, and the Mac function gets "%s" and the text through a variadic
  prototype (Apple's ABI puts variadic arguments on the stack): SDL_SetError("code %d, %s, %.2f, %lx", ...) reads back
  "code 42, text, 2.50, beef", SDL_Log prints. scanf-like functions and va_list parameters stay refused.
- *ALSA and PulseAudio* (`linux/lx_audio.c`): the PCM playback API (snd_pcm_open, set_params, the hw_params set,
  writei, delay, avail, state, drain, drop, recover, close, snd_strerror) and the simple API (pa_simple_new, write,
  drain, flush, get_latency, free; pa_strerror) on one AudioQueue per stream: a ring the program's writes fill (a full
  ring blocks the write), three period buffers the queue's thread refills, U8/S16/S32/float32, 1-8 channels.
  DAISY_AUDIO_MUTE plays at volume 0, DAISY_AUDIO_LOG prints each stream's numbers at close. Proven (`audioprog.c`,
  muted): ALSA 48 kHz stereo S16, 24,000 frames written and 24,000 played, the queue seen running; Pulse 44.1 kHz mono
  float32, 11,025 written and played. Capture answers an error (not carried yet).
Not yet: capture, ALSA's mmap and async interfaces and the mixer API, PulseAudio's full asynchronous API (pa_context,
pa_stream, mainloops), PipeWire; glX/egl context functions (programs that make their own GLX/EGL contexts rather than
SDL's), Vulkan run against MoltenVK, callbacks on a Mac library's thread delivering signals or faulting (the guest
thread there has no signal frame), structures by value (SDL_GUID), va_list parameters.

**X11 (`linux/lx_x11.c`, `linux/lx_x11mac.m`, `linux/lx_x11.h`).** An in-process Xlib, XCB, MIT-SHM
and GLX on AppKit, bridged like the libraries above (libX11.so.6, libxcb.so.1, libXext.so.6, libGL.so.1's glX
functions; libXrender.so.1, libXi.so.6 and libXrandr.so.2 answer "absent": every function 0/False/NULL, XIQueryVersion
BadRequest). Two halves, because Xlib's headers and AppKit's cannot share a file (Cursor, Picture, Region): the Xlib
half is compiled with Debian's own X11 headers from the kit (the Display, Screen, Visual, XImage, XEvent and XFontStruct
a program reads through Xlib's macros are those; LP64 lays them out alike), the AppKit half sees no X type.
- One display per process, one screen, depth 24 TrueColor (pixel = 0x00RRGGBB). Drawables are pixel buffers drawn in
  software, exactly: XFillRectangle(s), XDrawRectangle, XDrawLine(s), XDrawPoint(s), XDrawArc, XFillArc, XFillPolygon,
  XCopyArea, XPutImage, XClearArea/XClearWindow; XDrawString and XDrawImageString with the Mac's fixed-pitch font
  (CoreText Menlo at the XLFD's pixel size, "fixed" = 13). XGetImage reads the buffer back. A top-level window is an
  NSWindow whose layer shows the buffer at each flush (XFlush, XSync, reading events); child windows keep their own
  buffer and are not composited into their parent yet.
- XImage's function pointers (which XDestroyImage, XGetPixel, XPutPixel, XSubImage are macros over) are bridge stubs
  (`lx_XDestroyImage`...: BRIDGES `extra`), so the program calls guest-callable addresses.
- Events: Expose, MapNotify/UnmapNotify/DestroyNotify, ConfigureNotify (moves and resizes, the buffer kept north-west),
  KeyPress/KeyRelease (X keycode = the Mac's virtual key code + 8, a US keymap: XLookupString, XLookupKeysym,
  XKeysymToKeycode, XkbKeycodeToKeysym, XStringToKeysym), ButtonPress/Release (wheel = buttons 4-7), MotionNotify,
  Enter/LeaveNotify, FocusIn/Out, PropertyNotify, ClientMessage (the close button sends WM_DELETE_WINDOW when the
  program asked for it with XSetWMProtocols; otherwise the program ends, as a window manager kills it), and XSendEvent
  to itself. ConnectionNumber is a pipe that holds a byte while events wait; the layer's poll, select and pselect6
  pump the Mac's events while a program waits on it.
- Properties and atoms (the 68 predefined, the rest interned): XChangeProperty, XGetWindowProperty, XStoreName,
  XSetWMName, Xutf8SetWMProperties, _NET_WM_NAME sets the window's title.
- MIT-SHM: shmget/shmat/shmdt/shmctl are in the layer now (IPC_PRIVATE segments as shared anonymous memory), and
  XShmPutImage/XShmGetImage are XPutImage/XGetImage on that memory.
- GLX 1.4: glXChooseVisual, glXChooseFBConfig and friends answer one RGBA8/depth24/stencil8 double-buffered config;
  a context is a CGL legacy (2.1) context on Apple's OpenGL; making it current on a drawable binds a framebuffer object
  of the drawable's size, and glBindFramebuffer(EXT)(..., 0) binds that object (the layer overrides those two entry
  points); glXSwapBuffers reads it back into the window's pixels.
- XCB: connect, the setup and its screen iterator, generate_id, create/map/unmap/destroy_window with value lists,
  change_property, intern_atom (+reply), create/change/free_gc, poly_fill_rectangle, get_image (+reply, data),
  send_event, poll_for_event, wait_for_event, flush, get_file_descriptor, request_check; replies and events come from
  the program's own malloc, since it frees them. The bridge now passes xcb's small structures by value (a cookie is a
  32-bit integer; an iterator is two registers each way).
Proven (hidden windows, DAISY_X11_HIDDEN): `xlibprog.c` (MapNotify and Expose; a 100x50 rectangle 2080c0, a red line,
"Hello X11" in 170 dark pixels, all read back with XGetImage; its own key event woke poll() on ConnectionNumber and read
as "A" with Shift; WM_NAME; MIT-SHM into a pixmap 00ff80; RENDER absent), `glxprog.c` (GLX 1.4 on "GL 2.1 Metal",
cleared to 4080bf with a green quad, the same from glReadPixels and from XGetImage after glXSwapBuffers, framebuffer 0
after the program's own), `xcbprog.c` (the same window model through XCB). Negative control: XkbGetKeyboard stops the
program by name.
**Selections, the clipboard, drag and drop (`tests/linux/x11sel`, 20 arms).**
Xlib (GTK's XSetSelectionOwner, XGetSelectionOwner, XConvertSelection) and XCB (Qt's) share one owner table. The Mac
is two windows of the layer: the pasteboard (an X client and owner) and the source of a drop. When the program takes
CLIPBOARD, PRIMARY or XdndSelection, the layer asks the owner at once, as a clipboard manager does: TARGETS, then text
(UTF8_STRING first), and for CLIPBOARD also text/html and image/png, each into its own property; an INCR answer (ICCCM
2.7.2; GTK past 256 KB) is read piece by piece, at most 256 MB. CLIPBOARD's kinds go onto NSPasteboard together
(string, HTML, PNG). PRIMARY stays in the layer, never on the pasteboard, and still answers once its window is gone.
Paste in: with no owner in the program (or after another Mac app copied: SelectionClear), the pasteboard answers
TARGETS, text, text/html and image/png (a TIFF re-encoded as PNG), past 256 KB as INCR. A drop from the Mac (files as a
text/uri-list, or text) goes to an XdndAware window as XdndEnter and XdndPosition, then XdndDrop once its XdndStatus
accepts; a drag the program starts (XdndSelection taken with button 1 held) becomes the Mac's drag when it leaves the
window, and its end is the program's button release. Command is X's Control (Command-C/V). Tests use a private
pasteboard (DAISY_X11_PASTEBOARD) and DAISY_X11_TEST's steps (p/P, h/H, i/I, s, d). A Mac drag over the window sends
XdndPosition at every move and answers with the program's last XdndStatus; leaving sends XdndLeave; letting go before
the program answered waits for its Status (Drop or Leave). MULTIPLE (ATOM_PAIRs, a failed pair's property None) and
TIMESTAMP are answered. The test builds the real layer: it fetches Debian's pinned X11 headers when the Mac has none,
and lx_x11.c built with LX_X11_REQUIRE stops without them (it used to compile to nothing, and a check once passed on
that). Not done: the Mac's drag out is only proven up to the hand-over (a session on screen needs a person), rich
text other than HTML.
Not yet: child windows composited into their parent (toolkits draw everything in one top-level, mostly), cursors (XDefineCursor answers but
shows the Mac's arrow), XIM/XIC input methods (XOpenIM answers NULL, so programs fall back to XLookupString), Xft and
XRender (programs ask and fall back to core drawing), the rest of XCB's requests, multiple screens, colormaps other
than TrueColor, GC clipping and line styles, XKB, a window shown on screen proven by a test (the tests keep windows
hidden).

**What GTK 3 and Qt 5 would add (not attempted).** Both are lifted with the program (they are the program's libraries),
so what matters is what they ask of the layer:
- GTK 3 on X11: it draws with cairo into XRender pictures or, without RENDER, into shared-memory images (cairo's
  xlib-xcb surfaces) - the image path works if XShm and XGetImage/XPutImage are complete; it needs XInput2 for input
  (GDK can fall back to core events, it does when XIQueryVersion fails), XKB (gdk uses Xkb for key maps: XkbGetMap,
  XkbGetNames, XkbSelectEvents, XkbKeycodeToKeysym - the first three are not there), XFIXES and XDamage (optional),
  selections and the clipboard, XSettings (an atom-based protocol over properties, from a manager window), _NET_WM
  hints honoured (maximize, fullscreen, transient), child windows composited, and fontconfig + FreeType + HarfBuzz +
  pango (lifted, with a fonts.conf listing the Mac's font folders) plus GLib's main loop polling the display's fd
  (works: poll is pumped). dbus (at-spi accessibility) is optional and can be absent.
- Qt 5 on X11 (the xcb platform plugin, dlopened from plugins/platforms/libqxcb.so - the dlopen route above finds it
  in the package): it speaks XCB only, and asks for xcb-xkb, xcb-render, xcb-shm, xcb-image, xcb-icccm, xcb-keysyms,
  xcb-randr, xcb-xfixes, xcb-shape, xcb-sync, xcb-xinerama, xcb-xinput, xcb-glx, and xkbcommon(-x11) for key maps -
  each its own bridged soname, mostly answerable "absent" except shm, image, icccm, keysyms and xkb, which need real
  answers; XCB's generic reply path (xcb_wait_for_reply, xcb_send_request for extensions) and its event queue for
  input; GLX or EGL for Qt Quick (GLX works here). Qt's own fonts go through fontconfig + FreeType (lifted).
- Both: a theme and icon lookup (files in the package), D-Bus (absent is fine), and the selection protocol for copy and
  paste. The likely order: XKB key maps, selections/clipboard, child-window compositing, then the xcb-* sonames for Qt.



## 7. Walls, named

- **Code made while running** (JIT: LuaJIT's JIT mode, Java, Mono/.NET JIT, browsers, emulators with dynarecs):
  memory a program maps or protects as executable outside every module is never made executable; it is noted
  (`linux/lx_common.c` `lxc_code_note`), and if the program jumps into it the stop names the library and its generator
  (exit 77). LuaJIT in a Linux package gets no code memory in its jump range, so it stays in its interpreter
  (`lx_sys.c` `luajit_near`). Java packages go to the Java route (`tools/java2mac.py`). docs/CODEGEN.md "Run-time code
  generators".
- **x86-64-v2/v3 builds** (RHEL 9 glibc needs SSE4.2; v3 needs AVX2): the lifter's cpuid offers neither yet.
- **Case-insensitive Mac disks:** two package files differing only in case collide; intake must find and refuse them.
- **16 KB pages:** MAP_FIXED at a 4 KB-only boundary cannot be honoured; partial-page mprotect/munmap are rounded.
- **Linux-only kernel features:** io_uring, ptrace, namespaces/containers (Steam's pressure-vessel: take the game,
  not its runtime), kernel modules, /dev/dri direct GPU access, anti-cheat. Refused by name.
- **the Intel SIGSYS route**: to measure before building. (x18 and tpidr_el0 are settled for arm64: the route lifts.)
- **Licences:** glibc and OpenAL Soft are LGPL (shipped as a kit with source); SDL, ANGLE, MoltenVK, SPIRV-Cross are
  permissive.

## 8. Hook into intake

`tools/intake.py` (`linux_sniff`, `linux`), Windows rules first wherever an input could be either:
- A file that can only be Linux, told from its first bytes (an ELF or AppImage, .deb, .rpm, snap/squashfs, makeself
  `.run`, Flatpak by name) goes straight to `elf2mac.unpack`. A loose ELF outside Downloads/Desktop/Documents/home
  keeps its own folder as the package (its libraries sit beside it), as a lone Windows .exe does.
- A tarball is unpacked by `elf2mac.unpack` (Python's readers: every member, links kept inside the folder) for either
  route; 7-Zip opened only the outer layer of a .tar.gz, so a Windows tarball found no program before. When Python
  cannot read it (zstd before Python 3.14) the general tools run as before.
- A tarball, zip or folder with no Windows program and an ELF program is ranked by `elf2mac.rank`; one with a Windows
  program stays Windows even with ELF files beside it.
- The JSON line: `kind: "linux"`, `package` (deb, rpm, tar, appimage, folder, elf, ...), `folder` (the package's root,
  "/" when it runs), `exe` (the program's path inside it), `bits`, `machine`, `type`, `route` (elf2mac's: lift-x86_64,
  lift-x86_64-dynamic, lift-arm64, lift-arm64-dynamic, lift-i386, refused), `title`, `needed`, `skipped`, `collisions`, and
  `candidates: [{exe, score, why}]` best first. DAISY_EXE picks another ELF inside the package; `--check-exe` accepts
  one; `--list` of a folder with no Windows program lists its ELF programs with `kind: "linux"`.
- `app/convert.sh`: kind linux runs `elf2mac.py build <folder>/<exe> <out> --name <n> --root <folder>` (every route
  above, the slices this Mac builds), puts the program in `<title>.app/Contents/MacOS`
  and the package's files in `Contents/Resources/root`, and installs the app like a converted Windows program.
- The app kit (`app/build_app.sh`) ships `tools/elf2mac.py`, `ostree.py`, `openpgp.py`, `linux/` and the arm64 and 32-bit ARM lifters (`a64lift`, `a32lift`).
  Not yet: a console program in an .app has no terminal; the path map of section 5.
- `elf2mac.identify` now streams .deb, .rpm and tarball members and reads only an AppImage's head (it read whole
  files, gigabytes for a big package).

## 8b. i386 programs

A 32-bit x86 Linux program (ELF class 32, EM_386) becomes a native Mac program the way an x86-64 one does: its code is
lifted ahead of time to C and compiled for this Mac. Nothing interprets, translates or emulates it at run time.

- **The lifter.** The 32-bit lifter (`pe2mac/lift_a64.py`, bits 32), the one the 32-bit Windows and Mac routes lift
  with on Apple silicon. Its memory model is the 4 GB window: guest address x is `pe2_mem + x`, so a 32-bit program's
  pointers stay 32 bits and wrap as they do on Linux. `Lifter32` changes three ABI facts: `int 0x80` is
  `lx32_int80(c, next)` (registers synced and reloaded; the instruction and the one after it start blocks, for
  SA_RESTART and for a clone child or a signal return); `gs:` is the thread pointer (`c->fsbase`, where Windows reads
  `fs:`); reading `%gs` gives the selector set_thread_area handed out (0x63). AVX-512 and `fs:` stop the lift by name.
- **Discovery** (`Disc32`). Every function the exception tables (`.eh_frame` FDEs: gcc and glibc's assembly describe
  every i386 function) or sized symbols bound is decoded whole, linearly, which reaches switch cases; then recursive
  descent from the entry, function symbols, init/fini arrays, landing pads, and relocation targets (REL: the target is
  the word in place + the bias). Jump tables make their cases block starts: absolute (`jmp [idx*4 + T]`, non-PIC),
  GOT-relative (`mov r, [ebx + idx*4 + D]; add r, ebx; jmp r`, the GOT from DT_PLTGOT, `_GLOBAL_OFFSET_TABLE_`,
  `.got.plt`, or read from the code's `call thunk; add ebx, imm`), and table-relative (glibc's i386 string functions,
  `BRANCH_TO_JMPTBL_ENTRY`). A table is read only while its entries are instruction starts of the function holding
  the jump (or up to the `cmp idx, N; ja` bound outside one): read past its end, a table gave targets in the middle of
  instructions (Debian's libc: 373 undecodable and 43 `cli`). An indirect `jmp reg` no table explains (gcc's computed
  goto in glibc's vfprintf, a tail call through a pointer) makes every instruction of its function a block start. A
  GOT-relative `lea` of code (callbacks, ld.so's `_dl_runtime_resolve`) is an entry.
- **MMX** (`Lifter.mmx` in `pe2mac/lift_a64.py`, shared with the 32-bit Windows route): moves on `c->mm[n]`; every
  other MMX instruction is its 128-bit twin on a temporary holding the 64 bits (punpckh*, pack*, phadd/phsub, palignr,
  pshufb, pextrw/pinsrw with their layouts fixed up; pshufw as pshuflw; the SSE conversions with an mm operand as the
  dq forms' low half; maskmovq and cvtpi2ps written out). 3DNow! stops by name. `tests/arm64/mmxdiff.py` runs every
  form lifted on arm64 against the processor's own under Rosetta. `xsavec` is
  lifted as xsave with the compacted header.
- **Layout.** A fixed-address program (ET_EXEC, usual for i386) sits at its own addresses: nothing in it moves, no
  pointer guessing. A PIE or static-pie goes to 0x56555000 (where Linux puts one); a static-pie's REL words are left
  as linked for its own `_dl_relocate_static_pie` (REL keeps the addend in place: applying it here too would add the
  base twice). The package's libraries from 0x60000000, the i386 kit's in fixed slots from 0xe0000000 (`KIT_SLOTS32`,
  so each is lifted once into the lift cache), the main stack under 0xfe000000, runtime stubs at 0xffff0000.
- **glibc** (`Link32`). Only a glibc set is linked for i386: Debian 13's i386 ld.so is lifted with the program and
  links everything at run time through the layer (`linux/lx32_sys.c` `vcall`, the x86-64 layer's protocol on window
  addresses). The i386 userland kit is pinned like the x86-64 one (`USERLAND32`: libc6, libgcc-s1, libstdc++6 i386,
  SHA-256 and SHA-1) and kept in its own folder (`~/Library/Caches/DAISY/linux-kit/debian13-i386`, `DAISY_LINUX_KIT32`).
  No vDSO is offered (no AT_SYSINFO), so glibc's syscalls go through its `_dl_sysinfo_int80`: `int 0x80`, lifted.
- **The i386 layer** (`linux/lx32.h`, `lx32_rt.c`, `lx32_sys.c`, `lx32_sig.c`). The window is reserved read-write
  whole (pages cost nothing until touched); the layer keeps the map of what is in use, so `mmap2` without an address
  never lands on the image, the stack or the heap, a freed range comes back zeroed, MAP_FIXED_NOREPLACE is honoured,
  and `mremap` grows in place or moves. System calls by i386 number (`I386_SYSCALLS`, 167 answered), with the i386
  layouts: stat64 (96 bytes), statx, statfs64, iovec, sysinfo, rusage, the old 32-bit timespec beside every
  `*_time64` call, 64-bit offsets in two registers (`_llseek`, `pread64`, `ftruncate64`), old_mmap's structure,
  `ugetrlimit`'s 32-bit RLIM_INFINITY. Threads: `clone` in its i386 argument order (flags, stack, ptid, tls, ctid),
  CLONE_SETTLS from a `struct user_desc`; `set_thread_area` hands out GDT entry 12; futex WAIT/WAKE/BITSET/REQUEUE/
  WAKE_OP; fork and wait4 with signal numbers converted. Signals: the i386 frames Linux builds (rt_sigframe for
  SA_SIGINFO, sigframe otherwise), sigreturn and rt_sigreturn, masks, sigaltstack, SA_RESTART (the `int 0x80` runs
  again), SA_RESETHAND, SA_NODEFER, rt_sigsuspend; the Mac's signals reach the program once it has a handler.
- **Walls, named in the code** (each stops with its reason, none is silent):
  - Libraries the Mac answers for x86-64 programs (SDL2, GL, X11, Vulkan, ALSA, PulseAudio: BRIDGES) are refused for
    i386 (`BRIDGE32_WHY`): they return host pointers a 32-bit program cannot hold. A bridge for i386 needs every such
    object copied into, or handled inside, the window first. A package that ships its own i386 copy is lifted with it,
    and then stops at that copy's own X11/GL needs.
  - A memory fault inside lifted 32-bit code is not delivered to the program's own SIGSEGV handler (the 32-bit
    lifter keeps no precise state at each access, `Lifter.precise` is 64-bit only): the process stops with the guest
    address named, exit 139. Traps (int3, ud2, divide error) are delivered.
  - Memory protection is not modelled in the window: mprotect changes nothing, a guard page does not fault, a shared
    writable file mapping is a private copy (named once on stderr).
  - A dynamic i386 program without glibc's ld.so in its set (musl, or no libc) is refused by name.
  - Not yet in the table (named once at run time): SysV IPC, epoll/eventfd/inotify, setitimer, signalfd, memfd,
    recvmmsg/sendmmsg. Sockets (`socketcall` and the direct calls), execve, timers and timerfd: section 8c.
- **To run on a build Mac** (none of this can run on a Mac without capstone): `tests/linux/build.sh <work>` builds
  `hello32.c` fixed-address and static-pie with clang `-target i386-unknown-linux-gnu` + ld.lld, lifts them with
  `elf2mac.py build`, runs them (exit 42, last line `done`); `python3 tools/elf2mac.py --selftest` with capstone
  installed runs the two lifter arms a development Mac reports UNKNOWN (a GOT-relative jump table read from a pc thunk, and
  `int 0x80`/`gs:`/`%gs` in the emitted C, MMX on `c->mm[]`, a computed goto). The glibc arm needs `DAISY_DEBROOT32`: an unpacked Debian i386 root with
  libc6-dev:i386 (or the kit plus crt files) to compile `tests/linux/glibc/cprog.c` with `-m32`.

## 8c. What the three layers share

The x86-64 and arm64 layer (`lx_sys.c`) and the i386 one (`lx32_sys.c`) answer these through one file, which takes
host pointers and the guest's own layouts (a 32-bit msghdr, a 32-bit timeval) from its caller. Its selftest
(`cc -DLXC_SELFTEST linux/lx_common.c`, run by elf2mac's selftest) has 39 named arms with negative controls.

- **Running another program** (execve; posix_spawn, system and popen through it). Never Linux code as it is. The
  target, in order: a program of the same package converted with this one (`app/convert.sh` converts the package's
  programs the main one names in its own bytes, at most 8, into `Contents/MacOS/lxN-<name>`, and lists them in
  `Contents/Resources/lxexec.map` as `<path in the package>\t<file>`; the path is matched from the package's "/" or
  as a host path inside the app's copy of it); a Linux program of the package that is not in the map is refused with
  ENOEXEC and named on stderr; then the Mac's own program at that path (`/bin/sh`, `/usr/bin/env`, ...) or its Mac
  twin (`xdg-open`, `x-www-browser`, `sensible-browser`, `gio`: `open`; `dash`: `sh`); a `#!` script the Mac runs as
  it is. Every layer's vfork-style clone is a fork child, so the spawn's execve replaces only the child.
- **Sockets**, x86-64, arm64 and i386 (`socketcall` and calls 359-373): AF_UNIX (a 108-byte path; an abstract name
  answers ECONNREFUSED, none exist on the Mac), AF_INET, AF_INET6 (10 <-> 30) addresses both ways; SOCK_NONBLOCK and
  SOCK_CLOEXEC; MSG_* flags both ways (MSG_NOSIGNAL is SO_NOSIGPIPE on the socket from then on); SOL_SOCKET, TCP, IP
  and IPv6 options by name (SO_RCVTIMEO/SNDTIMEO in the guest's timeval, SO_PEERCRED from getpeereid and
  LOCAL_PEERPID, SO_DOMAIN/SO_PROTOCOL); sendmsg/recvmsg with SCM_RIGHTS in Linux's cmsghdr (an 8-byte cmsg_len on
  64-bit, 4 on i386; MSG_CMSG_CLOEXEC); SCM_CREDENTIALS is refused. Not yet: recvmmsg/sendmmsg.
- **Timers**: timer_create/settime/gettime/getoverrun/delete on a dispatch timer; SIGEV_SIGNAL, SIGEV_NONE and
  SIGEV_THREAD_ID (glibc's SIGEV_THREAD runs on it), the siginfo SI_TIMER with the timer's id and sigval; TIMER_ABSTIME.
  **timerfd**: a pipe the timer marks readable, read as an 8-byte expiration count (EAGAIN when nonblocking and none
  is due), poll works on it. **rt_sigtimedwait** in every layer (a thread waiting for a signal takes a process-directed
  one first; a handled one ends it with EINTR; the timeout gives EAGAIN). Overruns are not counted (0).
- **Terminals**: TCGETS/TCSETS(W/F) convert every flag of c_iflag, c_oflag, c_cflag (CSIZE, the speed in CBAUD) and
  c_lflag and every control character (VMIN/VTIME and the rest by their Linux indices, a disabled one 0 <-> 0xff),
  both ways; TCSBRK, TCXONC, TCFLSH, TIOCSCTTY, TIOCNOTTY, TIOCGPGRP/SPGRP, TIOCOUTQ, TIOCGWINSZ/SWINSZ, FIONREAD, FIONBIO.
- **futex** (all layers): WAIT, WAKE, the BITSET pair, REQUEUE/CMP_REQUEUE and WAKE_OP, whose oparg and cmparg are
  12-bit signed fields (sign-extended as the kernel does: the i386 layer read them zero-extended). Linux's
  CLOCK_MONOTONIC is the Mac's CLOCK_UPTIME_RAW in every layer (the i386 one used CLOCK_MONOTONIC).

## 8d. 32-bit ARM programs

armhf (ARMv7, VFPv3, hard-float) and armel Linux programs, EM_ARM. No Mac can run AArch32 code (Apple silicon has no
AArch32 state), so the code is lifted, A32 and Thumb-2, by `tools/a32lift/la32.py` to C over a register file
(`linux/lr32_cpu.h`), compiled by clang for the Mac's processor (both slices from one lift). Route `lift-arm`.

- **The lift.** Blocks run from one entry to the next control transfer; a block loads the registers it uses, stores
  the ones it wrote and leaves by `musttail` to the next block or to `lr32_go` (the dispatcher), so the host stack
  never grows with the guest's calls. A block key is the address with bit 0 set for Thumb, exactly what an
  interworking branch (bx, blx, ldr pc, pop {pc}) carries. Entries: the entry point, function symbols (their value
  carries the Thumb bit), mapping symbols ($a $t $d) when .symtab is kept, `.ARM.exidx` starts (no mode: the mapping
  symbols say it, else the mode most functions have, else the other one when only that decodes as code), relocation
  targets, return addresses (only where code follows: a call to a function that never returns is often followed by a
  literal pool), branch targets, switch tables (tbb/tbh, `ldr pc, [pc, rI, lsl #2]`, `add pc, pc, rI, lsl #2`, bounded
  by the `cmp` before them), code addresses made in code (`ldr [pc]` + `add rX, pc`, PIC `movw/movt` + `add rX, pc`,
  `adr`), and every instruction of a function holding a jump no table explains (literal words it loads skipped).
  Conditional execution and IT blocks become `if`; an instruction inside an IT block is never a block start.
  Carried: the whole ARMv7-A integer set with its flags (shifter carry-out, AddWithCarry), multiplies and divides,
  bit-field and extend instructions, saturation and Q, the ARMv6 byte/halfword SIMD and GE with sel, the DSP
  multiplies, loads and stores in every addressing mode, ldm/stm in all four directions, ldrex/strex (byte, halfword,
  word, doubleword: a per-thread monitor and a compare-and-swap, `linux/lr32_excl.c`), barriers, VFPv3 (arithmetic,
  VMLA's rounded product, fused VFMA, compares into FPSCR, vmrs/vmsr, conversions that saturate and give 0 for NaN,
  vldm/vstm/vpush/vpop, every vmov form). Not carried: NEON (Advanced SIMD) stops by name (`lr32_unlifted`); AT_HWCAP
  does not offer NEON, so glibc takes its VFP and integer string functions.
- **What leaves the program** (`linux/lr32_rt.c`): `svc #0` with the EABI number in r7 (`lr32_svc`: the number turned
  into the shared layer's by name, `ARM_SYSCALLS` -> `linux/lr32_sysnr.h`; pread64/pwrite64/truncate64/ftruncate64
  lose the EABI's padding word, arm_fadvise64_64 moves its advice, accept/send/recv are accept4/sendto/recvfrom),
  set_tls/get_tls/cacheflush, the thread pointer (`mrc p15, 0, rN, c13, c0, 3` reads `cpu_t.tp`), and the kernel's user
  helpers at 0xffff0f60-0xffff0fe0 (get_tls, cmpxchg, cmpxchg64, the barrier; the version word 5 at 0xffff0ffc).
- **The layer** is the i386 one (`linux/lx32_*.c`, `lx_common.c`) built with `LX32_ARM`: the same 4 GB window, start-up,
  files, sockets, timers, futex, threads and signals; what differs is in `#ifdef LX32_ARM` blocks: struct stat64 (104
  bytes, 64-bit fields 8-aligned), the four open flags ARM numbers differently, uname `armv7l`, /proc/cpuinfo, clone's
  TLS (the pointer itself), the ARM signal frames (rt_sigframe: siginfo, ucontext with sigcontext, the sigmask and the
  VFP block in uc_regspace; r0-r2 the handler's arguments, lr the restorer), and a restarted call gets r0 back.
- **glibc**: as for i386 (section 2a), ld.so is lifted with the program and links at run time; `LinkArm` places the
  set (the program at its own address, the package's libraries from 0x60000000, the armhf kit's in slots from
  0xe0000000). The armhf kit (`USERLAND_ARMHF`: libc6 2.41-12+deb13u5, libgcc-s1 and libstdc++6 14.2.0-19, SHA-256 as
  Debian's armhf index lists them, SHA-1 for snapshot.debian.org).

Tests:
- `tests/linux-arm32/a32probe.c`, built as Thumb-2 and as A32 (`build.sh`: clang + ld.lld, no C library), lifted and
  run: every line equal to the same source compiled for the Mac itself (`a32probe.expect`, -DHOST), exit 42, on the
  arm64 slice and on the x86_64 slice (under Rosetta). Its lines cover 64-bit arithmetic,
  shifts and rotates by register, clz/rev/rbit, division, saturation, bit fields, a switch, recursion, a function
  table, signed loads, unaligned words, a structure copy, atomics (32- and 64-bit), double and float arithmetic and
  conversions, NaN compares, the thread pointer three ways, and a signal handler through rt_sigaction, kill and
  rt_sigreturn with SA_RESTORER. The first run hung in the 64-bit atomic: `strexd` was lifted as a 32-bit strex (fixed,
  with arms for strexb and strexd).
- `la32.py --selftest`: 49 arms; 39 of them run single instructions lifted and compiled against the values the
  architecture defines (flags, shifts by 32 and 40, rrx, multiply-accumulate, saturation, GE/sel, ldm/stm, exclusives,
  VFP saturation, NaN, sign), each encoding first checked against capstone.
- glibc, measured without running it: `tests/linux-arm32/dyn` (the i386 dyn32 program with an ARM `_start`, linked
  against the kit's libc and libm) is placed by `LinkArm` with ld.so, libc and libm in their slots. Lifted in Python
  without compiling: ld.so 30,399 instructions, libm 41,284, libc 307,596 (99,888 blocks, 52 s, 320 MB); nothing real
  left unlifted (NEON in glibc's NEON-only variants, and data decoded as code, which no path reaches). Compiling and
  running it is `tests/linux-arm32/proof.sh <work> arm64 glibc` on a build Mac.

