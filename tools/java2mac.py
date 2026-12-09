#!/usr/bin/env python3
"""java2mac.py <program folder> <jar> <out dir> [--name N] [--kit DIR] [--fetch]: a Java program compiled ahead of time
into a Mac program.

A Java game or app ships bytecode (a .jar) and, on Linux or Windows, a bundled Java runtime for that system. DAISY
never runs that runtime: the bytecode is compiled ahead of time with GraalVM Native Image (GPL-2.0 with the Classpath
Exception; the compiler runs on this Mac at build time only, nothing of it is a runtime JIT in the result) into one
Mac program for this Mac's processor, the way daisynet.py compiles .NET programs.

What it does:
  1. The kit: GraalVM Community for this Mac's processor, fetched once (--fetch) into the cache and checked against the
     .sha256 file GitHub publishes beside it.
  2. The classpath: the jar, every jar its manifest's Class-Path names, and the jars beside it; Main-Class from the
     manifest.
  3. Native libraries: LWJGL's (the graphics, sound and input library of most Java games) are replaced by LWJGL's own
     macOS builds of the same version from Maven Central; any other .so/.dll the program carries is listed, because
     each needs its Mac build (the work list, never ignored).
  4. Reflection: Native Image needs every class a program reaches by name listed. Every class of the program's own
     jars is registered (all constructors, methods and fields); LWJGL ships its own Native Image configuration.
  5. native-image -> <out>/<name>, with the libraries beside it and the program's data folder as its working folder.
"""
import argparse, hashlib, json, os, re, shutil, subprocess, sys, tarfile, urllib.request, zipfile

GRAAL = '21.0.2'   # GraalVM for JDK 21: Native Image with LWJGL 3.3 support
GRAAL_URL = ('https://github.com/graalvm/graalvm-ce-builds/releases/download/jdk-{v}/'
             'graalvm-community-jdk-{v}_macos-{a}_bin.tar.gz')
MAVEN = 'https://repo1.maven.org/maven2/org/lwjgl/{m}/{v}/{m}-{v}-natives-{p}.jar'


def host():
    arm = subprocess.run(['/usr/sbin/sysctl', '-n', 'hw.optional.arm64'], capture_output=True, text=True).stdout.strip() == '1'
    return 'aarch64' if arm else 'x64'


# Liberica Native Image Kit Full (BellSoft, GPLv2 with the Classpath Exception, as GraalVM CE): the same native-image
# with AWT and Swing for macOS, which GraalVM CE leaves out. A program whose classes name java.awt or javax.swing uses it;
# others stay on GraalVM. Pinned by the SHA-1 BellSoft publishes (api.bell-sw.com/v1/nik/releases).
NIK_TAG = '23.1.13.1+1-21.0.13.1+6'
NIK = {'aarch64': ('bellsoft-liberica-vm-full-openjdk21.0.13.1+6-23.1.13.1+1-macos-aarch64.tar.gz', 'c3f8c20970169417f407e9c6972fd5a28c39a2e3'),
       'x64': ('bellsoft-liberica-vm-full-openjdk21.0.13.1+6-23.1.13.1+1-macos-amd64.tar.gz', 'e928b3f15495dffee2d24363917ab41a246347a3')}


def uses_awt(jars):
    """the program's own classes name AWT or Swing (a desktop program, not a game library's window). A program that
    carries its own window library (SDL, GLFW/LWJGL, libGDX) is a game: its window wants the process's first thread,
    which Liberica's AWT takes for AppKit (Mindustry stopped: "setting the main menu on a non-main thread")"""
    game = re.compile(r'(^|/)(lib)?(SDL2?|sdl[\w-]*|glfw|lwjgl\w*|gdx\w*)\w*\.(dylib|so|dll|jnilib)$|^org/lwjgl/|^com/badlogic/gdx/|^arc/backend/sdl/', re.I)
    for j in jars:
        try:
            with zipfile.ZipFile(j) as z:
                if any(game.search(n) for n in z.namelist()): return False
        except (zipfile.BadZipFile, OSError): pass
    for j in jars:
        try:
            with zipfile.ZipFile(j) as z:
                for n in z.namelist():
                    if n.endswith('.class') and not n.startswith('META-INF/'):
                        b = z.read(n)
                        if b'java/awt/' in b or b'javax/swing/' in b: return True
        except (zipfile.BadZipFile, OSError): pass
    return False


