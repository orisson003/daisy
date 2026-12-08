# Daisy 64-bit iPadOS Probe (`DaisyProbe64`)

`DaisyProbe64` is a Milestone 1 probe for extending DAISY’s iOS/iPadOS port to **64-bit Windows (`PE32+` / `w64`)** programs via `pe2mac/lift_a64.py` and `w64/a64glue.c`.

It supports **both physical iPad (`iphoneos`) and iPad Simulator (`iphonesimulator`)**:

1. **64-bit Virtual Address Survey:** Probes `vm_allocate(VM_FLAGS_FIXED)` and `mmap` from `5 GiB (0x140000000)` up to `1024 GiB (0x10000000000)` to report which fixed 64-bit image bases are available on the target device.
2. **Lifted 64-bit PE32+ Execution & Native Thunks:** Maps the self-authored 2 KB `data/probe64.exe` at `0x140000000`, binds its `kernel32.dll!ProbeAdd64` import through `w64/loader.c`, executes its lifted Arm64 blocks via `a64_call64(5, 7)` and static callback slot `a64_cb()`, and verifies the exact 64-bit result (`0x100000088`).
3. **Signal PC-Redirect Probe (Button):** Tests whether rewriting `uc->uc_mcontext->__ss.__pc` in a `SIGSEGV`/`SIGBUS` handler works cleanly on physical iPadOS hardware (used by `w64/a64glue.c` for SEH access violations). *Launch detached from the Home Screen when tapping the button so Xcode’s LLDB does not pause on `EXC_BAD_ACCESS`.*

## Build & Run

1. Open `tests/ipados64/DaisyProbe64.xcodeproj` in Xcode.
2. Choose **iPad Simulator** for quick iteration, or pick your Development Team + paired physical **iPad** for true iPadOS kernel/VA measurements.
3. Press **⌘R**.

Headless build checks (no signing required):

```sh
# Physical iPad SDK
xcodebuild -project tests/ipados64/DaisyProbe64.xcodeproj -scheme DaisyProbe64 \
  -sdk iphoneos CODE_SIGNING_ALLOWED=NO build

# iPad Simulator SDK
xcodebuild -project tests/ipados64/DaisyProbe64.xcodeproj -scheme DaisyProbe64 \
  -sdk iphonesimulator CODE_SIGNING_ALLOWED=NO build
```

To regenerate `data/probe64.exe`, its Arm64 lift, and its thunks:

```sh
python3 tests/ipados64/make_fixture.py
```
