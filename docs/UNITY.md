# Unity games on DAISY

A Windows Unity game is two things: the engine (UnityPlayer.dll, native C++) and the game's scripts. How the scripts
ship decides the route.

| backend | what ships | DAISY route |
|---|---|---|
| IL2CPP | `GameAssembly.dll` beside the exe (the scripts, already machine code) + `X_Data/il2cpp_data` | native: GameAssembly.dll is rewritten like any DLL. Nothing runs as IL, nothing is compiled while running. Works today (intake.py names it "Unity IL2CPP" and goes on). |
| Mono, MonoBleedingEdge (2017.1 and later) | `X_Data/Managed/*.dll` (IL) + `MonoBleedingEdge/EmbedRuntime/mono-2.0-bdwgc.dll` | ahead of time (this document): every method compiled to machine code before the app ships; the runtime has no JIT and no interpreter. |
| Mono, legacy (Unity 5 to 2018 with the old runtime) | `X_Data/Managed/*.dll` + `X_Data/Mono/mono.dll` (Mono 2.6, .NET 3.5 profile) | the MonoBleedingEdge runtime (unity-2021.3-mbe) with its 4.x class library under the game's scripts, full AOT, both Mac arches (section 7); a 32-bit engine: section 7 |

`MonoBleedingEdge`'s runtime JIT-compiles IL into machine code while the game runs. That is translation at run time,
which DAISY does not do: `--jit` / `W64_JIT` is gone (daisy64.py refuses it), and the Mono interpreter is ruled out
for the same reason. The route below compiles every method before the app ships and ships a runtime that cannot
make code.

## 1. Detection (`tools/unity.py detect`)

| field | read from | why there |
|---|---|---|
| Unity version + changeset | UnityPlayer.dll's version resource, key `Unity Version` (`2021.3.9f1_ad3870b89536`); else the serialized header of `X_Data/globalgamemanagers` (`mainData` before 5.x, `data.unity3d` when packed); else `FileVersion` (no build letter) | the resource names the exact engine build; the data header is what the editor wrote; both survive repacking |
| backend | `GameAssembly.dll` beside the exe or `X_Data/il2cpp_data` = IL2CPP; a Mono runtime beside it = Mono | an IL assembly *named* GameAssembly.dll inside Managed does not count (selftest arm; the corpus has one) |
| Mono flavour | `MonoBleedingEdge/EmbedRuntime/mono-2.0-bdwgc.dll` (or `-sgen`) = bleedingedge; `X_Data/Mono/mono.dll` or `Mono/EmbedRuntime/mono.dll` = legacy | |
| class library profile | `Managed/mscorlib.dll` assembly version: 4.0.0.0 = .NET 4.x, 2.0.0.0 = 3.5 | the runtime must match the game's own corlib |
| bits | PE machine of UnityPlayer.dll, else the exe | |
| fork branch | `unity-<major>.<minor>-mbe`, then `unity-<major>.<minor>`, `unity-<major>-mbe`, `unity-master` | checked against the remote by unity_aot.sh; the first that exists wins and is printed |

Measured on the corpus game (Unity 2021.3.9f1, 64-bit, MonoBleedingEdge, 126 assemblies, corlib 4.0.0.0): route
`aot`, arches x86_64 + arm64, branch tried first `unity-2021.3-mbe`.

## 2. The routes weighed

### (i) Full AOT with Unity's own Mono fork, runtime built for the Mac with its JIT compiled out — CHOSEN