def fetch(url, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    tmp = dst + '.part'
    with urllib.request.urlopen(url, timeout=120) as r, open(tmp, 'wb') as f: shutil.copyfileobj(r, f)
    os.replace(tmp, dst); return dst


def nik_home(home):
    for top, dirs, files in os.walk(home):
        if 'native-image' in files and os.path.basename(top) == 'bin': return os.path.dirname(top)
    return None


def kit(cache, get, awt=False):
    """the native-image kit's home for this Mac (GraalVM; Liberica NIK Full for an AWT/Swing program), fetched and
    checked once"""
    a = host()
    if awt:
        home = os.path.join(cache, f'liberica-nik-full-{NIK_TAG}-{a}')
        h = nik_home(home) if os.path.isdir(home) else None
        if h: return h
        if not get: sys.exit(f'java2mac: Liberica NIK Full is not in {cache} (run with --fetch)')
        f, sha1 = NIK[a]
        tgz = fetch(f'https://github.com/bell-sw/LibericaNIK/releases/download/{NIK_TAG}/{f}', os.path.join(cache, f))
        got = hashlib.sha1(open(tgz, 'rb').read()).hexdigest()
        if got != sha1: os.remove(tgz); sys.exit(f'java2mac: {f} sha1 {got} != published {sha1}')
        tmp = home + '.part'; shutil.rmtree(tmp, ignore_errors=True); os.makedirs(tmp)
        with tarfile.open(tgz) as t:
            try: t.extractall(tmp, filter='data')
            except TypeError:
                bad = [m.name for m in t.getmembers() if m.name.startswith('/') or '..' in m.name.split('/')]
                if bad: sys.exit(f'java2mac: {f} has members outside its folder: {bad[:3]}')
                t.extractall(tmp)
        os.replace(tmp, home); os.remove(tgz)
        h = nik_home(home)
        if not h: sys.exit(f'java2mac: no native-image in {home}')
        return h
    home = os.path.join(cache, f'graalvm-{GRAAL}-{a}')
    ni = os.path.join(home, 'Contents/Home/bin/native-image')
    if os.path.exists(ni): return os.path.join(home, 'Contents/Home')
    if not get: sys.exit(f'java2mac: GraalVM {GRAAL} is not in {cache} (run with --fetch)')
    url = GRAAL_URL.format(v=GRAAL, a=a); tgz = fetch(url, os.path.join(cache, os.path.basename(url)))
    want = urllib.request.urlopen(url + '.sha256', timeout=60).read().decode().split()[0].lower()
    got = hashlib.sha256(open(tgz, 'rb').read()).hexdigest()
    if got != want: os.remove(tgz); sys.exit(f'java2mac: {os.path.basename(tgz)} sha256 {got} != published {want}')
    tmp = home + '.part'; shutil.rmtree(tmp, ignore_errors=True); os.makedirs(tmp)
    with tarfile.open(tgz) as t:
        try: t.extractall(tmp, filter='data')
        except TypeError:   # Python before 3.12: no extraction filters; refuse members that leave the folder by hand
            bad = [m.name for m in t.getmembers() if m.name.startswith('/') or '..' in m.name.split('/')]
            if bad: sys.exit(f'java2mac: {os.path.basename(tgz)} has members outside its folder: {bad[:3]}')
            t.extractall(tmp)
    top = os.path.join(tmp, os.listdir(tmp)[0]); os.replace(top, home); shutil.rmtree(tmp, ignore_errors=True); os.remove(tgz)
    if not os.path.exists(ni): sys.exit(f'java2mac: no native-image in {home}')
    return os.path.join(home, 'Contents/Home')


def manifest(jar):
    try:
        with zipfile.ZipFile(jar) as z: txt = z.read('META-INF/MANIFEST.MF').decode('utf-8', 'replace')
    except (KeyError, zipfile.BadZipFile, OSError): return {}
    txt = re.sub(r'\r?\n ', '', txt)   # continuation lines
    return {k.strip(): v.strip() for k, _, v in (l.partition(':') for l in txt.splitlines()) if v}


def is_runtime(d):
    """a Java runtime the program ships beside itself (jre/, a jlink image, a JDK): it has a java launcher or a
    runtime image. Folders are told apart by what they hold, not by name: a game's own lib/runtime/ or java/ folder of
    jars was dropped from its classpath by the name alone."""
    return any(os.path.exists(os.path.join(d, x)) for x in ('bin/java', 'bin/java.exe', 'bin/javaw.exe', 'lib/modules', 'lib/rt.jar', 'jre/lib/rt.jar'))


def runtimes(folder):
    """the bundled runtimes under folder, relative to it (convert.sh leaves them out of the app's copy)"""
    out = []
    for top, dirs, files in os.walk(folder):
        keep = []
        for d in dirs:
            (out.append(os.path.relpath(os.path.join(top, d), folder)) if is_runtime(os.path.join(top, d)) else keep.append(d))
        dirs[:] = keep
    return out


def classpath(folder, jar):
    """the jar first, then its manifest's Class-Path, then the other jars in the program's folder"""
    cp = [jar]; m = manifest(jar)
    for e in m.get('Class-Path', '').split():
        p = os.path.normpath(os.path.join(os.path.dirname(jar), e))
        if p.endswith('.jar') and os.path.isfile(p) and p not in cp: cp.append(p)
    for top, dirs, files in os.walk(folder):
        dirs[:] = [d for d in dirs if not is_runtime(os.path.join(top, d))]   # the bundled runtime's own jars
        for f in sorted(files):
            p = os.path.join(top, f)
            if f.endswith('.jar') and p not in cp: cp.append(p)
    return cp, m.get('Main-Class')


def mac_natives(jar, out, want):
    """copy a jar's Mac libraries beside the program. Inside the program's image LWJGL and libGDX unpack them to a temp
    folder at start, and in the App Sandbox every file the app writes is quarantined, so loading one hangs in
    Gatekeeper; beside the program they are signed with the app and load in place (the launcher points both there)"""
    try:
        with zipfile.ZipFile(jar) as z:
            for n in z.namelist():
                if n.endswith('.dylib') and want(n):
                    with open(os.path.join(out, os.path.basename(n)), 'wb') as f: f.write(z.read(n))
    except (OSError, zipfile.BadZipFile) as e: print(f'java2mac: {os.path.basename(jar)}: Mac libraries not read ({e})')


def lwjgl(cp):
    """{module: version} of the LWJGL 3 modules on the classpath, read from each jar's manifest"""
    mods = {}
    for j in cp:
        m = manifest(j); t = m.get('Implementation-Title', ''); v = m.get('Implementation-Version', '')
        n = os.path.basename(j)[:-4]
        mm = re.match(r'(lwjgl(?:-[a-z0-9]+)?)-(\d+\.\d+\.\d+)', n)
        if mm: mods[mm.group(1)] = mm.group(2)
        elif t.lower().startswith('lwjgl') and v:
            mods[t.lower().replace(' ', '-')] = re.match(r'\d+\.\d+\.\d+', v).group(0) if re.match(r'\d+\.\d+\.\d+', v) else v
        else:
            try:
                with zipfile.ZipFile(j) as z:
                    if 'org/lwjgl/Version.class' in z.namelist(): mods.setdefault('lwjgl', '')
            except (zipfile.BadZipFile, OSError): pass
    return mods


def natives(folder):
    """native libraries the program carries for another system: each needs its Mac build"""
    out = []
    for top, dirs, files in os.walk(folder):
        dirs[:] = [d for d in dirs if d.lower() not in ('jre', 'jdk', 'runtime', 'java')]
        for f in files:
            if re.search(r'\.(so(\.\d+)*|dll)$', f, re.I): out.append(os.path.relpath(os.path.join(top, f), folder))
    for j in os.listdir(folder):
        if j.endswith('.jar'):
            try:
                with zipfile.ZipFile(os.path.join(folder, j)) as z:
                    # stems compared without "lib" (arc64.dll on Windows is libarc64.dylib on the Mac)
                    stem = lambda n: re.sub(r'^lib', '', re.sub(r'\.(dylib|jnilib|so|dll)$', '', os.path.basename(n)))
                    names = z.namelist(); mac = {stem(n) for n in names if n.endswith(('.dylib', '.jnilib'))}
                    # a cross-platform jar carries the Mac build beside the Linux one (libsdl-arc64.so and .dylib)
                    out += [f'{j}!{n}' for n in names if re.search(r'\.(so|dll)$', n) and 'lwjgl' not in n.lower()
                            and stem(n) not in mac]
            except (zipfile.BadZipFile, OSError): pass
    return out


def reflect_config(cp, own, path):
    """every class of the program's own jars, reachable by name (Class.forName, serialization, scripting)"""
    cls = []
    for j in own:
        try:
            with zipfile.ZipFile(j) as z:
                for n in z.namelist():
                    if n.endswith('.class') and not n.startswith(('META-INF/', 'module-info')) and '$$' not in n:
                        cls.append(n[:-6].replace('/', '.'))
        except (zipfile.BadZipFile, OSError): pass
    # each class's array type too (java.lang.reflect.Array.newInstance: Mindustry's entity pools make
    # mindustry.gen.EffectState[] this way), and each class may be made without a constructor (Unsafe.allocateInstance)
    cs = sorted(set(cls))
    json.dump([dict(name=c, allDeclaredConstructors=True, allDeclaredMethods=True, allDeclaredFields=True, unsafeAllocated=True) for c in cs]
              + [dict(name=c + '[]', unsafeAllocated=True) for c in cs], open(path, 'w'))
    return len(cls)


def main_reflect(path, main_cls):
    """the launcher finds the program's main by reflection (launch_java): that method has its own entry, whether or not
    the class came from one of the jars every class of which is registered"""
    rc = json.load(open(path))
    rc.append(dict(name=main_cls, methods=[dict(name='main', parameterTypes=['java.lang.String[]'])]))
    json.dump(rc, open(path, 'w'))


def jni_jdk_classes(cp, folder):
    """the JDK classes the program's native libraries name (FindClass/ThrowNew strings such as java/lang/RuntimeException):
    they are not in its own jars, so without this the image has no JNI entry for them and a native ThrowNew fails
    (Mindustry's libarc: "null not supported as key" in getMethodID)"""
    pat = re.compile(rb'(?<![A-Za-z0-9_/$])((?:java|javax|sun|jdk)/[A-Za-z0-9_]+(?:/[A-Za-z0-9_$]+)+)(?=\x00)')
    found = set()
    def scan(b): found.update(m.group(1).decode().replace('/', '.') for m in pat.finditer(b))
    for j in cp:
        try:
            with zipfile.ZipFile(j) as z:
                for n in z.namelist():
                    if n.endswith(('.dylib', '.jnilib', '.so', '.dll')): scan(z.read(n))
        except (zipfile.BadZipFile, OSError): pass
    for top, _, files in os.walk(folder):
        for f in files:
            if f.endswith(('.dylib', '.jnilib', '.so')):
                try: scan(open(os.path.join(top, f), 'rb').read())
                except OSError: pass
    return sorted(found)


# AWT and Swing on macOS (Liberica NIK Full builds them into the image). Two things the java launcher does for a
# desktop program that a native image does not:
#  1. AppKit runs on the process's first thread. libjli (java_md_macosx.m) starts the Java main on a second thread and
#     parks the first one in a CFRunLoop; AWT then asks that run loop to start [NSApp run] (AWTStarter). A native
#     image runs main on the first thread, so AWT's request to the first thread waits for a run loop that never runs
#     and no window opens. The launcher below does what libjli does, through a small JNI library beside the program.
#     It checks pthread_main_np first: a kit that already moves main off the first thread is left alone.
#  2. Classes the AWT/Swing natives and Swing's look-and-feel tables reach by name. Swing makes each component's UI
#     delegate from a class name in UIDefaults (javax.swing.plaf.metal.MetalButtonUI, com.apple.laf.AquaButtonUI) and
#     the macOS natives call back into sun.lwawt.macosx, sun.java2d, sun.font and java.awt through JNI. Those
#     packages are read from the kit's own runtime image (bin/jimage) and registered, so the list matches the kit.
AWT_REFLECT = ('javax/swing/plaf/basic/', 'javax/swing/plaf/metal/', 'com/apple/laf/', 'sun/swing/', 'javax/swing/border/',
               'javax/swing/plaf/', 'sun/lwawt/', 'sun/java2d/', 'sun/font/', 'sun/awt/', 'apple/laf/', 'com/apple/eawt/',
               'java/awt/datatransfer/', 'sun/datatransfer/')
# the clipboard's flavors name their representation classes by text ("class=java.lang.String") and DataFlavor finds
# them with Class.forName: the java.base ones the system flavor map uses, registered with the AWT classes
FLAVOR_CLASSES = ('java.lang.String', 'java.io.Reader', 'java.io.InputStream', 'java.nio.CharBuffer', 'java.nio.ByteBuffer', '[C', '[B',
                  'java.util.List', 'java.io.File', 'java.net.URL', 'java.net.URI')
AWT_JNI = ('sun/lwawt/', 'sun/java2d/', 'sun/font/', 'sun/awt/', 'java/awt/', 'apple/laf/', 'com/apple/laf/', 'com/apple/eawt/')

LAUNCH_C = r"""/* first-thread helper for a native-image AWT program (what libjli does for java on macOS) */
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <objc/runtime.h>
#import <AppKit/AppKit.h>
JNIEXPORT jboolean JNICALL Java_daisy_Launch_onFirstThread(JNIEnv *e, jclass c) { (void)e; (void)c; return pthread_main_np() == 1; }
static void idle(CFRunLoopTimerRef t, void *i) { (void)t; (void)i; }
/* Test drive, only when DAISY_TEST_DRIVE names a folder (tests/java/swingapp.sh sets it; a user's launch never does):
   it answers the system's file panels the way a user would, from the first thread, in every run loop mode (a panel
   runs modal): a save panel is pointed at panel-save.txt in that folder and answered OK, an open panel Cancel, a
   panel still up 4 s after its answer is aborted and said. When the program creates daisy-drive-quit in its home (the container's,
   sandboxed) it is sent the Quit command, [NSApp terminate:], the path Cmd-Q and the app menu's Quit take. */
static const char *drive_dir;
static void *drive_panel; static double drive_seen, drive_answered; static int drive_n, drive_quit;
/* a system file panel, in-process or the sandbox's remote one (its class name says which kind) */
static int drive_is_panel(NSWindow *w) {
    const char *n = object_getClassName(w);
    return [w isKindOfClass:[NSSavePanel class]] || strstr(n, "SavePanel") || strstr(n, "OpenPanel");
}
static int drive_is_open(NSWindow *w) { return [w isKindOfClass:[NSOpenPanel class]] || strstr(object_getClassName(w), "OpenPanel") != NULL; }
/* every call into a panel is checked and guarded: a test hook must never end the program. On macOS 27 the system
   panels are remote (another process draws them) even without the sandbox, and -ok: and -cancel: throw "not
   implemented" (an NSGenericException from -[NSSavePanel ok:] ends the program). A panel is answered as its buttons
   end it: the modal session stopped with OK or Cancel; stopModalWithCode: takes effect after the next event, so one
   is posted. */
static void drive_call(NSWindow *w, SEL s, id arg) {
    if (![w respondsToSelector:s]) { fprintf(stderr, "daisy-drive: the panel has no %s\n", sel_getName(s)); return; }
    @try { [w performSelector:s withObject:arg]; }
    @catch (NSException *x) { fprintf(stderr, "daisy-drive: %s threw %s\n", sel_getName(s), [[x reason] UTF8String] ?: "?"); }
}
static void drive_end(NSInteger code) {
    @try {
        [NSApp stopModalWithCode:code];
        [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint modifierFlags:0 timestamp:0
                                        windowNumber:0 context:nil subtype:0 data1:0 data2:0] atStart:YES];
    } @catch (NSException *x) { fprintf(stderr, "daisy-drive: ending the panel threw %s\n", [[x reason] UTF8String] ?: "?"); }
}
static void drive(CFRunLoopTimerRef t, void *i) {
    (void)t; (void)i;
    @autoreleasepool { @try {
        double now = CFAbsoluteTimeGetCurrent();
        NSWindow *w = [NSApp modalWindow];
        if (w && (void *)w != drive_panel) {
            drive_panel = (void *)w; drive_seen = now; drive_answered = 0; drive_n++;
            fprintf(stderr, "daisy-drive: modal %d %s %s\n", drive_n, object_getClassName(w),
                    drive_is_panel(w) ? "(a system file panel)" : "(not a file panel, left alone)");
        } else if (w && drive_is_panel(w) && !drive_answered && now - drive_seen > 1.0) {
            drive_answered = now;
            if (drive_is_open(w)) { fprintf(stderr, "daisy-drive: open panel answered Cancel\n"); drive_end(NSModalResponseCancel); }
            else {
                drive_call(w, @selector(setDirectoryURL:), [NSURL fileURLWithPath:[NSString stringWithUTF8String:drive_dir] isDirectory:YES]);
                drive_call(w, @selector(setNameFieldStringValue:), @"panel-save.txt");
                NSURL *u = nil;
                @try { if ([w respondsToSelector:@selector(URL)]) u = [(NSSavePanel *)w URL]; } @catch (NSException *x) { u = nil; }
                fprintf(stderr, "daisy-drive: save panel answered OK with panel-save.txt (the panel's URL now %s)\n", u ? [[u path] UTF8String] : "(none)");
                drive_end(NSModalResponseOK);
            }
        } else if (w && drive_answered && now - drive_answered > 4.0) {
            fprintf(stderr, "daisy-drive: panel %s did not close on its answer, aborted\n", object_getClassName(w));
            drive_answered = now;
            @try { [NSApp abortModal]; } @catch (NSException *x) { fprintf(stderr, "daisy-drive: abortModal threw\n"); }
        }
        const char *h = getenv("HOME"); char q[1024];
        if (!drive_quit && h && snprintf(q, sizeof q, "%s/daisy-drive-quit", h) < (int)sizeof q && access(q, F_OK) == 0) {
            drive_quit = 1; unlink(q); fprintf(stderr, "daisy-drive: Quit sent ([NSApp terminate:])\n"); [NSApp terminate:nil];
        }
    } @catch (NSException *x) { fprintf(stderr, "daisy-drive: the drive threw %s (the program goes on)\n", [[x reason] UTF8String] ?: "?"); } }
}
/* the drive starts when this library loads, on the first thread's run loop whoever runs it: the program's
   main does not start on the first thread (the kit runs AppKit there itself), so park() may never be called, and a
   drive started in park() would never run (the first panel left open until the program's watchdog) */
__attribute__((constructor)) static void drive_start(void) {
    drive_dir = getenv("DAISY_TEST_DRIVE");
    if (!drive_dir || !*drive_dir) return;
    CFRunLoopTimerRef d = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 0.25, 0.25, 0, 0, drive, NULL);
    CFRunLoopAddTimer(CFRunLoopGetMain(), d, kCFRunLoopCommonModes); CFRelease(d);
    fprintf(stderr, "daisy-drive: on (%s), loaded on the %s thread\n", drive_dir, pthread_main_np() == 1 ? "first" : "program's");
}
/* a run loop with nothing in it returns at once; a far-off timer keeps it running, as libjli's ParkEventLoop does.
   AWT's request to start [NSApp run] arrives here and NSApp's loop then owns this thread. */
JNIEXPORT void JNICALL Java_daisy_Launch_park(JNIEnv *e, jclass c) {
    (void)e; (void)c;
    CFRunLoopTimerRef t = CFRunLoopTimerCreate(NULL, 1.0e20, 0.0, 0, 0, idle, NULL);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), t, kCFRunLoopDefaultMode); CFRelease(t);
    fprintf(stderr, "%s", (drive_dir && *drive_dir) ? "daisy-drive: the first thread is parked by the launcher\n" : "");
    for (;;) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0e20, false);
}
"""


JAVA_NAME = re.compile(r'[A-Za-z_$][A-Za-z0-9_$]{0,255}(\.[A-Za-z_$][A-Za-z0-9_$]{0,255}){0,63}')


def java_class_name(n):
    """the manifest's Main-Class as a Java name, or None: it is the jar's text and is written into Java source and given
    to native-image, so anything but a dotted name (a quote, a semicolon, a \\u escape javac turns into a newline) is
    refused, never written"""
    n = (n or '').strip().replace('/', '.')
    return n if JAVA_NAME.fullmatch(n) else None


def launch_java(main_cls, awt):
    """daisy.Launch: java.home set (a native image has none), then the program's main; for an AWT program, main on a
    second thread named "main" while the first thread runs AppKit's run loop. When main returns the program ends the way
    the java launcher's DestroyJavaVM ends it: once every other non-daemon thread (Swing's event thread) has ended.
    The program's main is called by reflection: a main class in the unnamed package cannot be named from package
    daisy (javac: "cannot find symbol"), and many programs put theirs there. Its own exceptions come through unwrapped,
    as the java launcher shows them. main_cls is already a checked Java name (java_class_name)."""
    lit = json.dumps(main_cls)      # a Java string literal: the name is ASCII letters, digits, _ $ and dots
    s = ('package daisy;\npublic final class Launch {\n'
         '  static void runMain(String[] a) throws Throwable {\n'
         f'    java.lang.reflect.Method m = Class.forName({lit}, true, Launch.class.getClassLoader()).getMethod("main", String[].class);\n'
         '    m.setAccessible(true);   /* a public main in a class that is not public itself */\n'
         '    try { m.invoke(null, (Object) a); }\n'
         '    catch (java.lang.reflect.InvocationTargetException e) { throw e.getCause() != null ? e.getCause() : e; }\n'
         '  }\n'
         '  static String dir() {\n'
         '    String exe = ProcessHandle.current().info().command().orElse(null);\n'
         '    java.io.File d = exe == null ? new java.io.File(".").getAbsoluteFile() : new java.io.File(exe).getAbsoluteFile().getParentFile();\n'
         '    return d.getPath();\n  }\n')
    if awt:
        s += ('  static native boolean onFirstThread();\n  static native void park();\n'
              '  static void waitOthers(Thread first) {\n'
              '    for (;;) {\n'
              '      ThreadGroup g = Thread.currentThread().getThreadGroup(); while (g.getParent() != null) g = g.getParent();\n'
              '      Thread[] all = new Thread[g.activeCount() + 16]; int n = g.enumerate(all, true); Thread w = null;\n'
              '      for (int i = 0; i < n; i++) if (all[i] != Thread.currentThread() && all[i] != first && !all[i].isDaemon() && all[i].isAlive()) { w = all[i]; break; }\n'
              '      if (w == null) return;\n'
              '      try { w.join(); } catch (InterruptedException x) { return; }\n    }\n  }\n')
    s += ('  public static void main(String[] a) throws Throwable {\n'
          '    if (System.getProperty("java.home") == null) System.setProperty("java.home", dir());\n'
          # in the App Sandbox (DAISY's default) the account's real home is closed: a program keeping its settings under
          # user.home (~/.program) gets the container's home instead, which HOME names there, as a Mac app's would
          '    if (System.getenv("APP_SANDBOX_CONTAINER_ID") != null && System.getenv("HOME") != null) System.setProperty("user.home", System.getenv("HOME"));\n')
    # LWJGL loads from org.lwjgl.librarypath when its natives are not among the image's resources; libGDX is told its
    # libraries are loaded once they are (see mac_natives)
    s += ('    if (System.getProperty("org.lwjgl.librarypath") == null) System.setProperty("org.lwjgl.librarypath", dir());\n'
          '    java.io.File[] gl = new java.io.File(dir()).listFiles((d, f) -> f.startsWith("libgdx") && f.endsWith(".dylib"));\n'
          '    if (gl != null && gl.length > 0) try {\n'
          '      java.lang.reflect.Method set = Class.forName("com.badlogic.gdx.utils.SharedLibraryLoader").getDeclaredMethod("setLoaded", String.class);\n'
          '      set.setAccessible(true);\n'
          '      for (java.io.File f : gl) { System.load(f.getPath()); set.invoke(null, f.getName().replaceFirst("^lib", "").replaceFirst("(arm)?64\\\\.dylib$", "")); }\n'
          '    } catch (Throwable x) { System.err.println("daisy: libGDX natives not preloaded (" + x + ")"); }\n')
    if awt:
        s += ('    boolean park = false;\n'
              '    try { System.load(new java.io.File(dir(), "libdaisylaunch.dylib").getPath()); park = onFirstThread(); }\n'
              '    catch (Throwable x) { System.err.println("daisy: no first-thread helper (" + x + "); AppKit may not start"); }\n'
              '    if (park) {\n'
              '      final Thread first = Thread.currentThread();\n'
              '      Thread t = new Thread(() -> {\n'
              '        int rc = 0;\n'
              '        try { runMain(a); }\n'
              '        catch (Throwable x) { System.err.print("Exception in thread \\"main\\" "); x.printStackTrace(); rc = 1; }\n'
              '        waitOthers(first); System.exit(rc);\n'
              '      }, "main");\n'
              '      t.start(); park(); return;\n    }\n')
    s += '    runMain(a);\n  }\n}\n'
    return s


def awt_jdk_classes(home):
    """(reflection, jni) class names of the kit's java.desktop packages AWT/Swing reach by name, from its runtime image;
    None when the kit has no jimage tool or image (UNKNOWN, said by the caller, never an empty list taken as fine)"""
    ji, mods = os.path.join(home, 'bin', 'jimage'), os.path.join(home, 'lib', 'modules')
    if not (os.path.exists(ji) and os.path.exists(mods)): return None
    r = subprocess.run([ji, 'list', mods], capture_output=True, text=True)
    if r.returncode: return None
    return split_awt(r.stdout)


def awt_bundles(listing):
    """the resource bundles java.desktop holds (sun.awt.resources.awtosx, the look and feels' basic/metal/aqua/synth,
    accessibility, printing): a class or .properties file right in a "resources" package, its locale suffix
    (_de, _zh_CN) taken off. Native Image includes a bundle only when told at build time; AWT looks them up when a
    window opens (Toolkit.getProperty: "Resource bundle lookup must be loaded during native image generation")."""
    out, mod = set(), None
    for l in listing.splitlines():
        if l.startswith('Module: '): mod = l[8:].strip(); continue
        n = l.strip()
        if mod != 'java.desktop' or not n.endswith(('.class', '.properties')): continue
        d, _, f = n.rpartition('/')
        if not d.endswith('/resources') or '$' in f: continue
        base = re.sub(r'(_[a-z]{2,3}(_[A-Z]{2})?)?\.(class|properties)$', '', f)
        if re.fullmatch(r'[A-Za-z][A-Za-z0-9]*', base): out.add(d.replace('/', '.') + '.' + base)
    return sorted(out)


def awt_bundles_of(home):
    """awt_bundles of the kit's runtime image, or None when it cannot be listed"""
    ji, mods = os.path.join(home, 'bin', 'jimage'), os.path.join(home, 'lib', 'modules')
    if not (os.path.exists(ji) and os.path.exists(mods)): return None
    r = subprocess.run([ji, 'list', mods], capture_output=True, text=True)
    return None if r.returncode else awt_bundles(r.stdout)


def jni_mangle(s):
    """a name as the JNI specification writes it in a native method's symbol (_1 for _, _2 for ;, _3 for [, _0xxxx for
    any other character outside [A-Za-z0-9], _ for / and .)"""
    out = []
    for ch in s:
        if ch in './': out.append('_')
        elif ch == '_': out.append('_1')
        elif ch == ';': out.append('_2')
        elif ch == '[': out.append('_3')
        elif ch.isascii() and ch.isalnum(): out.append(ch)
        else: out.append('_0%04x' % ord(ch))
    return ''.join(out)


def class_natives(data):
    """[(name, descriptor)] of the native methods a class file declares (ACC_NATIVE), or None when it does not parse"""
    import struct as st
    try:
        if data[:4] != b'\xca\xfe\xba\xbe': return None
        n = st.unpack_from('>H', data, 8)[0]; o = 10; utf = {}; k = 1
        while k < n:
            tag = data[o]
            if tag == 1:
                ln = st.unpack_from('>H', data, o + 1)[0]; utf[k] = data[o + 3:o + 3 + ln].decode('utf-8', 'replace'); o += 3 + ln
            elif tag in (3, 4, 9, 10, 11, 12, 17, 18): o += 5
            elif tag in (5, 6): o += 9; k += 1           # a long or double takes two entries
            elif tag in (7, 8, 16, 19, 20): o += 3
            elif tag == 15: o += 4
            else: return None
            k += 1
        o += 6                                           # access, this, super
        o += 2 + 2 * st.unpack_from('>H', data, o)[0]    # interfaces
        def members(o, keep):
            cnt = st.unpack_from('>H', data, o)[0]; o += 2; out = []
            for _ in range(cnt):
                acc, ni, di, na = st.unpack_from('>HHHH', data, o); o += 8
                for _ in range(na): o += 6 + st.unpack_from('>I', data, o + 2)[0]
                if keep and acc & 0x0100: out.append((utf.get(ni, ''), utf.get(di, '')))
            return o, out
        o, _ = members(o, False)                         # fields
        _, nat = members(o, True)
        return nat
    except (IndexError, st.error):
        return None


def natives_linked(cls, natives, syms):
    """every native method of cls has its symbol among syms (the short name, or the long one with its argument types)"""
    base = 'Java_' + jni_mangle(cls) + '_'
    for name, desc in natives:
        short = base + jni_mangle(name)
        if short not in syms and short + '__' + jni_mangle(desc[1:desc.index(')')]) not in syms: return False
    return True


def kit_static_jni(home):
    """the Java_* symbols the kit's static libraries define (lib/static/<platform>/*.a: what native-image links for the
    JDK's own native methods), or None when there are none or nm cannot read them"""
    import glob
    archives = glob.glob(os.path.join(glob.escape(home), 'lib', 'static', '*', '*.a'))
    if not archives: return None
    r = subprocess.run(['/usr/bin/nm', '-gjU'] + archives, capture_output=True, text=True)
    if r.returncode and not r.stdout: return None
    return {ln.strip().lstrip('_') if ln.strip().startswith('_Java_') else ln.strip() for ln in r.stdout.splitlines() if 'Java_' in ln}


def awt_linkable(home, classes, work):
    """(kept, dropped): of these java.desktop and java.datatransfer classes, the ones native-image can link once they are registered: no
    native method, or every one defined in the kit's static libraries. Registering a class makes its native methods
    reachable, and a JDK library's natives are linked statically (an Intel Mac's link stopped on SplashScreen and
    CInputMethod, whose libraries the kit does not link). None when the kit's archives or classes cannot be read."""
    syms = kit_static_jni(home)
    if syms is None: return None
    ji, mods = os.path.join(home, 'bin', 'jimage'), os.path.join(home, 'lib', 'modules')
    out = os.path.join(work, 'jimage'); shutil.rmtree(out, ignore_errors=True)
    r = subprocess.run([ji, 'extract', '--dir', out, '--include', 'regex:/java\\.(desktop|datatransfer)/.*', mods], capture_output=True, text=True)
    if r.returncode:
        r = subprocess.run([ji, 'extract', '--dir', out, mods], capture_output=True, text=True)
        if r.returncode: return None
    kept, dropped = [], []
    for c in classes:
        nat = None   # the class's module: java.desktop, or java.datatransfer (the clipboard's classes)
        for m in ('java.desktop', 'java.datatransfer'):
            try: nat = class_natives(open(os.path.join(out, m, *c.split('.')) + '.class', 'rb').read()); break
            except OSError: pass
        if nat is None: dropped.append(c); continue               # not read: not registered (said, never guessed)
        (kept if not nat or natives_linked(c, nat, syms) else dropped).append(c)
    return kept, dropped


# JDK natives the kit does not link, but its own AWT support makes reachable (SplashScreen's and
# Cursor.finalizeImpl). (class, method) -> what the stub does: 'zero' returns 0 / null / false of the method's type (the
# SplashScreen natives: _getInstance gives 0, so SplashScreen.getSplashScreen() says there is no splash screen, as on a
# system with no splash image, and nothing else of it is ever called), 'noop' returns nothing (Cursor.finalizeImpl frees
# a cursor's native data, which on macOS is never set: LWCToolkit keeps its cursors as NSCursor in CCursorManager, so
# there is nothing to free). Any other missing native gets a stub that throws UnsatisfiedLinkError naming the method,
# so a program that really calls it stops by name, never silently.
JNI_SAFE = {('java.awt.SplashScreen', None): 'zero', ('java.awt.Cursor', 'finalizeImpl'): 'noop'}


def undefined_jni(text):
    """the Java_* symbols a failed link names as undefined (ld64: "_Java_x", referenced from; the newer linker: _Java_x,
    referenced from)"""
    k = text.find('ndefined symbols')
    return sorted(set(re.findall(r'(?<![A-Za-z0-9_])_(Java_[A-Za-z0-9_]+)', text[k:]))) if k >= 0 else []


def jni_index(classes_dir):
    """symbol -> (class, method, descriptor) for every native method of the class files below classes_dir (a module's
    folder extracted by jimage): the short and the overloaded long JNI names"""
    idx = {}
    for top, _, fs in os.walk(classes_dir):
        for f in fs:
            if not f.endswith('.class'): continue
            p = os.path.join(top, f); c = os.path.relpath(p, classes_dir)[:-6].replace(os.sep, '.')
            try: nat = class_natives(open(p, 'rb').read())
            except OSError: continue
            for name, desc in nat or []:
                short = 'Java_' + jni_mangle(c) + '_' + jni_mangle(name)
                idx.setdefault(short, (c, name, desc)); idx[short + '__' + jni_mangle(desc[1:desc.index(')')])] = (c, name, desc)
    return idx


def jni_stubs_c(symbols, idx):
    """(C source, [(symbol, what)]) of a stub for each missing native: JNI_SAFE's answer typed by the method's own return
    type, else an UnsatisfiedLinkError naming the method (its return value is never read: the exception is pending)"""
    ct = {'V': 'void', 'Z': 'jboolean', 'B': 'jbyte', 'C': 'jchar', 'S': 'jshort', 'I': 'jint', 'J': 'jlong', 'F': 'jfloat', 'D': 'jdouble'}
    out = ['/* generated by tools/java2mac.py: the JDK natives this kit does not link (see JNI_SAFE there) */', '#include <jni.h>']
    done = []
    for sym in symbols:
        if not re.fullmatch(r'Java_[A-Za-z0-9_]+', sym): continue          # a linker message, not trusted as C
        c, m, desc = idx.get(sym, (None, None, None))
        what = JNI_SAFE.get((c, m)) or JNI_SAFE.get((c, None)) if c else None
        if what:
            r = desc[desc.index(')') + 1:]; rt = ct.get(r[0], 'jobject')
            body = '' if rt == 'void' else ' return 0;'
            out.append(f'JNIEXPORT {rt} JNICALL {sym}(JNIEnv *env, void *self) {{ (void)env; (void)self;{body} }}')
            done.append((sym, f'{c}.{m}: ' + ('nothing' if what == 'noop' or rt == 'void' else 'returns 0')))
        else:
            who = f'{c}.{m}{desc}' if c else sym
            msg = json.dumps(f'{who}: a JDK native this Mac build does not carry')
            out.append(f'JNIEXPORT void JNICALL {sym}(JNIEnv *env, void *self) {{ (void)self; '
                       f'jclass e = (*env)->FindClass(env, "java/lang/UnsatisfiedLinkError"); if (e) (*env)->ThrowNew(env, e, {msg}); }}')
            done.append((sym, f'{who}: throws UnsatisfiedLinkError'))
    return '\n'.join(out) + '\n', done


def split_awt(listing):
    """jimage list output -> (reflection, jni) class names in java.desktop under AWT_REFLECT / AWT_JNI"""
    refl, jni, mod = [], [], None
    for l in listing.splitlines():
        if l.startswith('Module: '): mod = l[8:].strip(); continue
        n = l.strip()
        if mod not in ('java.desktop', 'java.datatransfer') or not n.endswith('.class') or n.endswith(('module-info.class', 'package-info.class')): continue
        c = n[:-6].replace('/', '.')
        if n.startswith(AWT_REFLECT): refl.append(c)
        if n.startswith(AWT_JNI): jni.append(c)
    return refl, jni


# JFileChooser on the system's own open and save panels (AWT programs). Swing draws its chooser itself and lists folders
# through java.io, which the App Sandbox (DAISY's default) closes outside the app's container, and only the system's
# panels hand a sandboxed app the file the user picks. A native-image substitution of JFileChooser.showDialog shows
# java.awt.FileDialog (NSOpenPanel, NSSavePanel) instead: open or save, folders (apple.awt.fileDialogForDirectories),
# several files, the chooser's filter for opening, its current folder and file; the answer goes back into the
# chooser (setSelectedFile(s), setCurrentDirectory) as Swing's own would. A chooser's accessory panel is not shown.
NATIVE_CHOOSER = r"""package daisy;
import java.awt.*;
import java.io.File;
import javax.swing.*;
public final class NativeChooser {
  public static int show(JFileChooser fc, Component parent, String approve) {
    Window w = parent == null ? null : parent instanceof Window ? (Window) parent : SwingUtilities.getWindowAncestor(parent);
    boolean save = fc.getDialogType() == JFileChooser.SAVE_DIALOG;
    String title = fc.getDialogTitle();
    if (title == null) title = approve != null ? approve : save ? UIManager.getString("FileChooser.saveDialogTitleText") : UIManager.getString("FileChooser.openDialogTitleText");
    int mode = save ? FileDialog.SAVE : FileDialog.LOAD;
    FileDialog d = w instanceof Dialog ? new FileDialog((Dialog) w, title, mode) : new FileDialog(w instanceof Frame ? (Frame) w : (Frame) null, title, mode);
    boolean dirs = fc.getFileSelectionMode() == JFileChooser.DIRECTORIES_ONLY;
    String prev = System.getProperty("apple.awt.fileDialogForDirectories");
    if (dirs) System.setProperty("apple.awt.fileDialogForDirectories", "true");
    try {
      File cur = fc.getCurrentDirectory();
      if (cur != null) d.setDirectory(cur.getPath());
      File sel = fc.getSelectedFile();
      if (sel != null) { if (sel.getParent() != null) d.setDirectory(sel.getParent()); d.setFile(sel.getName()); }
      d.setMultipleMode(fc.isMultiSelectionEnabled() && !save);
      final javax.swing.filechooser.FileFilter ff = fc.getFileFilter();
      if (!save && ff != null && ff != fc.getAcceptAllFileFilter()) d.setFilenameFilter((dir, name) -> ff.accept(new File(dir, name)));
      d.setVisible(true);
      File[] files = d.getFiles();
      // the whole-app test only (tests/java/swingapp.sh sets DAISY_TEST_DRIVE; a user's launch never does): on macOS 27
      // the system panel is remote and takes its folder and name only from a person, so a save panel answered by code
      // gives back its default file. The panel's own answer is kept for the test to report; the test's file is
      // returned, so the program's save, save-again and open paths still run on it.
      String drive = System.getenv("DAISY_TEST_DRIVE");
      if (drive != null && !drive.isEmpty()) {
        String got = files == null || files.length == 0 ? "none" : files[0].getPath();
        System.setProperty("daisy.drive.panelAnswer", got);
        if (save) {
          File want = new File(drive, "panel-save.txt");
          System.err.println("daisy-drive: the save panel answered " + got + "; the test takes " + want);
          files = new File[] { want };
        }
      }
      if (files == null || files.length == 0) return JFileChooser.CANCEL_OPTION;
      if (fc.isMultiSelectionEnabled()) fc.setSelectedFiles(files);
      fc.setSelectedFile(files[0]);
      if (files[0].getParentFile() != null) fc.setCurrentDirectory(files[0].getParentFile());
      return JFileChooser.APPROVE_OPTION;
    } finally {
      if (dirs) { if (prev == null) System.clearProperty("apple.awt.fileDialogForDirectories"); else System.setProperty("apple.awt.fileDialogForDirectories", prev); }
      d.dispose();
    }
  }
}
"""
NATIVE_CHOOSER_SUB = r"""package daisy;
import com.oracle.svm.core.annotate.Substitute;
import com.oracle.svm.core.annotate.TargetClass;
import java.awt.Component;
import javax.swing.JFileChooser;
@TargetClass(className = "javax.swing.JFileChooser")
final class Target_javax_swing_JFileChooser {
  @Substitute
  public int showDialog(Component parent, String approveButtonText) {
    return NativeChooser.show((JFileChooser) (Object) this, parent, approveButtonText);
  }
}
"""


def native_chooser(home, work):
    """the jar of NATIVE_CHOOSER and its substitution, compiled against the kit's svm.jar; None (said) when it cannot be"""
    svm = os.path.join(home, 'lib', 'svm', 'builder', 'svm.jar')
    d = os.path.join(work, 'chooser'); shutil.rmtree(d, ignore_errors=True); os.makedirs(os.path.join(d, 'src', 'daisy'))
    open(os.path.join(d, 'src', 'daisy', 'NativeChooser.java'), 'w').write(NATIVE_CHOOSER)
    open(os.path.join(d, 'src', 'daisy', 'Target_javax_swing_JFileChooser.java'), 'w').write(NATIVE_CHOOSER_SUB)
    if not os.path.exists(svm): print(f'java2mac: UNKNOWN: no {svm}: JFileChooser keeps Swing\'s own (it lists nothing outside the sandbox)'); return None
    r = subprocess.run([os.path.join(home, 'bin/javac'), '-nowarn', '-cp', svm, '-d', os.path.join(d, 'cls'),
                        os.path.join(d, 'src', 'daisy', 'NativeChooser.java'), os.path.join(d, 'src', 'daisy', 'Target_javax_swing_JFileChooser.java')],
                       capture_output=True, text=True)
    if r.returncode: print('java2mac: the native file chooser did not compile (JFileChooser keeps Swing\'s own): ' + r.stderr.strip()[-400:]); return None
    j = os.path.join(d, 'daisy-chooser.jar')
    subprocess.run([os.path.join(home, 'bin/jar'), 'cf', j, '-C', os.path.join(d, 'cls'), '.'], check=True)
    return j


# A converted Java program is its app's own executable: the App Sandbox (DAISY's default) starts only a bundle's main
# executable, and the shell script that used to run the program from MacOS/ after a cd had the sandbox stop it at
# launch (libsystem_secinit trap, measured on a sandboxed test bundle: script main + program beside it = SIGTRAP; the
# program as CFBundleExecutable = runs, container named by the bundle id). The program instead moves itself to the
# folder its files are in before Java starts (a constructor linked into the image), as a program's own folder is its
# working folder on Windows and Linux: <its DAISY folder>/data, named by Contents/Resources/daisy-root (convert.sh),
# where it may write as it does beside its jar on Windows (a game's local saves: the app in /Applications is not
# writable, and the sandbox allows the DAISY folder); else Contents/Resources/root (an app converted before that).
# Outside an app bundle, or with neither folder, nothing changes.
CWD_C = r"""#include <limits.h>
#include <mach-o/dyld.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>
__attribute__((constructor, used)) static void daisy_app_cwd(void) {
    char p[PATH_MAX], r[PATH_MAX], f[PATH_MAX + 32], d[PATH_MAX]; uint32_t n = sizeof p;
    const char *m = "/Contents/MacOS";
    if (_NSGetExecutablePath(p, &n) != 0 || !realpath(p, r)) return;
    char *s = strrchr(r, '/'); if (!s) return; *s = 0;
    size_t l = strlen(r), ml = strlen(m);
    if (l < ml || strcmp(r + l - ml, m) != 0) return;
    r[l - strlen("/MacOS")] = 0;                                   /* .../X.app/Contents */
    snprintf(f, sizeof f, "%s/Resources/daisy-root", r);
    FILE *h = fopen(f, "r");
    if (h) {
        if (fgets(d, (int)sizeof d - 8, h)) {
            d[strcspn(d, "\r\n")] = 0;
            if (d[0] == '/') { strcat(d, "/data"); if (chdir(d) == 0) { fclose(h); return; } }
        }
        fclose(h);
    }
    snprintf(f, sizeof f, "%s/Resources/root", r);
    if (chdir(f) != 0) return;
}
"""


def cwd_obj(work):
    """CWD_C compiled for this Mac, the object's path; None (said) when it does not compile"""
    src, o = os.path.join(work, 'daisycwd.c'), os.path.join(work, 'daisycwd.o')
    open(src, 'w').write(CWD_C)
    cmd = ['/usr/bin/clang', '-c', '-O2', src, '-o', o]
    if os.environ.get('SDKROOT'): cmd[1:1] = ['-isysroot', os.environ['SDKROOT']]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode: print('java2mac: the working-folder step did not compile (in an app the program starts in /): ' + r.stderr.strip()[-300:]); return None
    return o


def launch_lib(home, work, out):
    """libdaisylaunch.dylib (LAUNCH_C) beside the program, built with the Mac's clang against the kit's jni.h"""
    src = os.path.join(work, 'daisylaunch.m'); open(src, 'w').write(LAUNCH_C)
    inc = os.path.join(home, 'include')
    cmd = ['/usr/bin/clang', '-dynamiclib', '-O2', '-I', inc, '-I', os.path.join(inc, 'darwin'), src, '-framework', 'CoreFoundation', '-framework', 'AppKit',
           '-install_name', '@loader_path/libdaisylaunch.dylib', '-o', os.path.join(out, 'libdaisylaunch.dylib')]
    if os.environ.get('SDKROOT'): cmd[1:1] = ['-isysroot', os.environ['SDKROOT']]
    r = subprocess.run(cmd, capture_output=True, text=True)
    return None if r.returncode == 0 else (r.stderr.strip()[-400:] or f'clang {r.returncode}')


def selftest():
    import tempfile
    T = tempfile.mkdtemp(prefix='java2mac-selftest.'); bad = []
    def arm(name, ok, got=''):
        print(('ok    ' if ok else 'FAIL  ') + name + ('' if ok else f'   [{got}]'))
        if not ok: bad.append(name)
    def jar(p, mf, files=()):
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with zipfile.ZipFile(p, 'w') as z:
            z.writestr('META-INF/MANIFEST.MF', mf)
            for n in files: z.writestr(n, b'x')
        return p
    try:
        g = os.path.join(T, 'Game')
        j = jar(os.path.join(g, 'game.jar'), 'Manifest-Version: 1.0\r\nMain-Class: com.ex.Ga\r\n me\r\nClass-Path: lib/lwjgl-3.3.3.jar lib/lwjgl-glfw-3.3.3.jar\r\n',
                ['com/ex/Game.class', 'com/ex/Game$1.class', 'libarc64.so', 'libarc64.dylib', 'libsteam.so'])
        jar(os.path.join(g, 'lib/lwjgl-3.3.3.jar'), 'Manifest-Version: 1.0\n', ['org/lwjgl/Version.class'])
        jar(os.path.join(g, 'lib/lwjgl-glfw-3.3.3.jar'), 'Manifest-Version: 1.0\n')
        jar(os.path.join(g, 'jre/lib/rt.jar'), 'Manifest-Version: 1.0\n')
        open(os.path.join(g, 'libfmod.so'), 'wb').write(b'\x7fELF')
        cp, m = classpath(g, j)
        arm('Main-Class read across a continuation line', m == 'com.ex.Game', m)
        arm('the classpath: the jar, its Class-Path, never the bundled runtime',
            [os.path.relpath(x, g) for x in cp] == ['game.jar', 'lib/lwjgl-3.3.3.jar', 'lib/lwjgl-glfw-3.3.3.jar'], cp)
        os.makedirs(os.path.join(g, 'jre', 'bin'), exist_ok=True); open(os.path.join(g, 'jre', 'bin', 'java'), 'w').close()
        os.makedirs(os.path.join(g, 'runtime'), exist_ok=True); jar(os.path.join(g, 'runtime', 'engine.jar'), 'Manifest-Version: 1.0\n')
        cp2, _ = classpath(g, j)
        arm('a bundled runtime is left out by what it holds, a game folder named runtime/ is kept',
            runtimes(g) == ['jre'] and any(x.endswith('runtime/engine.jar') for x in cp2), (runtimes(g), cp2))
        arm('LWJGL modules and their version from the jar names', lwjgl(cp) == {'lwjgl': '3.3.3', 'lwjgl-glfw': '3.3.3'}, lwjgl(cp))
        nat = natives(g)
        arm('native libraries without a Mac build are listed; one with a .dylib beside it is not',
            sorted(nat) == ['game.jar!libsteam.so', 'libfmod.so'], nat)
        n = reflect_config(cp, [j], os.path.join(T, 'r.json'))
        arm("every class of the program's own jars is registered for reflection", n == 2 and 'com.ex.Game$1' in open(os.path.join(T, 'r.json')).read(), n)
        rj = json.load(open(os.path.join(T, 'r.json')))
        arm('each class\'s array type is registered too (Array.newInstance)', any(e['name'] == 'com.ex.Game$1[]' for e in rj), [e['name'] for e in rj])
        nl = os.path.join(T, 'nat.jar')
        with zipfile.ZipFile(nl, 'w') as z: z.writestr('libgame64.dylib', b'\xcf\xfa\xed\xfe\0java/lang/RuntimeException\0(Ljava/lang/String;)V\0xjava/lang/Fake\0arc/util/Own\0')
        sw = os.path.join(T, 'swing.jar'); jar(sw, 'Manifest-Version: 1.0\n', [])
        with zipfile.ZipFile(sw, 'a') as z: z.writestr('app/Main.class', b'\xca\xfe\xba\xbe javax/swing/JFrame ')
        arm('a program whose classes name Swing goes to Liberica NIK Full; a game library window does not', uses_awt([sw]) and not uses_awt([nl]), (uses_awt([sw]), uses_awt([nl])))
        gm = os.path.join(T, 'game.jar'); jar(gm, 'Manifest-Version: 1.0\n', ['libSDL2.so'])
        with zipfile.ZipFile(gm, 'a') as z: z.writestr('game/Main.class', b'\xca\xfe\xba\xbe java/awt/Toolkit ')
        arm('a game that ships SDL stays on GraalVM even when a class names AWT (its window needs the first thread)', not uses_awt([gm]), uses_awt([gm]))
        lst = ('jimage: x\n\nModule: java.base\n    java/awt/Fake.class\nModule: java.desktop\n    javax/swing/plaf/metal/MetalButtonUI.class\n'
               '    sun/lwawt/macosx/CPlatformWindow.class\n    java/awt/Window.class\n    javax/swing/JButton.class\n    java/awt/package-info.class\n'
               'Module: java.datatransfer\n    java/awt/datatransfer/DataFlavor.class\n    sun/datatransfer/DataFlavorUtil.class\n')
        rf, jn = split_awt(lst)
        arm("Swing's look-and-feel delegates and the clipboard's flavor classes are registered for reflection, the macOS window natives for JNI, other modules not",
            rf == ['javax.swing.plaf.metal.MetalButtonUI', 'sun.lwawt.macosx.CPlatformWindow', 'java.awt.datatransfer.DataFlavor', 'sun.datatransfer.DataFlavorUtil']
            and jn == ['sun.lwawt.macosx.CPlatformWindow', 'java.awt.Window', 'java.awt.datatransfer.DataFlavor'], (rf, jn))
        arm('the test drive in the first-thread helper is off unless DAISY_TEST_DRIVE is set, answers save and open panels, and quits through [NSApp terminate:]',
            'getenv("DAISY_TEST_DRIVE")' in LAUNCH_C and '__attribute__((constructor)) static void drive_start' in LAUNCH_C and 'CFRunLoopGetMain()' in LAUNCH_C and 'drive_end(NSModalResponseOK)' in LAUNCH_C and 'drive_end(NSModalResponseCancel)' in LAUNCH_C
            and ' ok:nil]' not in LAUNCH_C and ' cancel:nil]' not in LAUNCH_C and '@catch' in LAUNCH_C
            and '[NSApp terminate:nil]' in LAUNCH_C and 'kCFRunLoopCommonModes' in LAUNCH_C, '')
        la, lg = launch_java('app.Main', True), launch_java('app.Main', False)
        arm('an AWT program: main runs on a second thread named main while the first thread parks in the run loop',
            'new Thread(' in la and '"main"' in la and 'park();' in la and 'onFirstThread()' in la and 'runMain(a)' in la, la[-300:])
        arm('a Main-Class that is not a Java name (code after a quote, a \\u000a escape) is refused; a dotted one, or one written '
            'with slashes, is taken', java_class_name('x"); Runtime.getRuntime().exec("y') is None and java_class_name('a.B\\u000aimport') is None
            and java_class_name('com.ex.Main') == 'com.ex.Main' and java_class_name(' com/ex/Main$1 ') == 'com.ex.Main$1', '')
        arm('a game (no AWT) keeps main on the first thread: no helper, no park (its window library wants that thread)',
            'park' not in lg and 'System.load' not in lg and 'runMain(a)' in lg, lg)
        open(os.path.join(T, 'm.json'), 'w').write('[]'); main_reflect(os.path.join(T, 'm.json'), 'Hello')
        arm('the main class\'s main(String[]) is registered for reflection', json.load(open(os.path.join(T, 'm.json'))) ==
            [{'name': 'Hello', 'methods': [{'name': 'main', 'parameterTypes': ['java.lang.String[]']}]}])
        lu = launch_java('Hello', True)
        arm('the program\'s main is called by reflection (a main class in the unnamed package, which package daisy cannot name), its exceptions unwrapped',
            'Hello.main' not in lu and 'Class.forName("Hello", true' in lu and 'getMethod("main", String[].class)' in lu and 'throw e.getCause()' in lu, lu[:400])
        arm('an AWT program without its helper library still starts (said on stderr, not swallowed)', 'daisy: no first-thread helper' in la, '')
        arm('JNI names are mangled as the specification says (_1 for _, _00024 for $, _ for .)',
            jni_mangle('java.awt.SplashScreen') + '_' + jni_mangle('_getImageJarName') == 'java_awt_SplashScreen__1getImageJarName'
            and jni_mangle('a.B$C') == 'a_B_00024C' and jni_mangle('[Ljava/lang/String;') == '_3Ljava_lang_String_2', '')
        def cls(natives, others=()):
            # a minimal class file: constant pool of UTF-8 names, no fields, the methods given (native ones flagged)
            import struct as st
            names = ['X', 'java/lang/Object'] + [x for n_, d_ in list(natives) + list(others) for x in (n_, d_)]
            cp = b''.join(b'\x01' + st.pack('>H', len(x)) + x.encode() for x in names)
            ms = list(natives) + list(others)
            body = st.pack('>H', len(ms)) + b''.join(st.pack('>HHHH', 0x0100 if k < len(natives) else 0x0001, 3 + 2 * k, 4 + 2 * k, 0) for k in range(len(ms)))
            return b'\xca\xfe\xba\xbe' + st.pack('>HHH', 0, 52, len(names) + 1) + cp + st.pack('>HHHH', 0x21, 1, 2, 0) + st.pack('>H', 0) + body + st.pack('>H', 0)
        nat = class_natives(cls([('_getInstance', '()J')], [('plain', '()V')]))
        arm('a class file\'s native methods are read (and only those)', nat == [('_getInstance', '()J')], nat)
        syms = {'Java_java_awt_Win_draw', 'Java_java_awt_Ov_f__I', 'Java_java_awt_Ov_f__J'}
        arm('a class is linkable when each native has its short or long symbol, not when one is missing (SplashScreen)',
            natives_linked('java.awt.Win', [('draw', '()V')], syms) and natives_linked('java.awt.Ov', [('f', '(I)V'), ('f', '(J)V')], syms)
            and not natives_linked('java.awt.SplashScreen', [('_getInstance', '()J')], syms) and natives_linked('java.awt.NoNat', [], syms), '')
        ld64 = 'Undefined symbols for architecture x86_64:\n  "_Java_java_awt_SplashScreen__1close", referenced from:\n      ___svm_cglobaldata_base in hello.o\n'
        newld = 'ld: Undefined symbols:\n  _Java_java_awt_Cursor_finalizeImpl, referenced from:\n      ___svm_cglobaldata_base in hello.o\n'
        arm('the undefined Java_ symbols are read from both linkers\' messages, and nothing before the undefined list',
            undefined_jni(ld64) == ['Java_java_awt_SplashScreen__1close'] and undefined_jni(newld) == ['Java_java_awt_Cursor_finalizeImpl']
            and undefined_jni('_Java_x_y in a log line, no link error') == [], (undefined_jni(ld64), undefined_jni(newld)))
        cd_ = os.path.join(T, 'mods', 'java', 'awt'); os.makedirs(cd_)
        open(os.path.join(cd_, 'SplashScreen.class'), 'wb').write(cls([('_getScaleFactor', '(J)F'), ('_getInstance', '()J'), ('_close', '(J)V'), ('_getImageFileName', '(J)Ljava/lang/String;')]))
        open(os.path.join(cd_, 'Cursor.class'), 'wb').write(cls([('finalizeImpl', '(J)V')]))
        open(os.path.join(cd_, 'Toolkit.class'), 'wb').write(cls([('initIDs', '()V')]))
        ix = jni_index(os.path.join(T, 'mods'))
        stub, how = jni_stubs_c(['Java_java_awt_SplashScreen__1getScaleFactor', 'Java_java_awt_SplashScreen__1getInstance', 'Java_java_awt_SplashScreen__1close',
                                 'Java_java_awt_SplashScreen__1getImageFileName', 'Java_java_awt_Cursor_finalizeImpl', 'Java_java_awt_Toolkit_initIDs', 'Java_x"; system("y'], ix)
        arm('SplashScreen getters return 0 of their own type (a float stays a float), close and Cursor.finalizeImpl do nothing',
            'JNIEXPORT jfloat JNICALL Java_java_awt_SplashScreen__1getScaleFactor' in stub and 'JNIEXPORT jlong JNICALL Java_java_awt_SplashScreen__1getInstance' in stub
            and 'JNIEXPORT jobject JNICALL Java_java_awt_SplashScreen__1getImageFileName' in stub and 'JNIEXPORT void JNICALL Java_java_awt_SplashScreen__1close(JNIEnv *env, void *self) { (void)env; (void)self; }' in stub
            and 'JNIEXPORT void JNICALL Java_java_awt_Cursor_finalizeImpl(JNIEnv *env, void *self) { (void)env; (void)self; }' in stub, stub)
        arm('any other missing native throws UnsatisfiedLinkError naming its method; a symbol that is not a plain name is not written',
            'Java_java_awt_Toolkit_initIDs' in stub and 'UnsatisfiedLinkError' in stub.split('Java_java_awt_Toolkit_initIDs')[1].split('\n')[0]
            and 'java.awt.Toolkit.initIDs()V' in stub and 'system(' not in stub, stub)
        jh = os.path.join(T, 'inc'); os.makedirs(os.path.join(jh, 'darwin'))
        open(os.path.join(jh, 'jni.h'), 'w').write('#define JNIEXPORT __attribute__((visibility("default")))\n#define JNICALL\ntypedef unsigned char jboolean; typedef signed char jbyte; '
            'typedef unsigned short jchar; typedef short jshort; typedef int jint; typedef long long jlong; typedef float jfloat; typedef double jdouble;\n'
            'typedef void *jobject; typedef jobject jclass; struct JNINativeInterface_; typedef const struct JNINativeInterface_ *JNIEnv;\n'
            'struct JNINativeInterface_ { jclass (*FindClass)(JNIEnv *, const char *); jint (*ThrowNew)(JNIEnv *, jclass, const char *); };\n')
        open(os.path.join(T, 'st.c'), 'w').write(stub)
        r = subprocess.run(['/usr/bin/clang', '-fsyntax-only', '-Wall', '-I', jh, os.path.join(T, 'st.c')], capture_output=True, text=True)
        arm('the stubs compile (against a stand-in jni.h here; the kit\'s own at build time)', r.returncode == 0 and not r.stderr.strip(), r.stderr[-400:])
        lst2 = ('Module: java.base\n    sun/util/resources/x.class\nModule: java.desktop\n    sun/awt/resources/awtosx.class\n    sun/awt/resources/awt_de.class\n'
                '    sun/awt/resources/awt.class\n    com/apple/laf/resources/aqua_zh_CN.class\n    sun/awt/resources/cursors/cursors.properties\n'
                '    sun/print/resources/duplex.png\n    sun/print/resources/serviceui.class\n    javax/swing/JButton.class\n')
        arm('AWT\'s resource bundles are read from java.desktop: base names with the locale taken off, not images, not cursors, not other modules',
            awt_bundles(lst2) == ['com.apple.laf.resources.aqua', 'sun.awt.resources.awt', 'sun.awt.resources.awtosx', 'sun.print.resources.serviceui'], awt_bundles(lst2))
        co = cwd_obj(T)
        arm('the working-folder step compiles and moves an app\'s program into its DAISY folder\'s data (daisy-root), else Resources/root, nothing outside an app',
            co is not None and os.path.getsize(co) > 0 and 'constructor' in CWD_C and '"/Contents/MacOS"' in CWD_C and '/Resources/daisy-root' in CWD_C
            and '"/data"' in CWD_C and '/Resources/root' in CWD_C, co)
        arm('the launcher gives a sandboxed program the container\'s home as user.home',
            'APP_SANDBOX_CONTAINER_ID' in launch_java('Hello', True) and 'System.setProperty("user.home", System.getenv("HOME"))' in launch_java('Hello', False), '')
        arm('JFileChooser.showDialog is substituted by the system panel (open, save, folders, several files, the filter), its answer put back',
            '@TargetClass(className = "javax.swing.JFileChooser")' in NATIVE_CHOOSER_SUB and '@Substitute' in NATIVE_CHOOSER_SUB
            and all(x in NATIVE_CHOOSER for x in ('FileDialog.SAVE', 'apple.awt.fileDialogForDirectories', 'setMultipleMode', 'setFilenameFilter',
                                                    'fc.setSelectedFile(files[0])', 'JFileChooser.CANCEL_OPTION')), '')
        arm('only under DAISY_TEST_DRIVE the chooser keeps the save panel\'s own answer for the test and returns the test\'s file',
            'System.getenv("DAISY_TEST_DRIVE")' in NATIVE_CHOOSER and 'if (drive != null && !drive.isEmpty())' in NATIVE_CHOOSER
            and 'daisy.drive.panelAnswer' in NATIVE_CHOOSER and 'new File(drive, "panel-save.txt")' in NATIVE_CHOOSER, '')
        jj = jni_jdk_classes([nl], os.path.join(T, 'empty-folder'))
        arm('the JDK classes a native library names are found for JNI; partial and non-JDK names are not', jj == ['java.lang.RuntimeException'], jj)
    finally: shutil.rmtree(T, ignore_errors=True)
    print('java2mac selftest: ' + ('all passed' if not bad else f'FAILED {len(bad)}')); return 1 if bad else 0


def main(argv):
    if argv[:1] == ['--selftest']: return selftest()
    if argv[:1] == ['--runtimes'] and len(argv) == 2: print('\n'.join(runtimes(argv[1]))); return 0
    ap = argparse.ArgumentParser(prog='java2mac.py'); ap.add_argument('folder'); ap.add_argument('jar'); ap.add_argument('out')
    ap.add_argument('--name'); ap.add_argument('--kit', default=os.path.expanduser('~/Library/Caches/DAISY/java'))
    ap.add_argument('--fetch', action='store_true'); ap.add_argument('--check', action='store_true', help='plan only, no build')
    a = ap.parse_args(argv)
    folder = os.path.abspath(a.folder); jar = a.jar if os.path.isabs(a.jar) else os.path.join(folder, a.jar)
    a.out = os.path.abspath(a.out)   # native-image runs in the work folder: a relative -o landed in a folder there
    if not os.path.isfile(jar): sys.exit(f'java2mac: no jar {jar}')
    name = a.name or re.sub(r'[^A-Za-z0-9]', '', os.path.basename(jar)[:-4]) or 'game'
    if not jar.lower().endswith('.jar'):   # a jar inside a Windows wrapper (.exe stub + zip): the classpath wants a .jar
        os.makedirs(os.path.join(a.out, '.work'), exist_ok=True); j2 = os.path.join(a.out, '.work', name + '.jar')
        shutil.copyfile(jar, j2); jar = j2
    cp, main_raw = classpath(folder, jar)
    if not main_raw: sys.exit(f'java2mac: {os.path.basename(jar)} names no Main-Class in its manifest')
    main_cls = java_class_name(main_raw)
    if not main_cls: sys.exit(f'java2mac: {os.path.basename(jar)}: its Main-Class {main_raw[:80]!r} is not a Java class name')
    mods = lwjgl(cp); nat = [n for n in natives(folder) if 'lwjgl' not in n.lower()]
    print(f'java2mac: {main_cls}, {len(cp)} jars, LWJGL {", ".join(f"{k} {v}" for k, v in sorted(mods.items())) or "none"}')
    if nat: print(f'java2mac: native libraries with no Mac build yet ({len(nat)}): ' + ', '.join(nat[:12]))
    if a.check: return 0
    awt = uses_awt([j for j in cp if not os.path.basename(j).startswith('lwjgl')])
    if awt: print('java2mac: an AWT/Swing program: Liberica Native Image Kit Full')
    home = kit(a.kit, a.fetch, awt); os.makedirs(a.out, exist_ok=True); work = os.path.join(a.out, '.work'); os.makedirs(work, exist_ok=True)
    # LWJGL's macOS natives of the same version, onto the classpath: LWJGL loads them from there itself
    plat = 'macos-arm64' if host() == 'aarch64' else 'macos'
    for m, v in sorted(mods.items()):
        if not v: print(f'java2mac: {m} has no version in its manifest; its natives are not fetched'); continue
        dst = os.path.join(a.kit, 'lwjgl', f'{m}-{v}-natives-{plat}.jar')
        if not os.path.exists(dst):
            try: fetch(MAVEN.format(m=m, v=v, p=plat), dst)
            except OSError as e: print(f'java2mac: {m} {v} natives for {plat} not fetched ({e})'); continue
        mac_natives(dst, a.out, lambda n: True)
    # libGDX's own Mac natives (libgdxarm64.dylib on Apple silicon, libgdx64.dylib on Intel) come out of its jars too
    arm = host() == 'aarch64'
    for j in cp: mac_natives(j, a.out, lambda n: os.path.basename(n).startswith('libgdx') and ('arm64' in n) == arm)
    own = [j for j in cp if not os.path.basename(j).startswith('lwjgl')]
    n = reflect_config(cp, own, os.path.join(work, 'reflect-config.json'))
    main_reflect(os.path.join(work, 'reflect-config.json'), main_cls)
    # native code calling back into the program (a game library's input and audio callbacks) finds the same classes
    jc = json.load(open(os.path.join(work, 'reflect-config.json')))
    jdk = jni_jdk_classes(cp, folder)
    jc += [dict(name=c, allDeclaredConstructors=True, allDeclaredMethods=True, allDeclaredFields=True) for c in jdk]
    if awt:
        ac = awt_jdk_classes(home)
        lk = awt_linkable(home, sorted(set(ac[0]) | set(ac[1])), work) if ac is not None else None
        if ac is None: print('java2mac: UNKNOWN: the kit has no jimage/lib/modules; the AWT/Swing classes reached by name are not registered')
        elif lk is None: print('java2mac: UNKNOWN: the kit\'s static libraries (lib/static) or its classes could not be read: the AWT/Swing classes '
                               'reached by name are not registered (each one would need its natives linked)')
        else:
            ok_ = set(lk[0]); rf = [c for c in ac[0] if c in ok_]; jn = [c for c in ac[1] if c in ok_]
            if lk[1]: print(f'java2mac: AWT/Swing classes left unregistered, their natives not in the kit\'s static libraries ({len(lk[1])}): '
                            + ', '.join(lk[1][:10]) + (' ...' if len(lk[1]) > 10 else ''))
            have = {e['name'] for e in jc}
            jc += [dict(name=c, allDeclaredConstructors=True, allDeclaredMethods=True, allDeclaredFields=True) for c in jn if c not in have]
            rc0 = json.load(open(os.path.join(work, 'reflect-config.json'))); have = {e['name'] for e in rc0}
            rc0 += [dict(name=c, allDeclaredConstructors=True, allDeclaredMethods=True, allDeclaredFields=True) for c in rf if c not in have]
            have = {e['name'] for e in rc0}; rc0 += [dict(name=c, allPublicConstructors=True, allPublicMethods=True) for c in FLAVOR_CLASSES if c not in have]
            json.dump(rc0, open(os.path.join(work, 'reflect-config.json'), 'w'))
            print(f'java2mac: AWT/Swing classes of the kit: {len(rf)} for reflection, {len(jn)} for JNI')
    json.dump(jc, open(os.path.join(work, 'jni-config.json'), 'w'))
    if jdk: print(f'java2mac: JDK classes its native code names, for JNI ({len(jdk)}): ' + ', '.join(jdk[:8]) + (' ...' if len(jdk) > 8 else ''))
    # a launcher before the program's main: a native image has no java.home (System.getProperty answers null, and
    # Mindustry's Vars.init made a File of it); it is set to the program's own folder, as a JRE beside it would be
    ld = os.path.join(work, 'launch'); shutil.rmtree(ld, ignore_errors=True); os.makedirs(os.path.join(ld, 'src', 'daisy'))
    open(os.path.join(ld, 'src', 'daisy', 'Launch.java'), 'w').write(launch_java(main_cls, awt))
    if awt:
        err = launch_lib(home, work, a.out)
        if err: print('java2mac: the first-thread helper did not build (AppKit may not start): ' + err)
    rl = subprocess.run([os.path.join(home, 'bin/javac'), '-nowarn', '-cp', ':'.join(cp), '-d', os.path.join(ld, 'cls'), os.path.join(ld, 'src', 'daisy', 'Launch.java')], capture_output=True, text=True)
    entry = main_cls
    if rl.returncode == 0: cp = cp + [os.path.join(ld, 'cls')]; entry = 'daisy.Launch'
    elif awt: sys.stderr.write(rl.stderr[-2000:]); sys.exit('java2mac: the AWT launcher did not compile; without it no window opens')
    else: print('java2mac: no launcher (java.home stays unset): ' + rl.stderr.strip()[-300:])
    nc = None
    if awt:
        nc = native_chooser(home, work)
        if nc: cp = cp + [nc]; print('java2mac: JFileChooser shows the system\'s open and save panels (the sandbox opens only files picked there)')
    cmd = [os.path.join(home, 'bin/native-image'), '-cp', ':'.join(cp), entry, '-o', os.path.join(a.out, name),
           '--no-fallback', '-H:+UnlockExperimentalVMOptions', '-H:+ReportExceptionStackTraces',
           f'-H:ReflectionConfigurationFiles={work}/reflect-config.json', f'-H:JNIConfigurationFiles={work}/jni-config.json',
           # every resource of the program's jars (sprites, sounds, maps, the native libraries a game library unpacks
           # from its own jar): Native Image includes none unless asked
           '-H:IncludeResources=^(?!.*\\.class$).*$', '--initialize-at-run-time=org.lwjgl',
           '-Djava.awt.headless=false', '--enable-url-protocols=http,https']
    co = cwd_obj(work)
    if co: cmd.append(f'-H:NativeLinkerOption={co}')
    if awt:   # AWT and Swing's resource bundles, read from the kit (awt_bundles)
        bl = awt_bundles_of(home)
        if bl is None: print('java2mac: UNKNOWN: the kit\'s runtime image could not be listed: AWT\'s resource bundles are not included (a window may not open)')
        elif bl:
            cmd.append('-H:IncludeResourceBundles=' + ','.join(bl))
            print(f'java2mac: AWT/Swing resource bundles included ({len(bl)}): ' + ', '.join(bl))
    # native-image runs cc itself; a Mac whose developer tools are not the selected ones (SDKROOT names the SDK) needs
    # the SDK said, for its C probes and for the link
    if os.environ.get('SDKROOT'):
        cmd += ["-H:CCompilerOption=-isysroot", f"-H:CCompilerOption={os.environ['SDKROOT']}",
                "-H:NativeLinkerOption=-isysroot", f"-H:NativeLinkerOption={os.environ['SDKROOT']}"]
    print(f'java2mac: {n} classes reachable by name; compiling (native-image)'); sys.stdout.flush()
    # A class that keeps an Unsafe offset in a field (a buffer's address field) has to be initialized while the
    # image is built, where native-image recomputes the offset for the image; it names each such field, so the
    # build is run again with those classes (Mindustry's arc.util.UnsafeBuffers), at most three times
    # An offset computed at run time (Unsafe.objectFieldOffset of a field found by name: Mindustry's
    # arc.util.UnsafeBuffers takes java.nio.Buffer.address in a method, not a static initializer) is right in the
    # image when that field is registered for unsafe access; the class native-image names is read with javap for
    # each (class constant, field name) pair it passes to getDeclaredField, and the build is run again (at most 3 times)
    done_cls, unsafe_fields = set(), []
    def unsafe_pairs(cls):
        jar_of = next((j for j in cp if cls.replace('.', '/') + '.class' in (zipfile.ZipFile(j).namelist() if zipfile.is_zipfile(j) else [])), None)
        if not jar_of: return []
        r2 = subprocess.run([os.path.join(home, 'bin/javap'), '-c', '-p', '-constants', '-cp', jar_of, cls], capture_output=True, text=True)
        out, lines = [], r2.stdout.splitlines()
        for i, l in enumerate(lines):
            if 'Class.getDeclaredField' not in l: continue
            win = ' '.join(lines[max(0, i - 3):i])
            mc, mn = re.findall(r'// class ([\w/$]+)', win), re.findall(r'// String (\w+)', win)
            after = lines[i + 1:i + 10]
            if mc and mn and any('objectFieldOffset' in x for x in after):
                ps = [re.search(r'putstatic.*// Field (\w+):J', x) for x in after]; ps = [x.group(1) for x in ps if x]
                out.append((mc[-1].replace('/', '.'), mn[-1], cls, ps[0] if ps else None))
        return out
    def substitutions(found):
        """native-image substitutions: each static field that holds an Unsafe offset is recomputed in the image as the
        offset of the field it was taken from (com.oracle.svm.core.annotate, GraalVM's svm.jar), compiled to a jar"""
        by_cls = {}
        for decl, fname, cls, target in found:
            if target: by_cls.setdefault(cls, []).append((decl, fname, target))
        if not by_cls: return None
        sd = os.path.join(work, 'subs'); shutil.rmtree(sd, ignore_errors=True); os.makedirs(sd)
        src = ['package daisy.subs;', 'import com.oracle.svm.core.annotate.*;']
        for k, (cls, fs) in enumerate(sorted(by_cls.items())):
            src.append(f'@TargetClass(className = "{cls}") final class Target_{k} {{')
            for decl, fname, target in fs:
                src.append(f'  @Alias @RecomputeFieldValue(kind = RecomputeFieldValue.Kind.FieldOffset, declClassName = "{decl}", name = "{fname}") static long {target};')
            src.append('}')
        open(os.path.join(sd, 'Subs.java'), 'w').write('\n'.join(src) + '\n')
        svm = os.path.join(home, 'lib', 'svm', 'builder', 'svm.jar')
        r3 = subprocess.run([os.path.join(home, 'bin/javac'), '-cp', svm, '-d', os.path.join(sd, 'cls'), os.path.join(sd, 'Subs.java')], capture_output=True, text=True)
        if r3.returncode: print('java2mac: substitutions did not compile: ' + r3.stderr[-400:]); return None
        jar = os.path.join(sd, 'daisy-subs.jar')
        subprocess.run([os.path.join(home, 'bin/jar'), 'cf', jar, '-C', os.path.join(sd, 'cls'), '.'], check=True)
        return jar
    stubbed = set()
    for attempt in range(6):
        r = subprocess.run(cmd, cwd=work, capture_output=True, text=True); sys.stdout.write(r.stdout[-6000:]); sys.stdout.flush()
        if r.returncode == 0: break
        if awt and nc and nc in cmd[2] and ('Target_javax_swing_JFileChooser' in r.stdout + r.stderr or 'NativeChooser' in r.stdout + r.stderr):
            # the substitution itself is refused by this kit: the program still builds, with Swing's own chooser
            cmd[2] = ':'.join(x for x in cmd[2].split(':') if x != nc)
            print('java2mac: the native file chooser was refused by native-image, JFileChooser keeps Swing\'s own: '
                  + ' '.join(l for l in (r.stdout + r.stderr).splitlines() if 'JFileChooser' in l or 'NativeChooser' in l)[-400:]); continue
        und = [x for x in undefined_jni(r.stdout + r.stderr) if x not in stubbed]
        if und:
            # JDK natives the kit's own AWT support reaches but does not link: stubs for exactly those, linked in
            stubbed.update(und)
            idx = jni_index(os.path.join(work, 'jimage', 'java.desktop'))
            src_, done_ = jni_stubs_c(sorted(stubbed), idx)
            open(os.path.join(work, 'jni_stubs.c'), 'w').write(src_)
            inc = os.path.join(home, 'include')
            rs = subprocess.run(['/usr/bin/clang', '-c', '-O1', '-I', inc, '-I', os.path.join(inc, 'darwin'), os.path.join(work, 'jni_stubs.c'),
                                 '-o', os.path.join(work, 'jni_stubs.o')], capture_output=True, text=True)
            if rs.returncode: sys.stderr.write(rs.stderr[-1500:]); sys.exit('java2mac: the stubs for the missing JDK natives did not compile')
            opt = f'-H:NativeLinkerOption={os.path.join(work, "jni_stubs.o")}'
            if opt not in cmd: cmd.append(opt)
            print(f'java2mac: JDK natives the kit does not link, stubbed ({len(done_)}): ' + '; '.join(f'{w}' for _, w in done_[:12]))
            continue
        if 'used as an offset in an unsafe operation' not in r.stdout + r.stderr: break
        named = sorted(set(re.findall(r'Wrapped field: HotSpotResolvedJavaFieldImpl<([\w.$]+)\.\w+ ', r.stdout + r.stderr)) - done_cls)
        new = [pr for c in named for pr in unsafe_pairs(c) if pr not in unsafe_fields]; done_cls |= set(named)
        if not new: break
        unsafe_fields += new
        print('java2mac: Unsafe offsets recomputed in the image: ' + ', '.join(f'{c}.{t} = offset of {d}.{f}' for d, f, c, t in new))
        rc = json.load(open(os.path.join(work, 'reflect-config.json')))
        for d, f, c, t in new: rc.append({'name': d, 'fields': [{'name': f, 'allowUnsafeAccess': True}]})
        json.dump(rc, open(os.path.join(work, 'reflect-config.json'), 'w'))
        sj = substitutions(unsafe_fields)
        if sj:
            k = cmd.index('-cp') + 1
            if sj not in cmd[k]: cmd[k] = cmd[k] + ':' + sj
    if r.returncode or not os.path.exists(os.path.join(a.out, name)):
        sys.stderr.write(r.stderr[-3000:]); sys.exit(f'java2mac: native-image failed ({r.returncode})')
    print(f'java2mac: -> {os.path.join(a.out, name)}'); return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
