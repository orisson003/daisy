#!/bin/bash
# tests/mac64/rt_test.sh [work dir]: Intel Mac apps on a language runtime made native (docs/MAC64.md, batch 6), end to
# end on an Apple silicon Mac. Downloads (pinned in tools/rt_swap.py, kept in DAISY_RT_CACHE): Electron
# 28.3.3 for both arches, Temurin JRE 17.0.11+9 for both, the arm64 JDK (javac and jni.h, to build the test app).
#
#   electron  an Intel Electron app (x86_64 Electron, the app's main.js and an x86_64 N-API module, addon.node) goes
#             through tools/m64_rtapp.sh: Electron becomes arm64, addon.node is rewritten with build_m64 --library.
#             The module is called through Electron's Node (ELECTRON_RUN_AS_NODE, no window server needed) and the
#             app itself is started (through LaunchServices when this session has no window server); each output
#             must equal the same app built natively for arm64
#   java      an Intel jpackage-shaped app (an x86_64 launcher that starts the bundled JRE through JNI, an x86_64 JRE,
#             Hello.class, an x86_64 JNI library) goes through m64_rtapp.sh: the JRE becomes arm64, the JNI library is
#             rewritten as a library, the launcher as a program; its output must equal the native build's
# Prints PASS / FAIL / SKIP per check; the exit status is the number of failures.
set -u
H=$(cd "$(dirname "$0")/../.." && pwd); S="$H/tests/mac64/rt"
W=${1:-$(mktemp -d "${TMPDIR:-/private/var/tmp}/rt.XXXXXX")}; mkdir -p "$W"; W=$(cd "$W" && pwd -P)
bash "$H/tools/preflight.sh" "$H" "$W" capstone || exit 2   # the machine ready before a long run (tools/preflight.sh)
[ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ] || { echo "SKIP: not an Apple silicon Mac"; exit 0; }
python3 -c 'import capstone' 2>/dev/null || { echo "FAIL: Python's capstone module is missing (pip3 install capstone)"; exit 1; }
SDK=$(xcrun --sdk macosx --show-sdk-path); PY=python3; export PY
FAILS=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; FAILS=$((FAILS + 1)); }
bounded() { /usr/bin/perl -e 'alarm shift; exec @ARGV' "$@"; }
fetch() { "$PY" -I -B "$H/tools/rt_swap.py" fetch "$@" 2>>"$W/fetch.log"; }
same() {   # same <name> <native output> <converted output>
    if [ -s "$2" ] && cmp -s "$2" "$3"; then pass "$1: $(wc -l < "$3" | tr -d ' ') lines identical ($(head -1 "$3" | cut -c1-60))"
    else fail "$1: $(diff "$2" "$3" 2>&1 | head -4 | tr '\n' ' ' | cut -c1-300)"; fi
}
arch_is() { lipo -archs "$2" 2>/dev/null | grep -qx "$3" && pass "$1: $(basename "$2") is $3" || fail "$1: $(basename "$2") is $(lipo -archs "$2" 2>/dev/null)"; }
gui=0; /bin/launchctl managername 2>/dev/null | grep -q Aqua && gui=1
console=0; [ "$(/usr/bin/stat -f %Su /dev/console 2>/dev/null)" = "$(id -un)" ] && console=1

