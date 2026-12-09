# 64-bit Intel Mac programs on Apple silicon (m64)

An x86_64-only Mac app is rewritten ahead of time into a native arm64 program: no Rosetta, nothing translated while it
runs. `app/convert.sh` takes this route for an `.app` whose main program has x86_64 code and no arm64 code, on an Apple
silicon Mac (an app with arm64 code already runs natively; on an Intel Mac an x86_64 app runs as it is).

```
tools/build_m64.py <x86_64 program> <out>     -> <out>/program (arm64) + <out>/program.img
tests/mac64/run.sh [work dir]                 the end-to-end test (an Apple silicon Mac, Xcode, Python's capstone)
python3 pe2mac/macho64.py <program>           what the front end reads from a program
```

## 1. How it works

- **Front end** (`pe2mac/macho64.py`): a thin x86_64 file or that slice of a universal one. Segments laid out from the
  image's base; classic dyld opcodes (rebases, binds, lazy binds) or chained fixups (macOS 12 and later: rebases
  resolved, binds recorded); LC_MAIN; static initializers; thread-local variables; the Objective-C sections; the libraries
  it links. The program is position-independent (MH_PIE), so it is moved to `0x500000000000`: the arm64 executable
  is itself position-independent and dyld puts it just above the 4 GB page zero, which is where an x86-64 program
  lives (0x100000000). Every pointer in its data is in its rebase information, and its code reaches its data
  RIP-relative, so the move is exact.
- **Code**: found from LC_MAIN, LC_FUNCTION_STARTS (a sweep from each start to the next), the symbol table, the
  initializers, every Objective-C method implementation and every data pointer into code; lifted to C by
  `pe2mac/lift_a64.py` (the same 64-bit lifter Windows programs use) and compiled for arm64.
- **Runtime** (`runtime/m64`): the image is mapped at its address, readable and writable, never executable. Imports
  are bound with `dlsym` (x86-64-only variants such as `stat$INODE64` fall back to the plain name).
  - **The program calling the Mac**: by the callee's type. C functions use the SDK prototype, written at build time
    as type encodings (`tools/m64sigs.py`, clang's AST of `__auto_type v = &name`). Messages use the method's own
    encoding, asked of the runtime per class and selector. These go through libffi to Apple's arm64 rules.
  - **Variadic calls**: printf's, NSString's `%@` and scanf's arguments come from their format. A program-built
    `va_list` is rebuilt as Apple's. Nil-terminated object lists are read up to the nil.
  - **The Mac calling the program**:
    - methods of the program's classes go through typed entries (libffi closures for their encodings);
    - callbacks go through a fixed pool of entries; this is exact for scalar arguments because both conventions
      number integer and floating-point arguments separately;
    - a jump straight to a program address faults (not executable), and the fault handler makes it the same entry.
  - **Objective-C**: classes are read by the Mac's runtime from the program's own metadata (`objc_readClassPair`),
    after their method lists' implementations become typed entries and selectors are registered. Categories go
    through `class_replaceMethod`, protocols are registered by name, and +load runs last.
  - **The rest**:
    - `setjmp`/`longjmp` work on the program's registers;
    - `__thread` variables get a per-thread copy of the image's template;
    - `%gs` is the thread's TSD, which on arm64 is `tpidrro_el0`.

## 3. Exceptions and signals

- **Exceptions**: every call the program makes to the Mac is guarded (`runtime/m64/m64exc.mm`); an exception from it
  (the Mac's, or the program's own `@throw`/`throw`, which go through the Mac's `objc_exception_throw`/`__cxa_throw`) is
  kept and the program's frames are unwound by phase 2 from the call site, with one rule per call site made at build
  time from the program's compact unwind and DWARF CFI (`pe2mac/macho64.py unwind_rules`: CFA, saved rbx rbp r12-r15)
  and each function's LSDA. Objective-C clauses match by class (and superclass), `id` and `...` catch anything, C++
  clauses match the thrown type by name (exactly: a base-class clause is not matched yet). A cleanup (`@finally`, a
  destructor) runs and its `_Unwind_Resume` continues the unwind. No handler below a level's top: the exception goes on
  to the Mac's caller (a block Foundation runs, a method the Mac called) and on into the next program frames above.
- **Signals**: the program's handlers (`signal`, `sigaction`) run on the thread at its next dispatch or loop back-edge
  (lifted loops poll), with an x86-64 siginfo and ucontext on the program's stack; registers the handler changes in
  the mcontext are taken. A fault in the program's code goes to its SIGSEGV/SIGBUS handler, if it has one. A blocking
  call with SA_RESTART restarts before the handler runs (on an Intel Mac the handler runs during the call).

## 4. The app's own libraries, plug-ins and helpers

- `tools/build_m64.py` follows the program's load commands (`@rpath` with every `LC_RPATH` on the chain,
  `@executable_path`, `@loader_path`, absolute paths outside the system): every x86-64 library it finds is lifted
  with the program as an image of its own, at its own span (the program at 0x500000000000, each next one on a 16 MB
  boundary after the last). `--with <file>` adds a library or bundle the program only loads while it runs;
  `app/convert.sh` passes every x86-64 bundle and library in the app that way.
- Binds between the program's own images are written at build time from the images' export tries (two-level
  namespace: the library ordinal names the image; flat and weak lookups search them all); only the Mac's symbols are
  bound when it starts. Each image is initialized after the ones it links: Objective-C (a class may subclass one of
  another image), then its initializers. Thread-local variables are per image.
- `dlopen` of one of them (by its path, its `@rpath` name, or its file name) maps, binds and initializes it and the
  images it links, and answers a handle `dlsym` looks up in the image's exports; `dlsym(RTLD_DEFAULT)` looks in the
  program's loaded images first. `-[NSBundle load]`, `loadAndReturnError:`, `isLoaded`, `principalClass` and
  `classNamed:` answer for a bundle whose executable is one of them. Any other path goes to the Mac.
- Other programs in the app (a helper in `Contents/MacOS`, an XPC service, a login item) are rewritten one by one,
  each with its image in the `Resources` beside it (`<name>.m64.img`).

## 5. C++ programs

- The program's own code holds libc++'s templates expanded with x86-64's layouts. Apple's arm64 libc++ lays a
  std::string out differently (its "alternate" layout) and compares type_info differently, so the program's libc++
  imports are bound to `libdaisycxx.dylib`: LLVM's libc++ (pinned source, Apache 2.0 with LLVM's exception) built for
  arm64 by `tools/cxx_kit.py` with the classic string layout and address comparison of type_info, Apple's libc++abi
  under it (re-exported). It goes beside the program (`Contents/Frameworks` in an app). Measured: a std::string made
  through it has x86-64's bytes ("abc": first byte 6; a long one: capacity with bit 0 set).