Unity-Technologies/mono (MIT) is the exact runtime the game was tested on, and it carries Unity's own embedding
functions (`mono_unity_*`, 53 of the 286 the engine takes). It has a full-AOT mode (made for iOS, where writable
executable memory does not exist), gsharedvt for generic code over value types, and since 2020.2 an arm64 macOS
port (Unity's Apple silicon editor). Built with `--enable-minimal=jit` it has no code generator at all; with the
interpreter also left out it can run only what was compiled before the app shipped. A method that was not compiled
stops with its name ("Attempting to JIT compile method … while running in aot-only mode"); it is never run another way.

Two ways to place it were weighed:

| | (i-a) a Mac Mono dylib, the engine reaches it through a bridge — **chosen** | (i-b) keep a Windows build of the fork, emit Windows AOT images, rewrite both like any DLL |
|---|---|---|
| managed code on Apple silicon | native arm64 AOT code: the game's scripts at full speed | x86-64 AOT code, then lifted to arm64: every script method pays the lifter's cost |
| garbage collector | bdwgc on Darwin stops threads with Mach calls, scans native stacks | bdwgc on Windows stops threads with SuspendThread + GetThreadContext; w64 on arm64 has no GetThreadContext (k32.c: "not reachable from here yet") |
| null checks | Mono's own signal handler, chained (Unity already calls `mono_set_signal_chaining`) | vectored exceptions through w64's SEH emulation, through lifted code |
| tool chain | the fork's own macOS build + clang | a Windows-target cross build of the fork and a PE linker, then pe2mac over very large images |
| cost | the calling-convention seam (section 4): generated, static | none at the seam; everything else above |

(i-a) wins on Apple silicon outright and costs one generated seam, made at build time from metadata and headers.

### (ii) Mono's interpreter — RULED OUT

It runs IL by interpretation while the game plays. DAISY's rule is rewrite, never translate; it is left out of
the runtime build so it cannot be reached by accident (`--enable-minimal=...,interpreter`, `--disable-interpreter`
where the fork has it).

### (iii) IL to C++ the way IL2CPP does — NOT AVAILABLE

- Unity's il2cpp is proprietary, ships only inside the Unity editor under Unity's licence, and is not ours to run on
  someone else's game.
- Its output also only fits libil2cpp (the IL2CPP runtime), not the Mono embedding API UnityPlayer.dll of a Mono
  build calls (286 functions, many of them Unity-internal: liveness walks, mempool chunk walks, GC heap walks, object
  header offsets). A Mono-built UnityPlayer cannot drive an IL2CPP runtime.
- Open alternatives: .NET NativeAOT (ilc, MIT, what daisynet.py uses) compiles IL ahead of time, but onto .NET's
  own runtime and object layout, not Mono's: the engine would need all 286 Mono functions emulated over a foreign
  runtime and garbage collector. IL2C, CIL2CPP and similar projects are experiments without the class library
  coverage a Unity game needs. Cpp2IL goes the other direction. None is a route.

## 3. What the engine takes from the runtime (`tools/unity.py mono-names`)

UnityPlayer.dll does not import Mono: it opens `MonoBleedingEdge\EmbedRuntime\mono-2.0-bdwgc.dll` with LoadLibrary
and asks GetProcAddress for each function by name, so the list is the engine's own name strings (and, before 2017.2,
the player exe's imports from mono.dll). Unity 2021.3.9f1: **286 functions**, 53 of them `mono_unity_*`.
`mono-names` prints each one; the 28 that carry engine code addresses into the runtime (callbacks, the icall table,
the unitytls function table, `vprintf`) are tagged with what their adapter must do.

The census of the managed side (`tools/unity.py boundary <Managed> --engine UnityPlayer.dll`), same game, 0.4 s:

| | count |
|---|---|
| internal-call names the engine registers | 9,220 |
| …declared by the game's assemblies (`[MethodImpl(InternalCall)]`) | 8,444 |
| distinct argument shapes among those | 123 |
| shapes not decidable from metadata | 0 |
| P/Invokes, all assemblies | 1,338 (nearly all in the class libraries, picking the platform at run time) |
| P/Invokes passing a delegate (a native callback into managed code) | 16 |
| assemblies outside the class libraries that use Reflection.Emit | 0 |

## 4. The seam into DAISY

The managed code and the Mono runtime are Mac code (System V on x86-64, AAPCS on arm64). UnityPlayer.dll and the
game's plug-in DLLs are Windows code: rewritten x86-64 using the Windows x64 convention, or lifted code reached
through w64's dispatcher on arm64 (`w64/a64.h`). Every crossing goes through code made at build time; nothing is
made while the game runs.

**4.1 Loading the runtime (implemented).** `w64/loader.c`, `w64_module_()`, right after the stand-in check: the
names `mono-2.0-bdwgc.dll`, `mono-2.0-sgen.dll` and `mono.dll` answer as `mono_bridge.dll` when the build carries
the bridge (it checks for `mono_bridge.dll!mono_jit_init_version` in the w64nat table). The engine's
`LoadLibraryW(…\mono-2.0-bdwgc.dll)` then returns the bridge's native handle and every GetProcAddress goes to
`find_native("mono_bridge.dll", name)`. A build without the bridge is unchanged. The bridge needs its own name
because `find_native` turns `-` into `_` and the W64() macro needs an identifier (`mono_2.0_bdwgc` is not one).
daisy64.py must also leave the Windows runtime out of the rewrite: `--skip mono-2.0-bdwgc.dll,monoposixhelper.dll`.

**4.2 The bridge (`mono_bridge.c`, made by `tools/unity_gen.py`).** One `W64(mono_bridge, mono_x, ...)` per name
from 3, forwarding to the Mac runtime, which the bridge opens from `Contents/Frameworks` (global, so the images bind
to it) and looks up by name; a name the Mac runtime lacks (the Windows-only dynamic function tables) answers 0 and
says so once. No prototypes are needed: every one of these functions takes and returns integers and pointers only,
and in both conventions a callee ignores arguments it does not take, so each entry forwards eight 64-bit arguments
and returns 64 bits. A wrong belief about a function's arity cannot drop an argument, and a 32-bit argument passed
in a 64-bit register is read as 32 bits by the callee. `unity_gen.py check-headers <fork source> <UnityPlayer.dll>`
proves the premise on the build machine (no float, double, variadic or over-8-argument function among the names)
and prints the fork's prototypes for the positions written from memory. What is written per function:
- path arguments (`PATHS`, `MULTIPATH`): DAISY's `C:\daisy\...` paths become Mac paths (w64's own `w64_hpath`);
- callbacks the runtime calls before returning (`SYNC`: foreach walks, stack walks): the engine's pointer goes into a
  thread-local for the call and a Mac stand-in forwards the arguments to it, unchanged, with the Windows convention;
