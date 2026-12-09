# Daisy 64-bit Windows GUI Demo (`Counter64`)

A tiny, self-authored 64-bit Windows (`PE32+`) GUI demo (`data/counter64.exe`, 6 KB) built from [counter64.c](counter64.c) with zero external dependencies. It exercises the full 64-bit iOS/iPadOS pipeline end-to-end:

- Ahead-of-time x86-64 → Arm64 translation (`pe2mac/lift_a64.py`, 692 instructions / 126 blocks, 0 unlifted)
- Win32 window creation and message loop (`user32.dll` on UIKit)
- GDI brushes, CoreText fonts, and `DrawTextA` rendering (`gdi32.dll` + `user32.dll`)
- Touch / pointer tap input (`WM_LBUTTONDOWN`) — tap anywhere on the card to increment, or tap **Reset**
- Persistent writable storage (`CreateFileA` / `ReadFile` / `WriteFile` → `counter.txt` inside `Application Support/Counter64/data/`, restored automatically on relaunch)

## Build & Run via Quick Start

From the repository root:

```sh
python3 tools/build_ios.py tests/ipados64/demo/data build/Counter64 counter64.exe --auto \
  --name Counter64 --sdk both
```

Then open `build/Counter64/Counter64.xcodeproj` in Xcode:
- **iPad Simulator (no signing):** Select any iPad Simulator destination and press **⌘R**.
- **Physical iPad:** Select your Development Team under **Signing & Capabilities**, choose your paired iPad, and press **⌘R**. Tap to increment, force-quit the app, and relaunch to verify `counter.txt` restores your saved count.

Headless build checks (no signing required):

```sh
xcodebuild -project build/Counter64/Counter64.xcodeproj -scheme Counter64 \
  -sdk iphoneos CODE_SIGNING_ALLOWED=NO build

xcodebuild -project build/Counter64/Counter64.xcodeproj -scheme Counter64 \
  -sdk iphonesimulator CODE_SIGNING_ALLOWED=NO build
```

## Regenerating `data/counter64.exe`

The checked-in binary is built using Apple’s built-in `clang` (`-target x86_64-pc-windows-msvc`) and a minimal pure-Python COFF → PE32+ linker:

```sh
python3 tests/ipados64/demo/build_demo.py
```