- Its inline namespace is `std::__d`; the program's `std::__1` names are renamed to it when bound. libc++'s template
  instantiations are weak definitions that dyld merges across images by name: under `std::__1` the Mac's own libc++
  (which the system frameworks load) took them over.
- A function that returns a class in memory (std::to_string's std::string) takes the result's address in rdi on
  x86-64 and in x8 on arm64; the kit lists those functions from its own debug information, and such calls are made
  with the address moved (`m64_call_generic_sret`).
- Exceptions: a C++ catch matches the thrown type or any public base (the Itanium type_info chain), by name.

## 6. Batch 5

- **C++, the library calling the program**: the kit reads its own DWARF and vtables (`tools/cxx_kit.py analyze`)
  for the virtual functions of its classes that return a class through memory or carry a `long double`
  (`libdaisycxx.vslots`); `build_m64` finds the program's classes deriving from one (their type_info, a library base
  at offset 0, their vtable) and the loader puts a typed entry in each overriding slot ("!" in an encoding: a class
  returned through memory, built in the caller's buffer). `error_category::message` reached from
  `system_error::what` is the test.
- **long double**: the kit's functions with one (an argument, the result, a pointer) are called typed
  (`libdaisycxx.ldsigs`): 80 bits from the program's stack or memory to a double and back, the result in st0.
- **typeid names**: the kit's type_info name strings say `std::__1` (rewritten in place after the link, same length);
  its symbols keep `std::__d`.
- **operator new**: a program that replaces it gets this executable's own `operator new`/`delete`
  (`runtime/m64/m64new.cpp`), forwarding to the program's: the library's allocations go through them as on an Intel
  Mac. What the Mac's libraries allocate before the program is ready comes from a zone of its own and goes back there.
- **AVX, AVX2, FMA, BMI1, BMI2** are offered by cpuid when every image lifted every VEX instruction it holds (as the
  64-bit Windows route does); `sysctlbyname("hw.optional.*")` and compiler-rt's `__cpu_model` answer the same.
- **Metal and OpenGL**: through the same typed calls and messages as any framework (MTLSize and kin by value, blocks
  with signatures, the program's memory shared with the GPU through `contents`); a precompiled `.metallib` is AIR,
  which Apple silicon's Metal compiles as it does for any app. `mt1` (compute) and `gl1` (an offscreen framebuffer)
  are the tests.

## 7. Programs with a JIT

DAISY rewrites a program before it runs and translates nothing while it runs, so x86-64 code a program generates
while running cannot be run as it is. What is done instead:

1. **Executable memory is refused** (mmap or mprotect with PROT_EXEC, MAP_JIT: EACCES), exactly as a Mac with the
   hardened runtime refuses an app without the JIT entitlement. JITs check that and take their own fallback -
   V8's jitless mode, LuaJIT's and Mono's interpreters, an emulator's interpreter core - which is the program's own
   code, lifted like the rest. `jt1` is the test.
2. **A JIT with no fallback** that jumps into memory it asked to make executable stops by name ("code it generated
   while running"), never running x86-64 bytes as arm64.
3. **Apps on a language runtime (batch 6)**: the runtimes whose programs are not x86-64 code at all are replaced by
   the arm64 build of the same version (`tools/rt_swap.py`, `tools/m64_rtapp.sh`, used by `app/convert.sh`); the app's
   own scripts, bytecode and assemblies stay, and the JIT is the runtime's own arm64 one:
   - **Electron** (`Electron Framework.framework`, its version from its Info.plist): Electron for arm64; the frameworks
     whole, the main program and each helper's program (by variant: GPU, Renderer, Plugin) replaced, the helpers'
     names and Info.plists and the app's `Resources` (app.asar, app.asar.unpacked) kept;
   - **a bundled Java runtime** (a folder with `lib/libjli.dylib` and a `release` file): Eclipse Temurin of the same
     version, or the newest of the same feature release when that exact one has no arm64 build (said);
   - **self-contained .NET** (`libcoreclr.dylib` + `libhostfxr.dylib`, the version from the app's deps.json):
     Microsoft's osx-arm64 runtime pack from NuGet, each file the app carries replaced by its arm64 one;
   - **a Node helper** (an x86-64 `node` the app carries, its version from the binary): Node.js for arm64.
   Every download is checked against its publisher's checksum (SHASUMS256.txt, Adoptium's API, NuGet's package hash)
   and listed in the cache's ledger.json; the tests' archives are pinned in rt_swap.py too.
   What x86-64 code is left is rewritten: a library the runtime loads (a `.node` module, a JNI library) with
   `build_m64.py --library` - an arm64 library of the same name whose exports are entry points into the lifted code,
   its runtime started by a constructor, its images beside it, each library at its own region so several can share a
   host, faults that are not its own passed to the host's handler (V8's, HotSpot's) - and a launcher (jpackage's, a
   .NET apphost) as a program. `tests/mac64/rt_test.sh` converts an Intel Electron app with an N-API module and an
   Intel jpackage-shaped Java app with a JNI library and compares each with its native build.
   - **Mono in a Xamarin.Mac app**: Mono 6.12's arm64 build (the only Mono with one; the app's mscorlib must carry
     6.12's corlib version, else it stops by name), from Mono's universal package, pinned in rt_swap.py from a
     measured download (Mono publishes no checksum). A `libmonosgen-2.0.dylib` in the MonoBundle is replaced, and the
     rewritten launcher loads it before it binds; a Mono linked into the launcher is given up for it the same way:
     `build_m64 --redirect mono_` puts a jump through a bind at the entry of each of the launcher's own mono_*
     functions, so the launcher's code reaches the arm64 Mono. Either way Mono's own arm64 JIT compiles the app's IL
     (no interpreter), and `--export-stubs` offers the launcher's own exports (the xamarin_* functions Mono reaches
     with `DllImport("__Internal")`) by name.
   - **Node with the app packed inside** (pkg, nexe): when its JavaScript is there as source (nexe always; pkg with
     `--no-bytecode` or source assets), Node for arm64 of the same version runs it through a loader that does what
     pkg's or nexe's own Node does when it starts (pkg: the prelude called with the payload; nexe: `process.__nexe`
     and the bundle), and the program becomes a small arm64 launcher. Only when pkg packed V8 bytecode alone, which
     only the x86-64 V8 that made it accepts, is the binary rewritten as a program, started with
     `NODE_OPTIONS=--jitless`. `RT_PKG=1 tests/mac64/rt_test.sh` runs both.
   Python in an app (py2app, PyInstaller) has no JIT and is lifted with the app as its library.

## 7b. Testing a whole app (M64_TEST)

`runtime/m64/m64test.m` drives a rewritten app from inside its own process, through its NSApplication (no
Accessibility permission, nothing outside the app touched), as W64_TEST_KEYS and DAISY_X11_TEST do for the other
routes: `M64_TEST="<ms>:<step>|<step>|..."` with steps to click a button by title in any window (an alert's
included), choose a menu item by title, type, click, wait for a window by title, list the windows, read the app
delegate's value at a key path, open a file as the Finder would, save a window's picture, and quit. Each step prints
`m64: test ...`. `tests/mac64/transmission.sh` uses it on a real Intel-only app, Transmission 3.00 (pinned disk
image), converted through DAISY's own convert.sh: the first-launch alert, the main window, a .torrent made from a local
file (`tests/mac64/mktorrent.py`) listed by name and size, Preferences, and a clean quit.

## 8. Known limits
- Struct arguments to untyped callbacks (function pointers stored in structures and called by the Mac) are not
  converted.