- callbacks the runtime keeps (`KEEP`: log handler, profiler, liveness): a fixed pool of 32 Mac stand-ins, one per
  engine pointer; the engine's thread block is attached first on threads the runtime made;
- `mono_jit_init_version`: `mono_jit_set_aot_mode(MONO_AOT_MODE_FULL)` (full AOT only: the runtime has no interpreter and no JIT) first, then init, then the bridge's own dl
  fallback (4.4); `mono_add_internal_call`: binds into the thunk table (4.3); `mono_dl_fallback_register` and
  `mono_set_find_plugin_callback`: not forwarded (the bridge's fallback does their work); `mono_unity_set_vprintf_func`:
  formats with the Mac `va_list`, hands the engine `"%s"` and a Windows `va_list` of the finished text;
  `mono_unity_install_unitytls_interface`: the runtime gets a table of Mac stand-ins (`TLS_C` in unity_gen.py; its
  layout is the prefix `Mono.UnityTls/UnityTls.cs` reads: the invalid handle, the default protocol range, 31
  functions). Each calls the engine's function with the Windows convention: the 16-byte error state comes back by
  hidden pointer, the 24-byte read/write callbacks structure goes by address. The provider's callbacks (its
  `[MonoPInvokeCallback]` methods, Mac code) reach the engine as fixed Windows-convention stand-ins whose user data is
  a record of the Mac function and the provider's own user data: one record per TLS context (freed with it) for
  read, write, certificate, trace and verify, a stack record for the two chain checks. The engine judges server
  certificates with crypt32 (`CertGetCertificateChain`, `CertVerifyCertificateChainPolicy`, the ROOT store), which
  `w64/cert.c` answers from the Mac's Security framework.
On x86-64 W64() makes each entry `ms_abi`; on arm64 tools/a64thunks.py makes their dispatcher entries (selftest: 286
of 286), and engine calls go through `a64_call64`.

**4.3 Internal calls (the engine's functions the scripts call).** The engine registers ~9,200 of them with
`mono_add_internal_call(name, pointer)`. The bridge's adapter looks the name up in a table generated from the
census: a thunk per declared internal call, for its shape (123 shapes in 2021.3), and binds the engine's pointer
into that thunk's slot before registering the thunk with the runtime. A registered name with no declaration (776
here: modules this game does not ship) gets a thunk that stops with the name if it is ever reached. The general
callback slots on arm64 (`a64_cbm`, `A64_CBN` = 4,096) are too few for 8,444 internal calls, hence per-name thunks.
Value types by value: the shape carries the size and the per-8-byte class, which is what the System V side needs;
the Windows side passes anything not 1, 2, 4 or 8 bytes by address.

