# Java programs and games

A Java program (a `.jar`, a folder of jars, or a Windows `.exe` carrying a jar, such as a launch4j wrapper) is compiled
ahead of time into a native Mac program by `tools/java2mac.py`. No Java runtime ships with the app and nothing is
interpreted or compiled while it runs: the program's bytecode, the JDK classes it reaches and its resources become one
Mach-O for the Mac's processor.

## 1. The route

- **Intake** (`tools/intake.py`): a jar with a Main-Class, a folder whose only programs are jars, or an exe with a jar
  appended takes kind `java`. A Linux start script that runs `java -jar` names its jar.
- **Kit**: Native Image, fetched once into `~/Library/Caches/DAISY/java` and checked against its published digest.
  GraalVM Community 21.0.2 for most programs; Liberica Native Image Kit Full 23.1.13.1 (JDK 21.0.13) for a program
  whose own classes name `java.awt` or `javax.swing` (GraalVM Community leaves out AWT and Swing on macOS). A program
  that carries its own window library (SDL, GLFW, LWJGL, libGDX) stays on GraalVM even if a class names AWT.
- **Classpath**: the jar, its manifest's Class-Path, the jars beside it.
- **Native libraries**: LWJGL 3's are replaced by LWJGL's own macOS builds of the same version from Maven Central
  (`natives-macos`, `natives-macos-arm64`), so a game shipped with Windows and Linux natives only gets the Mac's. Any
  other `.so`/`.dll` without a Mac build beside it is listed.
- **Registration**: every class of the program's jars for reflection and JNI; the JDK classes its native libraries
  name; array types; fields whose Unsafe offsets a class keeps (recomputed in the image by a generated substitution).
  For AWT/Swing: the kit's `java.desktop` and `java.datatransfer` classes whose natives the kit links (read from its
  static libraries with `nm`), AWT's and Swing's resource bundles, and stubs for the few JDK natives the kit's AWT
  reaches but does not link (a splash screen answers "none", anything else throws `UnsatisfiedLinkError` by name).
- **Launcher** (`daisy.Launch`, compiled in): sets `java.home` (a native image has none) and, in the App Sandbox,
  `user.home` to the container's home; calls the program's main by reflection (a main class in the unnamed package
  cannot be named from Java). For AWT/Swing it starts AppKit on the first thread the way `java` does on macOS.
- **Working folder**: the program starts in its DAISY folder's `data` (its files, writable, as beside its jar on
  Windows), named by the app's `Contents/Resources/daisy-root`, through a constructor linked into the image.
- **The app**: the program is the bundle's own executable (the App Sandbox starts only that), its libraries beside it
  in `Contents/MacOS`, sandboxed by default like every DAISY app.
- **File dialogs**: `JFileChooser` shows the system's open and save panels (`java.awt.FileDialog`): Swing's own chooser
  cannot list folders the sandbox closes, and only the system panels give a sandboxed app the file the user picks.

## 2. Tests

| test | what it proves |
|---|---|
| `python3 tools/java2mac.py --selftest` | detection, classpath, LWJGL versions, registration lists, the launcher source, the native chooser source, the working-folder step (compiled) |
| `tests/java/build.sh` | a Swing window with a button and drawing, converted and run (`SWING OK`) |
| `tests/java/swingapp.sh [DAISY.app]` | SwingPad, a small Swing editor, through DAISY.app's convert.sh, run sandboxed and with full access: window, menus, Mac look and feel, resource bundles, typing, Cmd-A, fonts, the system clipboard, saves in its home, Save As / Save / Open through the system panels, `FileDialog`, Quit through its quit handler, exit 0 |
| `tests/java/gdxgame.sh [DAISY.app]` | GdxProbe, a small libGDX game shipped with Windows and Linux natives only, through convert.sh, both ways: window, a GL pixel read back, a key through the window's GLFW callback, OpenAL, saves read back, the window's close, exit 0 |

What a test cannot settle by code is reported UNKNOWN, never passed: on macOS 27 the system save panel is drawn by
another process and takes a folder and name only from a person's click, a key from the keyboard itself needs the
Accessibility permission, and sound reaching the speakers needs a listener.

## 4. Not covered

Programs that generate bytecode while running (class loaders defining classes from bytes, `java.lang.reflect.Proxy`
for interfaces not seen at build time) need their classes known at build time; JavaFX is not in either kit.