# ---- electron
E="$W/electron"; rm -rf "$E"; mkdir -p "$E"
zx=$(fetch electron 28.3.3 x86_64) && za=$(fetch electron 28.3.3 arm64) || { fail "electron: the Electron downloads ($(tail -1 "$W/fetch.log"))"; za=; }
if [ -n "$za" ]; then
    for a in x86_64 arm64; do
        z=$zx; [ $a = arm64 ] && z=$za
        mkdir -p "$E/$a" && ditto -x -k "$z" "$E/$a" && mv "$E/$a/Electron.app" "$E/$a/RtE.app"
        R="$E/$a/RtE.app/Contents/Resources/app"; mkdir -p "$R" && cp "$S/main.js" "$S/node.js" "$S/package.json" "$R/"
        clang -arch $a -isysroot "$SDK" -mmacosx-version-min=11.0 -bundle -undefined dynamic_lookup -O1 "$S/addon.c" -o "$R/addon.node" 2>>"$E/build.log"
        codesign -s - -f --deep "$E/$a/RtE.app" >/dev/null 2>&1
    done
    cp -R "$E/x86_64/RtE.app" "$E/RtE.app"
    if bounded 1800 bash "$H/tools/m64_rtapp.sh" "$E/RtE.app" "$E/w" > "$E/rtapp.out" 2> "$E/rtapp.err"; then
        codesign -s - -f --deep "$E/RtE.app" >/dev/null 2>&1
        arch_is electron "$E/RtE.app/Contents/MacOS/Electron" arm64
        arch_is electron "$E/RtE.app/Contents/Resources/app/addon.node" arm64
        [ -f "$E/RtE.app/Contents/Resources/app/addon.node.img" ] && pass "electron: the module's image is beside it" || fail "electron: no addon.node.img"
        for a in arm64 cv; do
            app="$E/arm64/RtE.app"; [ $a = cv ] && app="$E/RtE.app"
            (ELECTRON_RUN_AS_NODE=1 bounded 120 "$app/Contents/MacOS/Electron" "$app/Contents/Resources/app/node.js" > "$E/node.$a.out" 2> "$E/node.$a.err")
        done
        same "electron: the x86_64 module through Electron's Node" "$E/node.arm64.out" "$E/node.cv.out"
        if [ $gui = 1 ] || [ $console = 1 ]; then
            for a in arm64 cv; do
                app="$E/arm64/RtE.app"; [ $a = cv ] && app="$E/RtE.app"
                rm -f "$E/app.$a.out"; bounded 120 /usr/bin/open -W -n --stdout "$E/app.$a.out" --stderr "$E/app.$a.err" "$app"
            done
            same "electron: the app itself (main process, module, quit)" "$E/app.arm64.out" "$E/app.cv.out"
        else echo "SKIP electron app launch: no window server here and $(id -un) is not logged in at the console"; fi
    else fail "electron: m64_rtapp.sh: $(grep -E 'rt_swap:|build_m64:|m64_rtapp:' "$E/rtapp.err" | tail -2 | tr '\n' ' ' | cut -c1-300)"; fi
fi

