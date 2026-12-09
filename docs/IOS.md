# DAISY for iOS / iPadOS

This fork extends [DAISY](https://github.com/nullmoth/daisy) with an iOS / iPadOS platform backend (`ios/` + iOS-ported `w64/`) and unified build tool (`tools/build_ios.py`) for converting legally owned **32-bit and 64-bit Windows games and programs** into native `arm64` iPadOS / iOS Xcode projects—**with no JIT required**.

## How It Works

1. **AOT Native ARM64 Lifting (No JIT):** Reuses DAISY’s 32-bit x86 → C lifter (`pe2mac/lift_a64.py`) and cross-compiles the lifted shards with Apple’s iOS SDK (`-target arm64-apple-ios18.0`) into a static archive (`lib<Game>Guest.a`).
2. **iOS 4 GB Guest Window:** Uses public `vm_allocate` + `vm_remap(..., VM_INHERIT_SHARE)` (`runtime/arm64/glue.c`) to map DAISY’s 4 GB-aligned guest address space and shared runtime-image alias without `mach_vm_*`.
3. **Apple Silicon 16 KiB Page Safety:** Uses page-boundary-safe `pe2_zero_guest_pages()` (`runtime/lowheap.c` & `runtime/k32_core.c`) so 4 KiB guest decommits/frees never clobber adjacent guest allocations inside a 16 KiB host page.
4. **Case-Insensitive APFS Paths & Sandbox Seeding:** `runtime/support.c` resolves Windows path spellings case-insensitively on iOS’s case-sensitive APFS with a bounded stat-validated directory cache. `ios/seed_data.m` (used by both `ios/AppHost.m` and `ios/AppHost64.m`) keeps a writable `Application Support/<AppName>/data/` in step with the bundled `data/`: files are APFS clones (no extra space until written), the copy is refreshed whenever the installed app changes, and a file the program has changed or created is never replaced. A `.daisy-seed.plist` beside `data/` records which files are still untouched copies; those are excluded from backup, the program's own files are not.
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

For a Steam game that requires Steam at launch, add `--provision-steam` to verify ownership with Steam running and signed in on your Mac (or `--prepare-wifi` for live verification over Wi-Fi). Without either, Steam calls fail straight away: the build tool warns, and when the game stops the app shows why. Pass `--steam-appid 0` for a Steam game that runs without Steam.

The build tool's own checks run without Xcode: `python3 -m unittest discover -s tests/ios -v`.

Then open `build/MyGame/MyGame.xcodeproj` in Xcode, pick your Development Team and connected iPad, and click **Run**.

## 64-bit Windows (`PE32+` / `w64`) on iPadOS & iPad Simulator

All 28 `w64/` runtime modules now compile and link natively against both `iphoneos` and `iphonesimulator` SDKs alongside `ios/AppHost64.m`:

- **Core & Memory:** `w64/a64glue.c` (`vm_allocate(VM_FLAGS_FIXED)` image mapping, 8 MiB per-thread stack, stderr logging), `w64/natives.c` (`vm_region_64`), and `tools/a64thunks.py` (3,762 iOS Arm64 thunks across all `w64/` runtime sources).
- **Windowing & Input:** `w64/user32.m` + `w64/win.h` + `w64/menu.h` + `w64/ctl.h` + `ios/AppHost64.m` provide `UIView`-backed windows, touch/hover/scroll/hardware-keyboard input, `UIPasteboard` clipboard, and `UIAlertController` alerts/menus.
- **Graphics & Audio:** Metal **Direct3D 9 / 11 / 12** (`w64/d9glue.m`, `w64/d3d11.m`, `w64/d3d12.h`, falling back natively to `CAMetalLayer nextDrawable` on iOS), CoreGraphics GDI (`w64/draw.h`), CoreText + ImageIO GDI+ (`w64/font.m`), AudioToolbox WASAPI/WinMM (`w64/game.m`, `w64/sys.m`), and `GameController` XInput. Desktop OpenGL (`w64/wgl.m`) is stubbed on iOS.

```bash
# Convert a 64-bit Windows program (auto-detected) for both iPad and iPad Simulator:
python3 tools/build_ios.py /path/to/app64 build/MyApp64 MyApp64.exe --auto \
  --name MyApp64 --sdk both

# Optional: verify the generated project builds for both SDKs without signing:
DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer \
  xcodebuild -project build/MyApp64/MyApp64.xcodeproj -scheme MyApp64 \
  -sdk iphoneos CODE_SIGNING_ALLOWED=NO build

DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer \
  xcodebuild -project build/MyApp64/MyApp64.xcodeproj -scheme MyApp64 \
  -sdk iphonesimulator CODE_SIGNING_ALLOWED=NO build
```

You can also try the bundled self-authored 64-bit Windows GUI tap-counter demo ([tests/ipados64/demo/README.md](../tests/ipados64/demo/README.md)):

```bash
python3 tools/build_ios.py tests/ipados64/demo/data build/Counter64 counter64.exe --auto \
  --name Counter64 --sdk both
```

For standalone VA-ceiling and signal PC-redirect testing without your own 64-bit executable, see [tests/ipados64/README.md](../tests/ipados64/README.md) (`DaisyProbe64.xcodeproj`). *(Note: generated 64-bit apps define `DAISY_EXTERNAL_W64_IMAGES=1` so any fixed-VA mapping failure is shown directly on screen in `ios/AppHost64.m` rather than exiting silently before UIKit launches; use `--base64 0x...` in `build_ios.py` if a physical iPad's VA ceiling requires a lower relocated DLL base than the default `0x10000000000`.)*

## Scope & License

- **32-bit Windows (`x86` → `arm64`):** Supported end-to-end via `pe2mac/lift_a64.py`, `ios/`, and `tools/build_ios.py` (including Keychain-backed `--provision-steam` and `--prepare-wifi`).
- **64-bit Windows (`PE32+` / `w64` → `arm64`):** Supported end-to-end in `tools/build_ios.py` (`--sdk iphoneos | iphonesimulator | both`) via `pe2mac/lift_a64.py`, `tools/a64thunks.py`, iOS-ported `w64/`, and `ios/AppHost64.m` (D3D9/D3D11/D3D12, GDI/GDI+, WASAPI/WinMM, XInput). Desktop OpenGL (WGL) and 64-bit Steam provisioning are not supported yet, and physical iPad VA-ceiling verification via `DaisyProbe64` is still pending.
- **License:** Inherited from upstream DAISY (**PolyForm Noncommercial 1.0.0**). Personal/non-commercial use only; never redistribute game assets or bypass copy protection/DRM.