**4.4 P/Invokes into the game's DLLs.** The runtime first tries the Mac's own dlopen: the class libraries' Mac paths
(libc, CoreFoundation, libSystem) resolve to the real Mac libraries, System V both sides, no thunk. A Windows DLL
name fails there and reaches the dl fallback; the bridge registers its own fallback in place of the engine's: load =
`w64_module(name)`, symbol = the generated thunk for (dll, entry point, shape) with its slot bound to
`w64_proc(handle, symbol)`. `__Internal` and `UnityPlayer` names resolve to the engine's exports the same way. A
P/Invoke with an undecidable shape is refused by name at that moment. After each call the Windows function's last error (the thread block's
LastError) is copied into errno, where the runtime's wrapper reads it for `SetLastError` P/Invokes: the game's Windows
class library compares `Marshal.GetLastWin32Error()` with Win32 codes (its FileSystem.Windows reaches kernel32 this
way: File.Exists, Directory, FileStream). Those calls never reach Mono's own `mono/native` (System.Native), which a
Windows class library does not call at all.

**4.5 Delegates handed to native code** (16 here). Full AOT already requires `[MonoPInvokeCallback]` and compiles
the native-to-managed wrapper; that wrapper is System V. The P/Invoke thunk for a `@` argument replaces the
pointer with a fixed slot of a Windows-convention entry for that delegate shape (a static pool per shape, sized at
build time, never code made at run time; on arm64 a registered a64 thunk, because lifted code can only call native
addresses that have one).

Function pointers the scripts take through `Marshal` are converted by the runtime itself (patch 09): in
`GetFunctionPointerForDelegate` it hands the bridge the delegate type's name and its wrapper, and the bridge answers
with an entry of that type's Windows-convention pool; in `GetDelegateForFunctionPointer` it hands over the Windows
function and gets an entry of a Mac pool that calls it with the Windows convention (an entry the scripts made
themselves goes back to its wrapper). The pools are per shape, for the scripts' own delegate types, and only when a
script calls those methods (the census: `marshal_function_pointer_users`; in the corpus game Unity.Burst and
UnityEngine.AudioModule do). A framework delegate type is left alone: its pointers go to Mac libraries.

Wrappers exist only for methods the compiler saw: `[MonoPInvokeCallback]` methods, and (patch 10) static methods an
image turns into a delegate with `ldftn` + `newobj`, which a program written for a runtime with a JIT never marked:
only when the delegate type reaches native code from that image (a P/Invoke parameter, `[UnmanagedFunctionPointer]`,
or the image calls `GetFunctionPointerForDelegate`) and only when every value in the signature crosses without
conversion (primitives, pointers, enums, blittable structs, a by-value bool). The rest (strings, SafeHandle, arrays,
objects; SafeHandle crashed the marshaller on mscorlib) is named under `print-skipped` and fails at the call. A delegate over an instance method (a lambda that captures, or one the C# compiler places on its `<>c`
singleton) needs a wrapper per target object, which only a code generator can make: it fails at the call by name.

**4.6 Where the AOT images are found.** Each image ships beside its assembly as `<Assembly>.dll.dylib` (one
universal file, x86_64 + arm64) in the app's copy of `X_Data/Managed`: the runtime opens `<image path>.dylib`
for every assembly it loads, and Unity passes the real paths of Managed (`mono_set_assemblies_path_null_separated`,
`mono_assembly_load_from_full`). The runtime dylib goes in `Contents/Frameworks` and the app links it by
`@rpath`. An assembly with no image stops the game at load with its name (aot-only mode refuses it); there is
no fallback.