# ---- java
J="$W/java"; rm -rf "$J"; mkdir -p "$J"
jx=$(fetch jre 17.0.11+9 x86_64) && ja=$(fetch jre 17.0.11+9 arm64) && jk=$(fetch jdk 17.0.11+9 arm64) || { fail "java: the Java downloads ($(tail -1 "$W/fetch.log"))"; jk=; }
if [ -n "$jk" ]; then
    mkdir -p "$J/jdk" && tar -xzf "$jk" -C "$J/jdk"; JH=$(echo "$J"/jdk/*/Contents/Home)
    mkdir -p "$J/cls" && "$JH/bin/javac" -d "$J/cls" "$S/Hello.java" 2>>"$J/build.log" || fail "java: javac"
    for a in x86_64 arm64; do
        z=$jx; [ $a = arm64 ] && z=$ja
        A="$J/$a/RtJ.app/Contents"; mkdir -p "$A/MacOS" "$A/app" "$A/runtime/Contents" "$J/$a/t"
        tar -xzf "$z" -C "$J/$a/t" && mv "$J/$a"/t/*/Contents/Home "$A/runtime/Contents/Home"
        printf '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict><key>CFBundleExecutable</key><string>RtJ</string><key>CFBundleIdentifier</key><string>test.mac64.rtj</string><key>CFBundlePackageType</key><string>APPL</string></dict></plist>\n' > "$A/Info.plist"
        cp "$J/cls/Hello.class" "$A/app/"
        clang -arch $a -isysroot "$SDK" -mmacosx-version-min=11.0 -O1 -I "$JH/include" -I "$JH/include/darwin" "$S/launcher.c" -o "$A/MacOS/RtJ" 2>>"$J/build.log" \
            && clang -arch $a -isysroot "$SDK" -mmacosx-version-min=11.0 -O1 -dynamiclib -I "$JH/include" -I "$JH/include/darwin" "$S/hello_jni.c" -o "$A/app/libhello.dylib" 2>>"$J/build.log" \
            || fail "java: the $a test app did not build"
    done
    cp -R "$J/x86_64/RtJ.app" "$J/RtJ.app"
    if bounded 3600 bash "$H/tools/m64_rtapp.sh" "$J/RtJ.app" "$J/w" > "$J/rtapp.out" 2> "$J/rtapp.err"; then
        codesign -s - -f --deep "$J/RtJ.app" >/dev/null 2>&1; codesign -s - -f --deep "$J/arm64/RtJ.app" >/dev/null 2>&1
        arch_is java "$J/RtJ.app/Contents/runtime/Contents/Home/lib/server/libjvm.dylib" arm64
        arch_is java "$J/RtJ.app/Contents/app/libhello.dylib" arm64
        arch_is java "$J/RtJ.app/Contents/MacOS/RtJ" arm64
        (bounded 120 "$J/arm64/RtJ.app/Contents/MacOS/RtJ" > "$J/arm64.out" 2> "$J/arm64.err"); nrc=$?
        (bounded 120 "$J/RtJ.app/Contents/MacOS/RtJ" > "$J/cv.out" 2> "$J/cv.err"); crc=$?
        same "java: the rewritten launcher, the arm64 JRE and the rewritten JNI library (exit $crc, native $nrc)" "$J/arm64.out" "$J/cv.out"
        [ $crc = $nrc ] || fail "java: exit $crc (native $nrc): $(grep -m2 -E 'm64:|launcher:|Exception' "$J/cv.err" | tr '\n' ' ' | cut -c1-300)"
    else fail "java: m64_rtapp.sh: $(grep -E 'rt_swap:|build_m64:|m64_rtapp:' "$J/rtapp.err" | tail -2 | tr '\n' ' ' | cut -c1-300)"; fi
fi
# ---- node packed with pkg (RT_PKG=1, needs npx): (a) its JavaScript packed as source (--no-bytecode): Node for arm64
# of the same version runs it through DAISY's loader; (b) packed as V8 bytecode (pkg's default): the binary is
# rewritten as a program, V8 without its JIT (a large rewrite). Each output must equal pkg's own arm64 build's
if [ "${RT_PKG:-0}" = 1 ] && command -v npx >/dev/null; then
    N="$W/pkg"; rm -rf "$N"; mkdir -p "$N"; cp "$S/hello-pkg.js" "$N/"
    (cd "$N" && npx --yes pkg@5.8.1 -t node18-macos-arm64 hello-pkg.js -o arm64 > build.log 2>&1 \
        && npx --yes pkg@5.8.1 -t node18-macos-x64 --no-bytecode --public-packages '*' --public hello-pkg.js -o x64src >> build.log 2>&1 \
        && npx --yes pkg@5.8.1 -t node18-macos-x64 hello-pkg.js -o x64bc >> build.log 2>&1) \
        || fail "pkg: the packed binaries did not build ($(tail -2 "$N/build.log" | tr '\n' ' '))"
    (bounded 300 "$N/arm64" > "$N/arm64.out" 2>&1)
    for v in src bc; do
        [ -x "$N/x64$v" ] || continue
        [ $v = bc ] && [ "${RT_PKG_BYTECODE:-0}" != 1 ] && { echo "SKIP pkg bytecode: RT_PKG_BYTECODE=1 runs it (it rewrites the whole x86-64 Node)"; continue; }
        A="$N/$v/Packed.app/Contents"; mkdir -p "$A/MacOS" && cp "$N/x64$v" "$A/MacOS/Packed"
        printf '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict><key>CFBundleExecutable</key><string>Packed</string><key>CFBundleIdentifier</key><string>test.mac64.pkg</string></dict></plist>\n' > "$A/Info.plist"
        if bounded 14400 bash "$H/tools/m64_rtapp.sh" "$N/$v/Packed.app" "$N/w$v" > "$N/rtapp.$v.out" 2> "$N/rtapp.$v.err"; then
            arch_is "pkg $v" "$A/MacOS/Packed" arm64
            (bounded 600 "$A/MacOS/Packed" > "$N/cv.$v.out" 2> "$N/cv.$v.err")
            same "pkg $v: $(head -1 "$N/rtapp.$v.out" | sed 's/^STAGE //' | cut -c1-80)" "$N/arm64.out" "$N/cv.$v.out"
        else fail "pkg $v: m64_rtapp.sh: $(grep -E 'rt_swap:|build_m64:|m64_rtapp:' "$N/rtapp.$v.err" | tail -2 | tr '\n' ' ' | cut -c1-300)"; fi
    done
else echo "SKIP pkg: RT_PKG=1 and npx run it"; fi
echo "rt_test: $FAILS failed (work: $W)"
exit "$FAILS"
