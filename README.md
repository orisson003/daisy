# Daisy for iPadOS / iOS

An experimental community fork based on the amazing work of [NullMoth's Daisy](https://github.com/nullmoth/daisy) for running **32-bit and 64-bit Windows** games and programs natively on iPadOS (the primary target of the iOS platform).

Daisy runs supported Windows programs on iOS and iPadOS **without Wine or a CPU emulator**. It translates x86 / x86-64 machine code to native Arm64 ahead of time on a Mac and supplies the Windows APIs the translated program uses. Xcode packages it as an app that runs locally on the device without JIT or a tethered debugger.

The project grew out of getting classic 32-bit Windows games running on iPadOS 26 with touch controls, sound, local saves, and cutscenes—and now factors those lessons into a reusable iOS/iPadOS platform layer (`ios/` + iOS-ported `w64/`) and a unified automated builder (`tools/build_ios.py`) that auto-detects both **32-bit (`PE32`)** and **64-bit (`PE32+`)** Windows executables.

## Highlights & Specialties

- **No-JIT AOT Arm64 runtime on iPadOS (32-bit & 64-bit):**
  - **32-bit (`runtime/` + `ios/`):** Maps Daisy's 4 GB guest window and shared runtime-image alias using public `vm_allocate` / `vm_remap` APIs (`runtime/arm64/glue.c`), with 16 KiB Apple Silicon page-safe freeing (`runtime/lowheap.c`, `runtime/k32_core.c`).
  - **64-bit (`w64/` + `ios/AppHost64.m`):** Lifts `PE32+` x86-64 executables and DLLs via `pe2mac/lift_a64.py`, generates iOS Arm64 thunks across every `w64/` runtime module (47 files after the merge with upstream 1.3) (`tools/a64thunks.py`), and maps fixed 64-bit image bases via `vm_allocate(VM_FLAGS_FIXED)` (`w64/a64glue.c`).
- **Keychain-backed Steam verification for offline play (Specialty, 32-bit):** Because iOS has no desktop Steam client, this fork introduces a Mac-verified, Keychain-persisted Steam workflow (`ios/steam_ios.m`, `tools/steam_ios_helper.py`):
  - **Build-time Mac provisioning (`--provision-steam`):** Verifies ownership of your legally owned Steam copy once against your Mac's live Steam client (`BIsSubscribedApp` + `GetAppOwner == GetSteamID`), embeds the verified profile at build time, and stores it in the device-only iOS Keychain (`kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly`) on first launch so the iPad app runs completely offline afterward.
  - **Live TLS-pinned Wi-Fi verification (`--prepare-wifi` / `--wifi`):** Alternatively pairs the iPad over LAN HTTPS (pinned self-signed cert + Bearer token) to verify live sign-in with your Mac's Steam client once, then caches the verified offline profile into Keychain.
- **Native iOS/iPadOS UIKit, Metal & Audio backends:**
  - **32-bit (`ios/` + `runtime/`):** `CAMetalLayer`-backed UIKit host (`ios/user32_uikit.m`, `ios/AppHost.m`) with touch, trackpad/mouse hover, two-finger right-click, hardware keyboards, DirectInput, GDI (`ios/gdi_uikit.m`), DirectDraw (`runtime/ddraw.m`), Metal Direct3D 9 (`runtime/d3d9_*.m`), Core Audio DirectSound / XAudio2 / WinMM RIFF, and `AVPlayer` MCI cutscenes (`ios/movies_uikit.m`).
  - **64-bit (`w64/` + `ios/AppHost64.m`):** UIKit windowing, touch/hover/scroll/keyboard input, `UIPasteboard` clipboard, and `UIAlertController` dialogs in `w64/user32.m`, Metal **Direct3D 9 / 11 / 12** (`w64/d9glue.m`, `w64/d3d11.m`, `w64/d3d12.h`), CoreGraphics GDI / ImageIO GDI+ / CoreText fonts (`w64/draw.h`, `w64/font.m`), AudioToolbox WASAPI & WinMM (`w64/game.m`, `w64/sys.m`), and `GameController` XInput. *(Desktop OpenGL / WGL is stubbed on iOS.)*
  - Cached case-insensitive `win2host()` lookup (`runtime/support.c`) for iOS's case-sensitive APFS, plus a writable copy of the bundled game files in `Application Support` (`ios/seed_data.m`): files are cloned rather than duplicated, refreshed when the app is updated, and any file the game has written (saves, settings) is kept and stays in device backups.
- **Unified one-command Xcode project generator (`tools/build_ios.py`):** Auto-detects 32-bit (`PE32`) vs. 64-bit (`PE32+`), lifts `.exe`/`.dll` modules via `lift_a64.py`, cross-compiles the static guest archive, optionally provisions Steam (32-bit) or targets iPad Simulator (`--sdk both` / `--sdk iphonesimulator` for 64-bit), and emits a self-contained `.xcodeproj` with a shared scheme in pure Python.

## Quick Start

### 1. Convert a 32-bit or 64-bit Windows program for iPadOS

```sh
# 32-bit or 64-bit is auto-detected from the executable header:
python3 tools/build_ios.py /path/to/game build/MyGame MyGame.exe --auto \
  --name MyGame \
  --bundle-id local.daisy.MyGame
```

- For a **32-bit Steam game** that requires Steam at launch, add `--provision-steam` to verify ownership with Steam running and signed in on your Mac (or `--prepare-wifi` for live verification over Wi-Fi). Without either, Steam calls fail straight away: the build tool warns, and when the game stops the app shows why. Pass `--steam-appid 0` for a Steam game that runs without Steam.
- For a **64-bit Windows program** that you also want to test in Xcode's **iPad Simulator** without signing, add `--sdk both` (or `--sdk iphonesimulator`). You can pass a relative executable path such as `x64/MyGame.exe` to select a specific build inside subfolders.
- The example generates an iPad app. Add `--device-family universal` to include iPhone support.
- The build lifts and compiles in parallel: one job per CPU core, but at most one per 2 GB of memory, since lifting a big program takes that much. To choose the number yourself, set `DAISY_JOBS`, for example `DAISY_JOBS=4 python3 tools/build_ios.py …`.
- If you change the build tool itself, run its unit tests. They need neither Xcode nor game files:

  ```sh
  python3 -m unittest discover -s tests/ios -v
  ```

A physical iPhone or iPad requires **Developer Mode** enabled (**Settings → Privacy & Security → Developer Mode**) and a signed, provisioned app. Sign in with your Apple Account in **Xcode → Settings**, open `build/MyGame/MyGame.xcodeproj`, and select your team under **Signing & Capabilities** with automatic signing enabled. Select your device and press **⌘R** to build, sign, install, and run. *(Free Apple Accounts work for development signing but require re-signing every 7 days; a paid Apple Developer account signs for 1 year.)*

#### Optional command-line signing

With your Apple Account configured in Xcode and your device paired, use `xcodebuild` to build and sign from Terminal. If Terminal is using the standalone Command Line Tools, select your Xcode installation under **Xcode → Settings → Locations → Command Line Tools**. Run `xcodebuild -project build/MyGame/MyGame.xcodeproj -scheme MyGame -showdestinations` to find the device ID. Replace `YOUR_TEAM_ID` with your Xcode development team ID and `YOUR_DEVICE_ID` with the matching destination ID.

```sh
xcodebuild -project build/MyGame/MyGame.xcodeproj -scheme MyGame \
  -destination 'id=YOUR_DEVICE_ID' \
  DEVELOPMENT_TEAM=YOUR_TEAM_ID \
  -allowProvisioningUpdates -allowProvisioningDeviceRegistration build
```

Use **⌘R** in Xcode to install and run the app. For future builds, pass `--team-id YOUR_TEAM_ID` to the generator to save the team in the project. See [docs/IOS.md](docs/IOS.md) for full options (Wi-Fi pairing, cutscenes, device families, and headless `xcodebuild` checks).

### 2. Try the zero-setup demos & probes (`DaisyProbe`, `DaisyProbe64`, & `Counter64`)

If you want to test the AOT memory layout, PE loader, and GUI/touch/storage pipeline without supplying your own game files, three self-authored test apps are checked in:

- **32-bit loader probe (`DaisyProbe`):** [Build and run `DaisyProbe`](tests/ipados/README.md#build-and-run) on a paired iPad to verify the 4 GB guest window, 32-bit PE loader, and Win32 import calls using a bundled 3 KB fixture.
- **64-bit VA & signal probe (`DaisyProbe64`):** [Build and run `DaisyProbe64`](tests/ipados64/README.md#build--run) in Xcode on **iPad Simulator** (no signing required) or a physical **iPad** (for real iPadOS virtual-address measurements). It surveys fixed 64-bit VA bases (`5 GiB`–`1024 GiB`), runs a lifted 2 KB `PE32+` fixture with `a64thunks` and `a64_cb()`, and tests `SIGSEGV`/`SIGBUS` PC redirection on demand.
- **64-bit GUI tap-counter demo (`Counter64`):** Convert the bundled 6 KB self-authored 64-bit Windows GUI program ([`tests/ipados64/demo/`](tests/ipados64/demo/README.md)) directly through Quick Start (`python3 tools/build_ios.py tests/ipados64/demo/data build/Counter64 counter64.exe --auto --name Counter64 --sdk both`) to test window creation, GDI/CoreText rendering, touch tap counting, and persistent `counter.txt` save/restore across relaunches on iPad Simulator or a physical iPad.

## Support & Verification Status

| Target | What Works Today | Verified So Far |
| --- | --- | --- |
| **32-bit Windows (`x86` → Arm64)** | Full `ios/` UIKit/Metal/audio/Steam backend and `tools/build_ios.py` Xcode generator | `DaisyProbe`, `lowheap_pages.c`, and the original single-game architecture verified on physical iPad hardware; generalized `ios/` backend + `tools/build_ios.py` verified via `xcodebuild -sdk iphoneos` |
| **64-bit Windows (`PE32+` / `w64` → Arm64)** | Full iOS-ported `w64/` runtime (UIKit `user32.m`, Metal D3D9/D3D11/D3D12, GDI/GDI+, CoreText, WASAPI/WinMM, XInput) + `ios/AppHost64.m` + `tools/build_ios.py` 64-bit mode (`--sdk iphoneos \| iphonesimulator \| both`). Desktop OpenGL (WGL) and 64-bit Steam provisioning are not supported yet. | All 47 thunked `w64/` files (upstream 1.3 sync) + `Counter64` & `DaisyProbe64` verified with `xcodebuild` for both `iphoneos` and `iphonesimulator` (plus macOS arm64 regression); `Counter64` launched in iPad Simulator; on-device physical iPad interaction & VA-ceiling testing is still pending |

> This is an independent non-commercial fork and is not affiliated with NullMoth Systems.

<details>
<summary>Upstream Daisy documentation for macOS</summary>

DAISY turns Windows programs, Linux programs, Java programs and old 32-bit Mac apps into real Mac apps. It doesn't
run them in a virtual machine or an emulator. It rewrites the program's code once, ahead of time, on your Mac, and
links it with its own Mac versions of the pieces the program expects (windows, Direct3D, sound, files, threads). What
comes out is an ordinary app in your Applications folder.

Download the latest version from [Releases](https://github.com/nullmoth/daisy/releases/latest).

## Installing

1. Download `DAISY.zip` and unzip it.
2. Drag DAISY into Applications.
3. Open it. The first time, macOS will refuse because DAISY isn't signed with an Apple Developer ID. Go to System
   Settings → Privacy & Security, scroll down to the note about DAISY, and click Open Anyway. You only have to do this
   once. Apps DAISY makes for you open normally.
4. If macOS asks to install the command line developer tools, say yes. DAISY uses Apple's compiler to build each app.

You need macOS 13 or later. DAISY builds for the Mac you convert on: an Apple silicon Mac gets a native Apple silicon
app, an Intel Mac gets an Intel app, and audio plug-ins follow the same rule. To pick yourself, start the conversion
with `DAISY_ARCH=x86_64`, `arm64`, or `universal` (one app that runs natively on both).

## Using it

Drop something on the DAISY window:

- a game or program folder
- a `.zip`, a disk image (`.dmg`), or a Windows installer
- a single `.exe`
- a Linux program or package: an AppImage, a `.deb`, `.rpm` or `.tar` package, a Flatpak (`.flatpak` or
  `.flatpakref`), or a folder
- a Java program (`.jar`)
- an audio plug-in (Windows `.dll` or `.vst3`, an old Mac `.vst`, a Linux `.so`), a folder of them, or a zip of them

DAISY unpacks it, finds the main program, and converts it. Small programs take under a minute; a big game can take
several minutes the first time. Converting the same 32-bit game again later (after a DAISY update, say) is much faster,
because only what changed gets rebuilt.

When it's done, the app shows up in Applications with the program's own icon. The game's files are kept in
`~/Library/Application Support/DAISY/Games`.

### Steam games

Steam for Mac only offers the Mac version of a game, so get the Windows version's folder another way: copy it from a
PC, or download it with Valve's `steamcmd` using `+@sSteamCmdForcePlatformType windows`. Then drop that folder on DAISY.
Heads up: `steamcmd` shares its sign-in with Steam for Mac, so using it signs Steam for Mac out. Sign back in afterwards.

A converted Steam game talks to the real Steam for Mac, so you need Steam installed, you need to be signed in, and you
need to own the game. The first time DAISY converts a Steam game, it downloads the Steam interface tables it needs from
Valve's public Proton repository. If Steam isn't running when you start the game, DAISY starts it.

### Audio plug-ins

Windows VST 2 plug-ins (32-bit or 64-bit), Windows VST 3 plug-ins, old 32-bit Mac VST 2 plug-ins and Linux VST 2
plug-ins are each installed in `~/Library/Audio/Plug-Ins` as a VST 3, a VST 2, an Audio Unit and a CLAP plug-in, with
their own editor windows. They work in Logic and any other host.

## What works

- 64-bit Windows games and programs: Direct3D 9, 11 and 12, DirectSound, XAudio2, XInput controllers, Win32 windows and
  controls
- 32-bit Windows games and programs: Direct3D 9, DirectDraw, OpenGL, DirectSound, XAudio2, full Windows menus, dialogs
  and toolbars
- .NET programs, compiled ahead of time into the app (WinForms programs; WPF programs only in part so far)
- Unity games: IL2CPP games, and Mono games from Unity 2020.2 on (on Intel Macs from Unity 2017.1 on). Their C# code
  is compiled ahead of time when you convert
- XNA and MonoGame games
- Linux programs for x86-64, 32-bit x86 and arm64, with their libraries, using SDL, OpenGL, Vulkan or X11 windows and
  Linux sound (programs for RISC-V, POWER, MIPS and 32-bit ARM are on their way)
- Java programs, including games using LWJGL
- 32-bit Mac apps that current macOS won't open: SDL games, Cocoa apps and Carbon apps
- Steam games whose only protection is Steam itself

## What doesn't

- Games with kernel anti-cheat (EasyAntiCheat, BattlEye, Vanguard and the like). There's no Mac side for their kernel
  part to talk to. DAISY spots these and says so instead of converting them.
- Games whose program is encrypted by DRM (Denuvo, SecuROM, StarForce and the like), and games protected by Steam's
  own wrapper (SteamStub). DAISY says so.
- Programs packed with something other than UPX (MPRESS, ASPack, Themida and the like). DAISY names the packer and
  stops. An unpacked copy of the program converts.
- Unity games from Unity 5 to 2018 that use the old Mono runtime, and 32-bit Unity Mono games: coming. Until then
  DAISY says so instead of converting them. (Old Unity games built with IL2CPP work.)
- Programs that make machine code while they run, with an engine DAISY doesn't know (some emulators, browsers built
  into a program, script engines with their own compiler). DAISY names the engine instead of crashing later.

Programs that use LuaJIT (LÖVE games, Luanti and others) run their Lua with LuaJIT's interpreter, built for the Mac,
because its compiler makes code while running. They work, but heavy Lua code runs slower than on Windows. Programs
that embed Chromium (CEF) get the Mac's own Chromium of the same version.

## Tips

- Shaders are recorded while a game runs. If a game stutters the first time it shows a new effect, convert it again
  after you've played for a while. The recorded shaders then get built in ahead of time, which also fills in a few
  effects (like water in some Direct3D 11 games) that otherwise show up late.
- A game takes the mouse while it's in front. Press Command-Tab, or hold Command, to get the pointer back. Click in the
  game to go back to it.
- To keep a full-screen 32-bit game in a window, start it from Terminal with `PE2_WINDOWED=1`, for example
  `PE2_WINDOWED=1 open -a "My Game"`.

## When something goes wrong

Every converted app writes a log to `~/Library/Logs/DAISY/<app name>.log`. The last few lines usually say what stopped
it. If a program needs a Windows function DAISY doesn't have yet, the log names it near the top.

To send us the logs, click **Something went wrong? Send logs to NullMoth** at the bottom of the DAISY window. It sends
DAISY's own logs and nothing else: the last conversion, the build logs and the converted app's log.

For Steam problems, start the game from Terminal with `DAISY_STEAM_TRACE=1` set, and every call it makes to Steam goes
into the log.

## Building DAISY from source

You need macOS 13 or later with Xcode or the command line developer tools (`xcode-select --install`). To run the tools
straight from the repository you also need Python 3.12 or later with the `capstone` module
(`python3 -m pip install capstone`).

The finished app is self-contained, so `app/build_app.sh` also packs in five things that are too big to check in, or
aren't ours to. It finds each one through an environment variable:

| Variable | What it points at |
|---|---|
| `DAISY_BUNDLE` | Standalone Python 3.12 builds for x86_64 and arm64 (`inst/cpython-3.12.*-macos-<cpu>-none`), capstone wheels for both (`wheels/`), and a universal `7z` |
| `DAISY_SC` | The shader tools: `bin/conv12` and the other converters, the DirectX shader compiler, and Apple's Metal shader converter library (`lib/`) |
| `DAISY_SYS` | Microsoft's redistributable Visual C++ runtime DLLs (`vcruntime140.dll`, `msvcp140.dll` and the rest), x64 |
| `DAISY_SYS32` | The same DLLs for x86, from Microsoft's x86 redistributable |
| `DAISY_NET` | `bin/netfix` and `bin/DAISY.Compat.dll`, built from `net/` with the .NET SDK (`net/build.sh`) |

Then:

```sh
git clone https://github.com/nullmoth/daisy.git
cd daisy
DAISY_BUNDLE=/path/to/py DAISY_SC=/path/to/sc DAISY_SYS=/path/to/sys DAISY_SYS32=/path/to/sys32 DAISY_NET=/path/to/net \
  bash app/build_app.sh ./build
```

The app ends up at `build/DAISY.app`.

While you're working on DAISY you don't need to build the app to convert something. The converter runs from the
repository:

```sh
# a 32-bit Windows program: rewrite it and link it with the 32-bit runtime
python3 tools/build.py <game folder> <output folder> <program.exe> --auto
```

Rewritten modules stay cached in the output folder. Run the same command again after changing the runtime, and only
the runtime gets recompiled and the program relinked. `tools/daisy64.py` does the same job for 64-bit programs, and
`app/convert.sh` shows exactly how the app calls both.

## How the source is laid out

- `pe2mac/` reads Windows (PE) and 32-bit Mac (Mach-O) programs and rewrites their machine code ahead of time
- `runtime/` is the Mac side of every Windows function a 32-bit program calls (windows, GDI, Direct3D, sound, files,
  threads, Steam)
- `w64/` is the same for 64-bit programs
- `linux/` is the Mac side of a Linux program (its system calls, threads, signals, and its windows, sound and graphics
  libraries); `tools/elf2mac.py` reads and rewrites Linux programs and packages
- `net/` and `tools/daisynet.py` compile .NET programs ahead of time; `tools/unity*.py` and `tools/unity_aot.sh` do
  Unity's C# code; `tools/java2mac.py` does Java
- `m32/` is the runtime for old 32-bit Mac apps (SDL, Cocoa, Carbon), plus the VST 3, VST 2, Audio Unit and CLAP
  plug-in shims
- `app/` is the DAISY app and `convert.sh`, the script it runs for each conversion
- `tools/` holds the build tools and the generators for the API tables; `tests/` holds small test programs
- `docs/` holds the design note for each route; [CONTRIBUTING.md](CONTRIBUTING.md) says where to start

</details>

## License

PolyForm Noncommercial 1.0.0. See [LICENSE](LICENSE).
