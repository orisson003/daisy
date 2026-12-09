# DAISY 1.3 release notes

Items marked *(early)* are in DAISY but have not yet been tested on many real programs.

## The big ones

- **.NET programs become native Mac apps.** WinForms programs, .NET Framework and .NET Core programs and single-file
  bundles are compiled ahead of time (NativeAOT): no .NET runtime, no JIT. KeePass runs on Intel and Apple silicon.
- **Unity Mono games** (Unity 2020.2 and later; on Intel from 2017.1) are compiled ahead of time with Unity's own Mono:
  no JIT and no interpreter. Older Unity games (5 to 2018) and 32-bit Unity games take their own routes *(early)*.
- **Java programs and games** (`.jar`, a folder of jars, or an `.exe` with a jar inside) become native Mac programs.
  LWJGL games get the Mac's own LWJGL libraries; Swing and AWT programs open native windows with the system's file
  panels *(early)*; libGDX games *(early)*.
- **Linux programs** for 32-bit x86 and arm64 with their own libraries, and x86-64; RISC-V, POWER (ppc64le), MIPS and
  32-bit ARM programs, and x86-64 programs from packages *(early)*. AppImage, `.deb`, `.rpm`, `.tar`, snap, Flatpak and GOG `.sh` packages open directly.
- **Intel-only Mac apps on Apple silicon**, rewritten to arm64 instead of running under Rosetta *(early)*.
- **Audio plug-ins** become VST 3, VST 2, Audio Unit and CLAP at once, from Windows VST 2 (32- and 64-bit), Windows
  VST 3, Linux VST 2 and old 32-bit Mac VST and Audio Unit plug-ins.
- **Safer by default**: every conversion is checked for known malware first, the converted app runs in the App
  Sandbox and keeps the download's quarantine, and a per-game Full access switch is there when a game needs more.
- **No translation anywhere**: DAISY makes an app for your Mac's own chip; Rosetta is never the route, and DAISY's
  run-time code generation option is gone.

## Windows programs

- A real Windows registry that persists between runs (all the A and W calls, the old forms, RegGetValue,
  RegDeleteTree, SHDeleteKey, SHGetValue); games keep their settings and saves.
- Networking: loopback connections complete as on Windows; `select` and `WSAPoll` work with many sockets; a reused
  socket number keeps one entry; certificate stores, chains and the SSL policy use the Mac's Security framework.