**4.7 Paths.** The engine sees DAISY's Windows paths (`C:\daisy\…` = the game's folder, `C:\<path>` = the Mac's
`/path`) and hands them to the runtime and to the scripts (`Application.dataPath`). The Mac runtime's file layer
needs the same translation .NET programs get from `w64/netpath.c` (`w64_netpath`, which also undoes a Windows path
glued to the Mac's current folder by `Path.GetFullPath`). One patch to the fork: every path entry of its Unix file
layer (`mono/metadata/w32file-unix.c`, the `_wapi_open/_wapi_stat/_wapi_access/...` wrappers, the same place
Mono's old IOMAP hooked) passes the path through `w64_netpath` first. The bridge translates the path arguments of
the embedding calls itself (`mono_set_dirs`, `mono_domain_assembly_open`, `mono_assembly_open`,
`mono_image_open_from_data_with_name`, `mono_unity_set_data_dir`, `mono_config_parse`).

**4.8 Faults and threads.** w64 installs its fault handler at start; the runtime installs its own later with
chaining on (`mono_set_signal_chaining`, which Unity calls), so a fault in AOT code becomes a
NullReferenceException and any other fault reaches w64's exception dispatch as before. Engine threads are pthreads
under w64's CreateThread and attach with `mono_thread_attach`. On x86-64 their stacks are the native stacks and the
collector scans them as usual. **On arm64 it does not see the engine's registers or stack:** lifted code keeps its
registers in a heap `cpu_t` and its stack in a separate 64 MB mapping (`w64/a64glue.c`, `a64_cpu`). The bridge
must push, per attached thread, the live part of that stack (`rsp` to its top) and the `cpu_t` registers as roots
(bdwgc's push-other-roots hook), through an accessor a64glue does not have yet.

**4.9 Exceptions thrown by internal calls.** `mono_raise_exception` from inside an engine function unwinds to the
managed handler by the runtime's own frame records, dropping the engine's frames between. On x86-64 that is the
same stack and behaves as on Windows. On arm64 the dropped frames are lifted frames on the guest stack; the first
oracle (section 6) must include an internal call that throws.

## 5. What full AOT cannot run, named

- **Reflection.Emit / DynamicMethod**: there is no code generator. None of the game's own assemblies use it in the
  corpus game (only System.Core and System.ComponentModel.Composition reference it, on paths a game reaches only if it
  asks). A game whose own code needs it is refused by name from the census, never run through an interpreter.
- **Generic code over value types the compiler never saw** (`MakeGenericType` at run time): gsharedvt compiles one
  shared body for those; what it cannot cover is printed by `print-skipped` into `skipped.txt`, which is the work list.
- **System.Linq.Expressions `Compile()`**: on a runtime without a code generator the class library walks the
  expression tree itself (its own interpreter of a data structure, like a game's script VM). Counted, reported.

## 6. Proving it

The oracle is the corpus game, run once on the candidate, with arms that must fail on the wrong build:
- the runtime dylib has no code generator (`check_nojit` in unity_aot.sh: no `mono_arch_output_basic_block`) and
  has the AOT loader;
- no writable+executable mapping in the running game (`vmmap <pid>` shows no `rwx`), and the process has no JIT
  entitlement;
- an assembly with its image removed stops with its name (the negative arm: proves images are what runs);
- the first scene draws (frame dump), an internal call that throws reaches its managed `catch`, a P/Invoke into a
  plug-in DLL returns, and a delegate callback from a plug-in arrives.

## 7. The other two runtimes: legacy Mono and 32-bit engines

- **Legacy Mono on MonoBleedingEdge.** A legacy game's engine is given the MBE runtime
  (`unity-2021.3-mbe`, the fork the Jenga route already builds for both arches) instead of Mono 2.6, so it runs on
  Apple silicon natively and on Intel from one build. What that takes:
  - the engine's runtime functions: a 5.6 engine resolves 215, MBE exports 206 of them under the same name; the bridge
    (`unity_gen.py` LEGACY, used when `detect` says runtime "mbe") answers the 9 it lacks (the 2.6 loader's last
    error, `mono_set_commandline_arguments` -> `mono_runtime_set_main_args`, the 2.6 liveness begin/end/world-stop over
    MBE's liveness API with a Mac realloc, the Windows SEH entry points) and adapts the exported ones whose arguments
    changed (array lengths 32 -> 64 bits, a MonoError argument added, `mono_domain_try_unload`'s callback), and asks
    MBE for its own runtime version (v4.0.30319) where the engine asks for v2.0.50727;
  - the class library: the fork's own 4.x `unityjit-win32` profile (the one Unity's Windows players ship), built once by
    `unity_aot.sh` (mcs bootstrapped with Mono's published monolite for this corlib version), and the closure the
    game's assemblies reach copied over its 2.0 framework copies (`unity.py legacy-bcl`; framework = the ECMA,
    Microsoft and Mono public keys); the runtime remaps the scripts' 2.0/3.5 references to 4.0. The 4.5
    `machine.config` goes beside the game's 2.0 one;
  - the layouts the engine reads directly: MonoObject, MonoString (length at 16, chars at 20), MonoArray (bounds,
    32-bit length, data at 32), MonoMethod (flags, iflags first) and MonoReflectionType (type at 16) are the same in
    both forks.
  The Mono 2.6 build below stays for reference; nothing routes to it.
- **Legacy Mono** (Unity 5.0 to 2018.4 games on the old runtime: `X_Data/Mono/mono.dll`, mscorlib 2.0, the 3.5
  profile). Its fork is Mono 2.6 (`unity-5.x`, `unity-2017.x`, `unity-2018.x` branches; `unity.py` picks
  `unity-<major>.<minor>`, then `-staging`, then the last of that line). That Mono has a JIT-free full-AOT mode on
  x86-64: `--enable-minimal=jit` is `DISABLE_JIT` (full AOT only) and no interpreter is built unless asked
  (`--with-interp`). `unity_aot.sh` builds it with Unity's own macOS options (`--with-glib=embedded`, Boehm from the
  tree, `_XOPEN_SOURCE`, no shared handles) plus the warnings clang 16 turned into errors, and compiles every image
  `--aot=full` (no gsharedvt and no print-skipped in that Mono: what it leaves out it says in each log). The runtime
  is `libmono.0.dylib`; the bridge opens it and, as that Mono has no aot modes, calls `mono_jit_set_aot_only(TRUE)`.
  Its file layer is `mono/io-layer`, so the Windows-path conversion is its own patch
  (`tools/unity_patches_legacy/01`, checked to apply on unity-5.0, 5.6, 2017.4 and 2018.4).
  **Intel Macs only**: Mono 2.6 has no arm64 code generator, and it builds only on an Intel Mac (it has no offsets tool
  for a cross compiler). Its configure output is made on a Mac with autotools (`tools/unity_autogen.sh <branch>
  --legacy`, seconds, nothing compiled) and shipped as `tools/unity_autogen/<branch>.tgz` + `.commit`, so the Intel
  build Mac needs no autotools; legacy patch 00 renames `AM_CONFIG_HEADER`, which automake 1.13 and later refuse.
  Moving such a game onto MonoBleedingEdge's runtime stays the way to arm64.
- **32-bit engines** (a 32-bit `UnityPlayer.dll` and `mono-2.0-bdwgc.dll`). The engine keeps runtime pointers in
  32-bit fields and reads managed objects with the 32-bit layout (8-byte header, array data at 16), so no 64-bit
  runtime can sit under it, whatever the bridge does. Instead the same fork is built as a 32-bit Windows runtime
  (mingw: `--host=i686-w64-mingw32`, JIT and interpreter compiled out, libgcc linked in) and every image as a 32-bit
  Windows DLL (`<assembly>.dll.dll`, the name Mono looks for on Windows; every symbol exported, as it finds its tables
  by GetProcAddress), compiled by a cross compiler built here with the fork's offsets tool (patch 14 teaches it the
  `i686-w64-mingw32` target and keeps its offsets for a Boehm runtime, which it otherwise dropped; the mingw headers
  are found from `i686-w64-mingw32-gcc`'s own search list). Toolchain: llvm-mingw (clang, lld, UCRT; the 32-bit layer
  has the UCRT) or mingw-w64, found through `DAISY_MINGW_BIN`, else on PATH, else DAISY's pinned llvm-mingw
  (`tools/mingw_kit.py`: release 20261202, 119 MB, size and SHA-256 checked, unpacked once into
  `~/Library/Caches/DAISY/mingw` or `DAISY_MINGW_CACHE`, fetched only when a 32-bit Unity game is converted); Xcode's libclang (the fork carries the Python
  bindings). Patch 15 gives the fork's configure an `i*86-*-mingw*` cross target (it set `TARGET_WIN32` only on a
  Windows host, and an unknown target silently kept the host's arch); the configure output it changes is tied to
  the patches by `tools/unity_autogen/<branch>.inputs`, so output made without it is refused, not used.
  A 32-bit **legacy** engine (Unity 5 to 2018) takes the same route with the 4.x class library; it loads
  `X_Data/Mono/mono.dll`, which becomes DAISY's shim (`tools/unity_legacy32.py`): a jump per function to
  `mono-2.0-bdwgc.dll` beside it, and C for the legacy functions MBE changed or lacks (the 64-bit bridge's LEGACY
  table, at 32 bits; array lengths need no adapting there). The runtime, the images and
  the engine are then rewritten together by DAISY's 32-bit route (`tools/build.py`): one pointer width, one calling
  convention, no bridge, no thunks; the engine loads the runtime as on Windows. What the 32-bit layer had to learn:
  Boehm on Windows stops each thread with SuspendThread and reads it with GetThreadContext, which only counted and
  answered zeros; with a Mono runtime loaded they now stop the thread by a handshake like Mono's own safepoints
  (`runtime/tstate.h`, design in `runtime/k32_core.c`): a thread inside a DAISY native is left running (it may hold
  malloc's lock) and parks on its way back to program code; a thread in program code is stopped where it is on x86-64
  (its registers are the real ones) and at its next safepoint on arm64, where lifted code stores every register first
  (each loop back-edge and every dispatch, `pe2mac/lift_a64.py` safepoints), so GetThreadContext answers exact
  registers on both. A thread that has ended answers ERROR_ACCESS_DENIED (it keeps its own port right until then).
  `clang -DTSTATE_SELFTEST -x c runtime/tstate.h` runs the handshake on real threads. Both
  Mac arches. A 32-bit game on the legacy runtime is refused by name: Mono 2.6 cannot cross-compile to 32-bit x86 from
  a 64-bit Mac.
- **In the converter** (`app/convert.sh`): a legacy-runtime game is compiled by unity_aot.sh (on MBE, with the 4.x
  library) and built by daisy64 `--unity-aot` on either Mac arch; a 32-bit game's runtime and images are compiled
  by unity_aot.sh, copied over the game's own runtime and beside its assemblies, and named to build.py after `--auto`
  (Mono makes the images' names while it runs, so no scan finds them). A Unity Mono game no route compiles is refused
  by name: its Windows Mono would JIT.
- **Unity 2017.1-2020.1 MonoBleedingEdge on arm64**: the fork has no arm64 macOS port before 2020.2. Intel works; arm64
  waits for a back-port of the port.

## 8. Commands (build machine: an Intel Mac)

```
tools/unity_autogen.sh <branch> [--legacy]       # on a Mac with autoconf/automake/libtool, once per branch
python3 tools/unity.py --selftest
python3 tools/unity.py detect "<game folder>"
python3 tools/unity.py mono-names "<game folder>/UnityPlayer.dll"
python3 tools/unity.py boundary "<game folder>/<X>_Data/Managed" --engine "<game folder>/UnityPlayer.dll" --json > boundary.json
tools/unity_aot.sh "<game folder>" ~/unity-mono-cache <out> --dry-run      # the whole plan, nothing run
tools/unity_aot.sh "<game folder>" ~/unity-mono-cache <out> --arch x86_64  # first: the native half
tools/unity_aot.sh "<game folder>" ~/unity-mono-cache <out>                # then universal (arm64 = cross)
python3 tools/unity_gen.py --selftest "<game folder>/UnityPlayer.dll"
python3 tools/unity_gen.py check-headers ~/unity-mono-cache/src/<branch> "<game folder>/UnityPlayer.dll"
python3 tools/daisy64.py "<game folder>" "<X>.exe" "<Name>" --arch x86_64 --unity-aot <out>
```

unity_aot.sh output: `<out>/runtime/` (the runtime and MonoPosixHelper, universal, `@rpath` ids),
`<out>/managed/` (the assemblies and their `.dll.dylib` images), `<out>/manifest.txt` (branch, commit, flags,
sha256 of every image), `<out>/skipped.txt` (the methods not compiled), `<out>/logs/`.

