# Daisy iPadOS probe

`DaisyProbe` is a developer-signed iPad app for testing the 32-bit Windows runtime. It runs a translated arithmetic function, checks the guest address space and its guard regions, and loads a small Windows executable that reads its initialized data and calls two Kernel32 functions. The executable is a self-authored test fixture.

## Build and run

1. Open `tests/ipados/DaisyProbe.xcodeproj` on a Mac with Xcode and the iOS SDK.
2. In **Signing & Capabilities**, choose your development team. If Xcode requests a unique bundle identifier, edit it there.
3. Select a paired iPad with Developer Mode enabled and press **⌘R**. The app shows `Translated function: PASS (22)` and `Windows loader: PASS` when the probes succeed. The address-space search may report unsuccessful candidate addresses before selecting a usable range.

The project also builds without signing for inspection:

```sh
xcodebuild -project tests/ipados/DaisyProbe.xcodeproj -scheme DaisyProbe \
  -destination 'generic/platform=iOS' CODE_SIGNING_ALLOWED=NO build
```

The checked-in fixture and its generated translation let a fresh checkout build directly in Xcode. The Windows source is [loader-guest/entry.c](loader-guest/entry.c). To regenerate its arm64 translation from the bundled PE with the repository's translator, run the following from the repository root with Python and Capstone available.

```sh
python3 pe2mac/lift_a64.py tests/ipados/data/loader-test.exe \
  loader_test tests/ipados/loader-guest
```

## Scope

This target covers 32-bit memory mapping, loading, and native import calls. UIKit windowing and touch, rendering, audio, and save handling are future portability tests. M3K4 is a separate compatibility case that uses the owner's installed game files. For 64-bit Windows (`PE32+` / `w64`) validation on physical iPad and iPad Simulator, see [`tests/ipados64/README.md`](../ipados64/README.md).