- Microphone input (waveIn and WASAPI capture); only programs that record ask for the microphone.
- waveOut and waveIn can report to a window or a thread; `WOM_CLOSE` is sent.
- MMX instructions on the Windows route; 3DNow! is named and stopped instead of crashing.
- Exception handling and thread suspension (SuspendThread, GetThreadContext) work on Apple silicon too.
- Every thread gets its thread block on first use (fixes a crash in Unity's Finalizer thread on Intel).
- One temporary folder for both GetTempPath forms; program file names keep their real case; Windows paths after
  GetFullPath; a Mac folder with a Windows path joined on maps to that Windows path; argv[0] carries the real name.
- A deleted timer's callback never runs again; DeleteTimerQueueTimer waits for a running one.
- SystemParametersInfo answers every SPI_GET* with Windows' defaults; processes start with Windows' environment
  variables; threads report COM apartments.
- Missing Direct2D or DirectComposition calls answer E_NOTIMPL, so programs fall back to software drawing.
- Installers: MSI packages are read from their own tables (real names and folders, shortcuts); GOG and Epic launch
  arguments reach the program; installers no reader can unpack are run and converted; Inno destination strings read
  correctly; a program in a sub-folder of its game keeps the whole game.
- UPX-packed programs are unpacked first; every other packer or protector is named and stopped before converting.
- Run-time code generators: LuaJIT 2.1 is replaced by the Mac's LuaJIT; Chromium Embedded Framework programs are
  bridged to the Mac's CEF of the same version *(early)*; other code generators are refused or named.
- The right program is picked from the game's own launch data, and you can choose another.
- Fixed since 1.2: 32-bit window programs failed to link; a 64-bit plug-in DLL whose default address falls in Apple
  silicon's reserved range moved; plug-in names with spaces; plug-ins beyond 400 in a folder were skipped.

## .NET programs and games

- NativeAOT for every assembly, nothing trimmed; Windows Forms on DAISY's own Windows layer; GDI+ on CoreGraphics and
  CoreText; RichEdit formatting; COM for .NET programs generated at build time; Windows identity; drive-letter paths.
- The .NET Framework compatibility layer: Framework-only menus and context menus, ProtectedMemory, file access
  control, Windows builds of System.Drawing.Primitives and Microsoft.Win32.Registry, WebRequestHandler, Newtonsoft
  without dynamic code, LoadFrom, GetType ignoring case, cultures answered as Windows does.
- Missing Windows functions answer an error code instead of crashing; urlmon and other system DLLs answer.
- Two copies of one assembly: the newest is built, and DAISY says so.
- XNA 4.0 and 3.x games onto FNA, MonoGame (DesktopGL, WindowsDX, WindowsGL, older versions) *(early)*.
- WPF: windows, text and layout *(early)*.
- Greenshot: settings saved, global hot keys, images through the Mac pasteboard, other apps' windows, notifications
  *(early)*.
- A plug-in whose assembly was renamed after its windows were designed still opens them (Greenshot's Confluence
  plug-in).

## Unity games

- Mono games compiled ahead of time with Unity's own Mono fork, on both chips; the runtime has no interpreter.
- Windows paths inside Mono's file layer; Marshal function pointers across to Windows code; P/Invoke thunks;
  the engine's TLS table bridged; the last Windows error reaches the game.
- Older Unity games (5 to 2018) on the newer runtime, and 32-bit Unity games, with a pinned 32-bit toolchain fetched
  when needed *(early)*.

## Java programs and games

- Compiled ahead of time with GraalVM Native Image; Swing and AWT programs with Liberica Native Image Kit Full.
- LWJGL's Mac libraries replace a game's Windows and Linux ones. LWJGL and libGDX libraries ship inside the converted
  app, so a sandboxed game starts without unpacking them first.
- Swing and AWT: the window on the main thread as on macOS, resource bundles, the clipboard, the system open and save
  panels for JFileChooser, Quit through the program's handler *(early)*.
- The converted app is the program itself, so the App Sandbox starts it; it runs in its own DAISY folder, where it can
  write its saves; sandboxed programs keep their settings in the app's container.

## Linux programs

- i386 and arm64 programs lifted with their own glibc (ld.so, libc, libm, libstdc++); x86-64 programs without glibc;
  x86-64 glibc programs *(early)*.
- RISC-V 64, POWER (ppc64le), MIPS (mips64el, mipsel) and 32-bit ARM programs *(early)*.
- X11 on AppKit (Xlib, XCB, MIT-SHM, GLX), OpenGL, EGL, Vulkan through MoltenVK, SDL2, sound on AudioQueue; converted
  apps carry SDL2 and MoltenVK.
- Threads, signals (thread-directed, sigaltstack, in loops and blocking calls), exec, sockets, timers, timerfd,
  termios, futex.
- Packages: AppImage, .deb (dependencies from a pinned Debian snapshot), .rpm, .tar, snap, makeself, GOG `.sh` *(early)*;
  Flatpak installed apps, bundles and `.flatpakref` files with signatures checked *(early)*.
- Linux programs build on Intel Macs too; a build without a linker on the Mac; the build log says where each library
  came from and shows its own last lines on failure.
- Fixed: a `.deb` picked a dependency's program; headers past 64 KB; mipsel return addresses above 2 GB.

## Mac apps

- Old 32-bit Mac programs, VST and Audio Unit plug-ins on Apple silicon.
- Intel-only 64-bit Mac apps rewritten to arm64: Cocoa apps, exceptions, signals, callbacks, their own libraries,
  plug-ins and helper programs *(early)*.
- Apps that use curl, SQLite or bzip2 pass every argument of their variable-argument calls (`curl_easy_setopt`).

## Audio plug-ins

- Every converted plug-in is VST 3, VST 2, Audio Unit and CLAP.
- Windows VST 3 and Linux VST 2 plug-ins as input; JUCE 8 editors draw.
- A 32-bit Windows plug-in runs natively on Apple silicon.
- Saved states hold every parameter; hosts reread values after a state loads; unused "-" parameters are hidden;
  subnormal output is flushed to zero.

## The converter

- Known malware stops a conversion before anything is built; a flagged program can still be converted on request,
  always sandboxed.
- Converted apps run sandboxed with access to their own files and files you choose; the network and microphone only
  for programs that use them; Full access per game.
- The host chip is read from the processor, not the model name.
- The malware scanner inside DAISY is signed the way macOS 27 requires, so it starts there.
- Converted apps are named after the program, never a build folder or an installer.
- The bundled Python opens zstd packages; DAISY.app's build pins its compiler and Python versions.

DAISY is free. Donations help keep it going.
