# DAISY for iOS / iPadOS

This fork extends [DAISY](https://github.com/nullmoth/daisy) with an isolated iOS / iPadOS backend (`ios/`) and build tool (`tools/build_ios.py`) for converting legally owned **32-bit Windows games** into native `arm64` iPadOS / iOS Xcode projects—**with no JIT required**. Early bring-up for **64-bit Windows (`PE32+` / `w64`)** is also tracked via a standalone loader/VA probe (`tests/ipados64/`), though 64-bit app conversion is not wired into `ios/` or `tools/build_ios.py` yet.

## How It Works

1. **AOT Native ARM64 Lifting (No JIT):** Reuses DAISY’s 32-bit x86 → C lifter (`pe2mac/lift_a64.py`) and cross-compiles the lifted shards with Apple’s iOS SDK (`-target arm64-apple-ios18.0`) into a static archive (`lib<Game>Guest.a`).
2. **iOS 4 GB Guest Window:** Uses public `vm_allocate` + `vm_remap(..., VM_INHERIT_SHARE)` (`runtime/arm64/glue.c`) to map DAISY’s 4 GB-aligned guest address space and shared runtime-image alias without `mach_vm_*`.
3. **Apple Silicon 16 KiB Page Safety:** Uses page-boundary-safe `pe2_zero_guest_pages()` (`runtime/lowheap.c` & `runtime/k32_core.c`) so 4 KiB guest decommits/frees never clobber adjacent guest allocations inside a 16 KiB host page.
4. **Case-Insensitive APFS Paths & Sandbox Seeding:** `runtime/support.c` resolves Windows path spellings case-insensitively on iOS’s case-sensitive APFS with a bounded stat-validated directory cache. `ios/AppHost.m` atomically seeds read-only bundled `data/` into writable `Application Support/<AppName>/data/` on first launch.
5. **UIKit + GDI + DirectDraw + Metal Direct3D 9:**
   - `ios/user32_uikit.m` provides a `CAMetalLayer`-backed UIKit canvas (`pe2_window_layer`, `pe2_hwnd_view`, `pe2_window_size`), touch/hover/two-finger right-click pointer input, hardware keyboard mapping, and DirectInput state (`runtime/input.h`).
   - `ios/gdi_uikit.m` provides 8/16/24/32-bpp `CreateDIBSection`/`BitBlt`/`StretchBlt` software surfaces presented via `CADisplayLink`.
   - Upstream `runtime/ddraw.m`, `runtime/d3d9_*.m`, `runtime/dsound.c`, `runtime/xaudio32.c`, and `runtime/winmm_mmio.c` link directly on iOS.
6. **Steam Ownership Verification + Offline Keychain Play (`ios/steam_ios.m`, `tools/steam_ios_helper.py`):**
   - Because iOS/iPadOS has no desktop Steam client, this fork stores Mac-verified Steam ownership in the device-only iOS Keychain (`kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly`) so legally owned single-player games can launch offline without tethering to a Mac.
   - **Build-time Mac provisioning (`--provision-steam`):** Verifies ownership via the Mac’s live Steam client (`BIsSubscribedApp` + `GetAppOwner == GetSteamID`), embeds `SteamProfile.plist`, and persists it into the iOS Keychain on first launch.
   - **Live Wi-Fi verification (`--prepare-wifi` / `--wifi`):** TLS-pinned LAN HTTPS helper with Bearer auth that verifies live ownership once and persists the offline profile into Keychain.

## Quick Start

```bash
# Convert a 32-bit Windows game into an iPad Xcode project:
python3 tools/build_ios.py /path/to/game build/MyGame MyGame.exe --auto \
    --name MyGame \
    --bundle-id local.daisy.MyGame

# Optional: verify the project compiles via xcodebuild (without signing):
DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer \
  xcodebuild -project build/MyGame/MyGame.xcodeproj -scheme MyGame \
  -sdk iphoneos CODE_SIGNING_ALLOWED=NO build
```

For a Steam game that requires Steam at launch, add `--provision-steam` to verify ownership with Steam running and signed in on your Mac.

Then open `build/MyGame/MyGame.xcodeproj` in Xcode, pick your Development Team and connected iPad, and click **Run**.

## 64-bit Windows (`PE32+` / `w64`) — Early Bring-Up

Upstream DAISY already lifts 64-bit Windows (`PE32+`) executables to native `arm64` C via `pe2mac/lift_a64.py` and `w64/a64glue.c`. As Milestone 1 bring-up, this fork adds iOS support to `w64/a64glue.c` (`vm_allocate(VM_FLAGS_FIXED)` image mapping, 8 MiB per-thread stack, stderr error logging) and `w64/w64.h` (`UIScreen` dimensions), exercised by **`tests/ipados64/DaisyProbe64.xcodeproj`**. Full 64-bit UIKit/Metal/audio integration and `tools/build_ios.py` support are not implemented yet.

Unlike the current 32-bit Xcode targets (`DaisyProbe` and `tools/build_ios.py`), `DaisyProbe64` is configured for **both physical iPad (`iphoneos`) and iPad Simulator (`iphonesimulator`)**:

```bash
# Headless build checks (no signing required):
DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer \
  xcodebuild -project tests/ipados64/DaisyProbe64.xcodeproj -scheme DaisyProbe64 \
  -sdk iphonesimulator CODE_SIGNING_ALLOWED=NO build

DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer \
  xcodebuild -project tests/ipados64/DaisyProbe64.xcodeproj -scheme DaisyProbe64 \
  -sdk iphoneos CODE_SIGNING_ALLOWED=NO build
```

See [tests/ipados64/README.md](../tests/ipados64/README.md) for details on the fixed VA survey (`5 GiB`–`1024 GiB`), lifted `PE32+` + `a64thunks` execution, and on-demand Signal/SEH PC-redirect probe. (Note: iPad Simulator runs on the macOS kernel and reflects macOS VA limits; `DaisyProbe64` compiles for both SDKs and its probe logic has been verified on an Apple Silicon Mac host, while physical iPad testing is still needed to confirm real iPadOS VA ceilings before wiring 64-bit UIKit/Metal and `tools/build_ios.py` support.)

## Scope & License

- **32-bit Windows (`x86` → `arm64`):** Primary target—supported end-to-end via `pe2mac/lift_a64.py`, the `ios/` backend, and `tools/build_ios.py`.
- **64-bit Windows (`PE32+` / `w64` → `arm64`):** Early bring-up only—core `w64/a64glue.c` iOS patches and `tests/ipados64/DaisyProbe64.xcodeproj` probe; no UIKit/Metal/audio backend or `tools/build_ios.py` support yet.
- **License:** Inherited from upstream DAISY (**PolyForm Noncommercial 1.0.0**). Personal/non-commercial use only; never redistribute game assets or bypass copy protection/DRM.
