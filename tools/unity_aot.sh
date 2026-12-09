#!/bin/bash
# unity_aot.sh: the Mac Mono runtime (JIT compiled out) and the ahead-of-time images of one Unity Mono game.
#
#   unity_aot.sh <game folder> <cache dir> <out dir> [--arch x86_64|arm64|universal] [--branch NAME] [--jobs N] [--dry-run]
#
# What it does, in order (docs/UNITY.md has the reasons):
#   1. tools/unity.py detect: Unity version, Mono flavour, bits, route. Anything but route "aot" stops here.
#   2. Unity-Technologies/mono (MIT) at the branch matching the game's Unity version, cloned once into the cache.
#   3. Two builds of that source per target arch, both with the same garbage collector (an AOT image records the GC
#      it was compiled for and the runtime refuses an image made for another):
#        compiler - an ordinary Mono with its JIT, run on THIS machine at build time only, used as `mono --aot=full`.
#                   For a target arch that is not this machine's, it is a cross compiler (--target, offsets header).
#        runtime  - the dylib the app ships: --enable-minimal=jit,interpreter. No code generator and no interpreter:
#                   every method the game runs is machine code compiled here, before the app ships.
#   4. `mono --aot=full` over every assembly in X_Data/Managed (corlib first), assembled and linked per arch with
#      clang, then one universal X.dll.dylib per assembly beside its X.dll (where the runtime looks for it).
#   5. A manifest: branch, commit, flags, and the sha256 of every file produced; a summary of methods that did not
#      compile (each is a method the game cannot run; the list is the work list, never ignored).
#
# Run on the build machine, never on a Mac short of memory: a Mono build takes ~2 GB per job and ~6 GB of disk.
# --dry-run prints every command without running it (no network, no build); detection still runs.
set -euo pipefail
H=$(cd "$(dirname "$0")/.." && pwd)
REPO=${UNITY_MONO_REPO:-https://github.com/Unity-Technologies/mono.git}
usage() { sed -n '4p' "$0" | sed 's/^# *//'; exit 2; }
[ $# -ge 3 ] || usage
GAME=$1 CACHE=$2 OUT=$3; shift 3
ARCH=universal BRANCH= JOBS= DRY=0
while [ $# -gt 0 ]; do
    case $1 in
        --arch) ARCH=$2; shift 2 ;;
        --branch) BRANCH=$2; shift 2 ;;
        --jobs) JOBS=$2; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        *) usage ;;
    esac
done
# every path absolute from here on: the builds cd into their trees, and a relative out dir (../legaot) then named a
# folder that is not there (configure-classlibs.log: No such file or directory) and a relative cache hid the
# runtime's configure from gcflags (configure names no Boehm option)
[ -d "$GAME" ] || { echo "unity_aot: no game folder $GAME" >&2; exit 2; }
mkdir -p "$OUT" "$CACHE" || exit 1
GAME=$(cd "$GAME" && pwd) CACHE=$(cd "$CACHE" && pwd) OUT=$(cd "$OUT" && pwd)
case $ARCH in x86_64) ARCHES="x86_64" ;; arm64) ARCHES="arm64" ;; universal) ARCHES="x86_64 arm64" ;; *) echo "unity_aot: --arch $ARCH: x86_64, arm64 or universal" >&2; exit 2 ;; esac
HOSTARCH=x86_64; [ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ] && HOSTARCH=arm64   # the CPU, not uname -m: a Mac whose model
# was changed (an older Mac on a newer macOS) answers uname -m with its model name, and the build took itself for a cross build
HOSTARCH=${UNITY_HOSTARCH:-$HOSTARCH}   # settable only to show another machine's plan with --dry-run
# one job per 2 GB of memory, no more than the cores: a Mono compile unit peaks near 1.5 GB with clang -O2
if [ -z "$JOBS" ]; then
    MEM=$(sysctl -n hw.memsize 2>/dev/null || echo 8589934592); CPU=$(sysctl -n hw.ncpu 2>/dev/null || echo 4)
    JOBS=$(( MEM / 2147483648 )); [ "$JOBS" -gt "$CPU" ] && JOBS=$CPU; [ "$JOBS" -lt 1 ] && JOBS=1
fi
SDK=$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)
# with no SDK, "-isysroot $SDK" took the next flag as its path and every configure failed far from the cause
if [ -z "$SDK" ]; then [ "$DRY" = 1 ] && SDK="<macOS SDK>" || die "no macOS SDK (xcrun --sdk macosx --show-sdk-path): install Xcode or its command line tools"; fi
MINOS=${UNITY_MINOS:-11.0}   # the first macOS with arm64; the same floor for both halves keeps one deployment target

run() {   # every command that changes something goes through here, so --dry-run shows the whole build
    if [ "$DRY" = 1 ]; then { printf '+'; printf ' %q' "$@"; printf '\n'; } >&2; else "$@"; fi
}
runlog() {   # runlog <log> <command...>: the command's output goes to the log, and --dry-run still shows the command
    local log=$1; shift
    if [ "$DRY" = 1 ]; then { printf '+'; printf ' %q' "$@"; printf ' > %q\n' "$log"; } >&2; else "$@" > "$log" 2>&1; fi
}
say() { echo "unity_aot: $*"; }
die() { echo "unity_aot: $*" >&2; exit 1; }

# ---- 1. detection ------------------------------------------------------------------------------------------------
mkdir -p "$OUT/logs"
python3 -I -B "$H/tools/unity.py" detect --json "$GAME" > "$OUT/detect.json" 2> "$OUT/logs/detect.log" || true
# a detection that wrote no JSON (a crash, a game folder it could not read) is said with its own words, not as a
# traceback from the first field read
python3 -I -B -c 'import json,sys; json.load(open(sys.argv[1]))' "$OUT/detect.json" 2>/dev/null \
    || die "detection gave no answer for $GAME: $(tail -3 "$OUT/logs/detect.log" 2>/dev/null | tr '\n' ' ')"
J() { python3 -I -B -c 'import json,sys; v=json.load(open(sys.argv[1])); [v:=v.get(k) if isinstance(v,dict) else None for k in sys.argv[2].split(".")]; print(" ".join(v) if isinstance(v,list) else ("" if v is None else v))' "$OUT/detect.json" "$1"; }
ROUTE=$(J route); WHY=$(J why)
[ "$ROUTE" = aot ] || die "not compiled ahead of time: route '$ROUTE': $WHY"
VER=$(J version); MANAGED="$GAME/$(J managed)"; CANDS=$(J branches); OKARCH=$(J arches)
FLAVOUR=$(J flavour); TARGET=$(J target); TARGET=${TARGET:-mac}
# the engine's own bitness decides the target (tools/unity.py detect: the PE machine field of UnityPlayer.dll, else of
# the player exe): only a 32-bit engine needs the 32-bit Windows toolchain; the 4.x class library profile
# (unityjit-win32) is built with the Mac's clang and needs no mingw
say "Unity $VER, $(J bits)-bit engine ($(J engine)), $FLAVOUR runtime, target $TARGET"
[ "$TARGET" = win32 ] && [ "$(J bits)" != 32 ] && die "detect gave target win32 for a $(J bits)-bit engine: tools/unity.py detect --json $GAME"

# a legacy-runtime game (Unity 5 to 2018) runs on the MBE runtime with the fork's own 4.x class library
# (tools/unity.py detect: runtime "mbe", bcl the profile): from here on it is built as a MonoBleedingEdge game
RUNTIME=$(J runtime); BCL=$(J bcl); GAMEFLAVOUR=$FLAVOUR
[ "$RUNTIME" = mbe ] && FLAVOUR=bleedingedge
# three builds of the fork (docs/UNITY.md 7):
#   mac, bleedingedge - the Mac runtime and Mac images, x86_64 and arm64 (the bridge joins them to the engine)
#   mac, legacy       - the Mono 2.6-era runtime of Unity 5 to 2018 (.NET 3.5 profile), x86_64 only: no arm64 back end
#   win32             - a 32-bit engine: the runtime as a 32-bit Windows DLL and every image a 32-bit Windows DLL
#                       (mingw), rewritten with the engine by the 32-bit route (tools/build.py); one arch, i686
if [ "$TARGET" = win32 ]; then
    [ "$FLAVOUR" = legacy ] && die "a 32-bit legacy-runtime game: Mono 2.6 cannot compile for 32-bit x86 from a 64-bit Mac (it has no offsets tool for a cross compiler)"
    ARCHES=i686
else
    [ "$FLAVOUR" = legacy ] && [ "$ARCH" = universal ] && ARCHES=x86_64
    for a in $ARCHES; do
        case " $OKARCH " in *" $a "*) ;; *) die "Unity $VER has no $a route yet: $WHY" ;; esac
    done
fi
[ -d "$MANAGED" ] || die "no Managed folder at $MANAGED"
say "Unity $VER, Mono ($FLAVOUR, for $TARGET), $(ls "$MANAGED"/*.dll | wc -l | tr -d ' ') assemblies, arches: $ARCHES"
# the machine ready before the long build (tools/preflight.sh): run from a checkout (not from inside DAISY.app, whose kit
# has no checkout to check), its work dir the out dir. A named 32-bit toolchain is checked when the game is 32-bit;
# with none named, the pinned one is fetched below. Nothing here needs capstone
if [ "$DRY" != 1 ] && [ -f "$H/app/convert.sh" ] && [ -f "$H/tools/preflight.sh" ]; then
    pf=(); [ "$TARGET" = win32 ] && [ -n "${DAISY_MINGW_BIN:-}" ] && pf=(mingw)
    bash "$H/tools/preflight.sh" "$H" "$OUT" ${pf[@]+"${pf[@]}"} | sed 's/^/unity_aot: /'; [ "${PIPESTATUS[0]}" = 0 ] || die "not ready to build (tools/preflight.sh above)"
fi
MINGW=i686-w64-mingw32   # the 32-bit Windows toolchain: only the win32 build uses it
# llvm-mingw (clang, lld, the UCRT; its i686-w64-mingw32-gcc is clang under the gcc name) or mingw-w64's gcc. A
# toolchain outside PATH is named by DAISY_MINGW_BIN (its bin folder): llvm-mingw is unpacked where the build Mac keeps
# its large files, not installed into the system. Its tools are called by their full path ($MGP-gcc, $MGP-nm) and its
# folder joins PATH only inside the 32-bit runtime's own configure and make: llvm-mingw's bin holds a plain clang and
# cc, which on PATH took the place of Xcode's in every Mac build ("C compiler cannot create executables")
MINGW_DIR="${DAISY_MINGW_BIN:-}"
MGP="$MINGW"
# Xcode's compilers, by path, for every Mac build
CLANG=$(xcrun -f clang 2>/dev/null || echo /usr/bin/clang); CLANGXX=$(xcrun -f clang++ 2>/dev/null || echo /usr/bin/clang++)
mingw_is_clang() { "$MGP-gcc" --version 2>/dev/null | grep -qi clang; }
# the folders mingw's gcc searches for <...> headers: the one holding windows.h first (its parent is the sysroot the
# offsets tool reads), then gcc's own (stddef.h, stdarg.h)
mingw_includes() {
    local l; l=$(echo | "$MGP-gcc" -xc -E -v - 2>&1 | sed -n '/^#include <...> search starts here:/,/^End of search list/p' | sed '1d;$d' | sed 's/^ *//')
    while IFS= read -r q; do [ -f "$q/windows.h" ] && (cd "$q" && pwd -P); done <<<"$l"
    # the compiler's own headers (stddef.h, intrinsics) stay out: the offsets tool parses with Xcode's libclang, which
    # brings its own, and llvm-mingw's newer clang's would not all parse there
    while IFS= read -r q; do [ -n "$q" ] && [ ! -f "$q/windows.h" ] && case "$q" in */lib/clang/*|*/lib/gcc/*) false;; *) true;; esac && (cd "$q" 2>/dev/null && pwd -P); done <<<"$l"
    return 0
}
# no toolchain named and none on PATH: DAISY's pinned llvm-mingw, fetched (checked by SHA-256) and unpacked once into
# its caches (tools/mingw_kit.py; DAISY_MINGW_CACHE moves it), only now that a 32-bit game needs it
if [ "$TARGET" = win32 ] && [ -z "$MINGW_DIR" ]; then
    if command -v "$MINGW-gcc" >/dev/null; then MINGW_DIR=$(dirname "$(command -v "$MINGW-gcc")")
    elif [ "$DRY" = 1 ]; then python3 -I -B "$H/tools/mingw_kit.py" bin --dry-run >/dev/null
    else MINGW_DIR=$(python3 -I -B "$H/tools/mingw_kit.py" bin) || die "the 32-bit Windows toolchain could not be fetched (tools/mingw_kit.py said why, above)"; fi
fi
[ -n "$MINGW_DIR" ] && MGP="$MINGW_DIR/$MINGW"
if [ "$TARGET" = win32 ] && [ "$DRY" != 1 ]; then
    [ -x "$MGP-gcc" ] || die "the win32 build needs $MINGW-gcc (llvm-mingw or mingw-w64): put its bin folder in DAISY_MINGW_BIN"
    say "32-bit Windows toolchain: $MGP-gcc ($("$MGP-gcc" --version 2>&1 | head -1))"
fi

# ---- 2. the fork, at the matching branch ---------------------------------------------------------------------------
if [ -z "$BRANCH" ]; then
    for b in $CANDS; do
        if [ "$DRY" = 1 ]; then BRANCH=$b; say "dry run: would check '$b' with git ls-remote"; break; fi
        if git ls-remote --exit-code --heads "$REPO" "$b" >/dev/null 2>&1; then BRANCH=$b; break; fi
    done
    [ -n "$BRANCH" ] || die "none of the branches [$CANDS] exists in $REPO; pass --branch (git ls-remote --heads $REPO 'unity-*' lists them)"
fi
[ "$BRANCH" = unity-master ] && say "WARNING: no branch for Unity $VER; unity-master's class library and corlib may not match the game's own mscorlib.dll"
SRC="$CACHE/src/$BRANCH"
# Some of the fork's nested submodules still name git://github.com, which GitHub stopped serving: every git call
# here reads them as https. A clone whose submodules stopped part way is finished rather than started again.
export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=url.https://github.com/.insteadOf GIT_CONFIG_VALUE_0=git://github.com/
if [ ! -d "$SRC/.git" ]; then
    run mkdir -p "$CACHE/src"
    run git clone --depth 1 --branch "$BRANCH" --recurse-submodules --shallow-submodules "$REPO" "$SRC"
fi
# A branch DAISY ships configure output for (tools/unity_autogen/<branch>.tgz) is built at the commit that output came
# from: a newer branch head could need a different configure
PIN="$H/tools/unity_autogen/$BRANCH.commit"; AUTOGEN="$H/tools/unity_autogen/$BRANCH.tgz"
if [ "$DRY" != 1 ] && [ -f "$PIN" ] && [ "$(git -C "$SRC" rev-parse HEAD)" != "$(cat "$PIN")" ]; then
    run git -C "$SRC" fetch --depth 1 origin "$(cat "$PIN")" && run git -C "$SRC" checkout -q "$(cat "$PIN")"
fi
[ "$DRY" = 1 ] || run git -C "$SRC" submodule update --init --recursive --depth 1
COMMIT=$( [ "$DRY" = 1 ] && echo dry-run || git -C "$SRC" rev-parse HEAD )
say "fork $BRANCH at $COMMIT"
# DAISY's changes to the runtime (the Windows-path hook on its file layer, docs/UNITY.md 5) are patch files applied
# to the clean clone; each is checked before it is applied, and a clone with half a patch is never built
# tools/unity_patches holds the ones every build needs (newer macOS SDKs); UNITY_MONO_PATCHES names another folder
# the legacy runtime has its own (a different file layer: mono/io-layer)
PATCHES="${UNITY_MONO_PATCHES:-$H/tools/unity_patches$( [ "$FLAVOUR" = legacy ] && echo _legacy || true )}"
# (|| true: an empty or missing folder is an empty set, not a silent stop under set -e and pipefail)
PSUM=$( { cat "$PATCHES"/*.patch 2>/dev/null || true; } | shasum -a 256 | cut -c1-16)
# every patch applied to the clone is kept beside it (.daisy-applied/); when the set changes (a patch edited or
# removed), those copies come off again newest first, so an old version of a patch never stays in the build and a
# changed one is not refused for clashing with its old self. Only DAISY's own patches are taken off.
AP="$SRC/.daisy-applied"
if [ "$DRY" != 1 ] && [ -d "$AP" ] && [ "$(cat "$AP/set" 2>/dev/null)" != "$PSUM" ]; then
    say "the patch set changed: the patches applied before come off first"
    # newest first, from a glob (not ls): the cache folder may hold a space
    old=("$AP"/*.patch)
    for ((i = ${#old[@]} - 1; i >= 0; i--)); do
        p=${old[$i]}; [ -e "$p" ] || continue
        run git -C "$SRC" apply -R "$p" || die "could not take $(basename "$p") off the clone: delete $SRC to start clean"
    done
    run rm -rf "$AP"
fi
# a clone that already carries exactly this set is left as it is: a later patch may change text an earlier one added
# (08 edits 06's function), so the earlier one then neither applies nor reverses on its own and must not be checked alone
if [ -d "$PATCHES" ] && { [ "$DRY" = 1 ] || [ "$(cat "$AP/set" 2>/dev/null)" != "$PSUM" ]; }; then
    [ "$DRY" = 1 ] || mkdir -p "$AP"
    for p in "$PATCHES"/*.patch; do
        [ -e "$p" ] || continue
        if [ "$DRY" = 1 ] || ! git -C "$SRC" apply --reverse --check "$p" 2>/dev/null; then
            { run git -C "$SRC" apply --check "$p" && run git -C "$SRC" apply "$p"; } || [ "$DRY" = 1 ] \
                || die "$(basename "$p") does not apply to the clone (an older version of it may be in: delete $SRC to start clean)"
        fi
        [ "$DRY" = 1 ] || cp "$p" "$AP/"
    done
    [ "$DRY" = 1 ] || printf '%s\n' "$PSUM" > "$AP/set"
fi

# the garbage collector: Unity's runtime is Boehm (bdwgc); the configure option for it changed name over the years
gcflags() {   # gcflags [tree]: the tree whose configure is asked (default the runtime's clone)
    if [ -n "${UNITY_MONO_GC_FLAGS:-}" ]; then echo "$UNITY_MONO_GC_FLAGS"; return; fi
    [ "$FLAVOUR" = legacy ] && { echo "--with-gc=included"; return; }   # Mono 2.6: Boehm, the copy in the tree
    local t=${1:-$SRC} h
    # configure --help, else configure.ac's own option names (a tree whose configure was not generated yet, or a
    # --help that failed to run); both read from an absolute path
    h=$( [ -x "$t/configure" ] && "$t/configure" --help 2>/dev/null; cat "$t/configure.ac" 2>/dev/null )
    [ "$DRY" = 1 ] && [ -z "$h" ] && h=--with-libgc
    if grep -q -- 'with-bdwgc' <<<"$h"; then echo "--with-bdwgc=yes --with-sgen=no"
    elif grep -q -- 'with-libgc' <<<"$h"; then echo "--with-libgc=included --with-sgen=no"
    else die "the configure of $t names no Boehm option (neither --with-bdwgc nor --with-libgc); set UNITY_MONO_GC_FLAGS"; fi
}
# the runtime's code generator and its interpreter, both compiled out: nothing runs that was not compiled to machine
# code before the app shipped. With both gone the fork also leaves out its IL generator; the two places that still
# called it (Boehm's write-barrier wrapper, the arm64 struct check) are patch 07.
# The legacy runtime (Mono 2.6) builds no interpreter unless asked (--with-interp), and its --enable-minimal=jit is
# DISABLE_JIT, full AOT only; Unity's own macOS build left out com, logging, profiler and debug the same way.
noexec_flags() { if [ "$FLAVOUR" = legacy ]; then echo "--enable-minimal=jit,com"; else echo "--enable-minimal=com,shared_perfcounters,jit,interpreter"; fi; }
triple() { case $1 in arm64) echo aarch64-apple-darwin ;; i686) echo $MINGW ;; *) echo x86_64-apple-darwin ;; esac; }
# no class libraries (the game brings its own, matched to this runtime by branch), no BoringSSL (Unity's TLS is the
# engine's unitytls), no DTrace probes
# the options Unity's own build passes on every platform and on macOS (external/buildscripts/build.pl): the engine
# registers its threads itself, loads no assemblies' native parts behind the runtime's back, and is built with UNITY
# defined (the mono_unity_* embedding API it calls); COM and shared perf counters are left out as Unity leaves them
COMMON="--disable-nls --disable-mcs-build --disable-btls --disable-dtrace --enable-no-threads-discovery=yes \
 --enable-ignore-dynamic-loading=yes --enable-dont-register-main-static-data=yes --enable-thread-local-alloc=no \
 --enable-unity-define=yes --disable-parallel-mark --enable-verify-defines"
# the legacy runtime's configure knows none of those; Unity built it with these (external/buildscripts/build_runtime_osx.pl)
[ "$FLAVOUR" = legacy ] && COMMON="--disable-nls --disable-mcs-build --with-glib=embedded"

# configure and the Makefile.in files are generated (autogen.sh needs autoconf, automake and libtool, which a Mac does
# not have): the output DAISY ships for this branch's pinned commit is used when it exists, autogen.sh otherwise
# The shipped output holds for the patches that change the generators' input (configure.ac, Makefile.am, m4: patch 15
# adds a cross target to configure.ac) as they were when it was made: <branch>.inputs records them. Output made for
# another set is not used (a configure without patch 15 would quietly build the wrong cross compiler), and a clone
# whose configure came from another set gets the new output over it.
INSUM=$( { for p in "$PATCHES"/*.patch; do [ -e "$p" ] || continue; grep -qE '^\+\+\+ b/(.*configure\.(ac|in)|.*Makefile\.am|.*\.m4)$' "$p" && cat "$p"; done; true; } | shasum -a 256 | cut -c1-16)
if [ -f "$AUTOGEN" ] && [ -x "$SRC/configure" ] && [ "$(cat "$SRC/.daisy-autogen-inputs" 2>/dev/null)" != "$INSUM" ] && [ "$DRY" != 1 ]; then
    say "the clone's configure was made for other patches: the configure output is unpacked again"
    rm -f "$SRC/configure"
fi
if [ ! -x "$SRC/configure" ]; then
    if [ -f "$AUTOGEN" ] && [ -f "$PIN" ] && { [ "$DRY" = 1 ] || [ "$(git -C "$SRC" rev-parse HEAD)" = "$(cat "$PIN")" ]; }; then
        AGIN="${AUTOGEN%.tgz}.inputs"
        [ "$DRY" = 1 ] || [ "$(cat "$AGIN" 2>/dev/null)" = "$INSUM" ] \
            || die "the shipped configure output for $BRANCH was made for other patches (tools/unity_autogen/$(basename "$AGIN") is not $INSUM): make it again on a Mac with autotools: tools/unity_autogen.sh $BRANCH"
        run tar -xzf "$AUTOGEN" -C "$SRC" || die "the shipped configure output did not unpack"
        # one time for every generated file, later than the patches: make never sees configure older than
        # aclocal.m4 or a patched configure.in newer than configure, and never re-runs autotools this Mac lacks
        if [ "$DRY" != 1 ]; then
            touch "$SRC/.daisy-autogen-time"
            tar -tzf "$AUTOGEN" | while IFS= read -r g; do touch -c -r "$SRC/.daisy-autogen-time" "$SRC/$g"; done
            printf '%s\n' "$INSUM" > "$SRC/.daisy-autogen-inputs"
        fi
    elif [ "$DRY" = 1 ] || { command -v autoreconf >/dev/null && command -v libtoolize >/dev/null; }; then
        ( cd "$SRC" 2>/dev/null || [ "$DRY" = 1 ]; run env NOCONFIGURE=1 ./autogen.sh ) || die "autogen failed"
    else
        die "no configure output is shipped for $BRANCH and autoconf/automake/libtool are not installed"
    fi
fi

# a cache key over everything a build is made from: the fork's commit and patches, the options, the compilers by path
# and version, the SDK and the deployment floor. A hand-kept part ("r2") was forgotten as often as it was bumped, and a
# build from another commit or compiler was taken as current.
buildkey() { { printf '%s\n' "$COMMIT" "$PSUM" "$SDK" "$MINOS" "$@"; "$CLANG" --version 2>/dev/null | head -1; } | shasum -a 256 | cut -c1-24; }
build() {   # build <kind compiler|runtime> <arch> <prefix>
    local kind=$1 a=$2 pre=$3 b="$CACHE/build/$BRANCH/$1-$2" t; t=$(triple "$a")
    local cc="$CLANG -arch $a -isysroot $SDK -mmacosx-version-min=$MINOS" flags="$COMMON $(gcflags)"
    run mkdir -p "$b"
    local extra= off=
    # Mono 2.6 has no cross compiler support worth the name (no offsets tool, its Win32 and arch choices are the
    # host's): its x86_64 compiler and runtime are built natively on an Intel Mac. The configure output comes from a
    # Mac with autotools (tools/unity_autogen.sh <branch> --legacy), so the Intel Mac needs none.
    [ "$FLAVOUR" = legacy ] && [ "$HOSTARCH" != x86_64 ] && die "the legacy runtime is built on an Intel Mac (Mono 2.6 cannot cross-compile); make its configure output on a Mac with autotools: tools/unity_autogen.sh $BRANCH --legacy"
    if [ "$kind" = runtime ]; then
        flags="$flags $(noexec_flags | tr '\n' ' ')"
        [ "$a" != "$HOSTARCH" ] && flags="$flags --host=$t"
        # a 32-bit Windows DLL: mingw's compiler, its own C runtime and libgcc linked in (no mingw DLL beside it)
        [ "$a" = i686 ] && cc="$MGP-gcc -static-libgcc"
    elif [ "$a" != "$HOSTARCH" ]; then
        # a cross compiler runs here and writes $a code; Mono needs the target's structure offsets, read from the
        # target runtime's build tree by the fork's offsets tool (libclang)
        local off; off="$CACHE/build/$BRANCH/offsets-$t-$(buildkey offsets "$t").h"   # made again for another commit or patch set
        if [ ! -f "$off" ]; then
            [ -f "$SRC/mono/tools/offsets-tool/offsets-tool.py" ] || [ "$DRY" = 1 ] || die "the fork has no mono/tools/offsets-tool: build the $a compiler on a $a Mac instead"
            local lc; lc=$(find "$(xcode-select -p)" -name libclang.dylib 2>/dev/null | head -1); [ -n "$lc" ] || [ "$DRY" = 1 ] || die "no libclang.dylib for the offsets tool"
            # the 32-bit Windows target's headers are mingw's (UNITY_MINGW_SYSROOT, else what its gcc reports)
            local sys="$SDK"; [ "$a" = i686 ] && sys="${UNITY_MINGW_SYSROOT:-$( [ "$DRY" = 1 ] && echo '<mingw sysroot>' || mingw_includes | head -1 | sed 's|/include$||')}"
            [ "$a" = i686 ] && [ "$DRY" != 1 ] && { [ -f "$sys/include/windows.h" ] || die "no mingw headers (windows.h) under $sys/include: set UNITY_MINGW_SYSROOT"; }
            # the tool's own names for the targets (it refuses any other); i686-w64-mingw32 is DAISY's (patch 14)
            local abi; case $a in arm64) abi=aarch64-apple-darwin20 ;; i686) abi=i686-w64-mingw32 ;; *) abi=x86_64-apple-darwin10 ;; esac
            local opre=(); [ "$a" = i686 ] && [ "$DRY" != 1 ] && while IFS= read -r q; do opre+=("--prefix=$q"); done < <(mingw_includes | tail -n +2)
            run python3 "$SRC/mono/tools/offsets-tool/offsets-tool.py" --targetdir="$CACHE/build/$BRANCH/runtime-$a" --abi="$abi" \
                --monodir="$SRC" --outfile="$off" --libclang="$lc" --sysroot="$sys" ${opre[@]+"${opre[@]}"}
        fi
        flags="$flags --target=$t"   # and --with-cross-offsets, added as one word below
        cc="$CLANG -arch $HOSTARCH -isysroot $SDK"
    fi
    # the fork is older than clang 16, which made two of its warnings errors: a pointer stored into an integer register
    # field (exceptions-arm64.c) and a GC callback declared with its own argument type (boehm-gc.c); both are as meant
    # the cache holds for one set of patches and options: a build made before a patch or an option changed is made
    # again (make recompiles only what changed)
    OLDC="-Wno-error=int-conversion -Wno-error=incompatible-function-pointer-types"
    # Mono 2.6 is C of 2009: clang 16 made its implicit declarations and loose pointer types errors, and it inlines
    # the gnu89 way; the defines are Unity's own for this runtime on the Mac
    [ "$FLAVOUR" = legacy ] && OLDC="$OLDC -Wno-error=implicit-function-declaration -Wno-error=implicit-int -Wno-error=incompatible-pointer-types -Wno-error=return-type -fgnu89-inline -D_XOPEN_SOURCE=1 -DMONO_DISABLE_SHM=1 -DDISABLE_SHARED_HANDLES=1"
    # gcc's two, and with llvm-mingw clang's: implicit declarations and function pointer types are errors since clang 16
    [ "$a" = i686 ] && [ "$kind" = runtime ] && OLDC="-Wno-error=int-conversion -Wno-error=incompatible-pointer-types$(mingw_is_clang && echo ' -Wno-error=incompatible-function-pointer-types -Wno-error=implicit-function-declaration -Wno-error=implicit-int')"
    local cxx="${cc/#$CLANG/$CLANGXX}"; cxx="${cxx/-gcc /-g++ }"   # Xcode's clang -> clang++, mingw's gcc -> g++
    local key; key=$(buildkey "$kind" "$a" "$flags" "$extra" "$cc" "$cxx" "$OLDC" "${MINGW_DIR:-}" "$( [ "$a" = i686 ] && "$MGP-gcc" --version 2>/dev/null | head -1)")
    [ -f "$pre/.done" ] && [ "$(cat "$pre/.done")" = "$key" ] && { say "$kind $a: cached at $pre"; return; }
    # the options as words; the offsets header is one word of its own, so a cache folder with a space stays one path
    local -a fa; read -ra fa <<< "$flags"; [ -n "${off:-}" ] && fa+=("--with-cross-offsets=$off")
    say "$kind $a: configure $flags"
    ( cd "$b" 2>/dev/null || [ "$DRY" = 1 ]
      # the 32-bit Windows runtime's configure finds the rest of mingw (ar, ranlib, windres, strip) by its prefix on PATH:
      # there, and only there
      [ "$a" = i686 ] && [ "$kind" = runtime ] && [ -n "$MINGW_DIR" ] && export PATH="$MINGW_DIR:$PATH"
      runlog "$OUT/logs/configure-$kind-$a.log" env CC="$cc" CXX="$cxx" CFLAGS="-O2 -g $OLDC" "$SRC/configure" --prefix="$pre" "${fa[@]}" &&
      # Mono's own unit tests link against SGen, which this build leaves out: skipped in every sub-make
      runlog "$OUT/logs/make-$kind-$a.log" make -j"$JOBS" native_unit_test_dirs= managed_unit_test_dirs= $extra &&
      runlog "$OUT/logs/install-$kind-$a.log" make install native_unit_test_dirs= managed_unit_test_dirs= $extra ) || die "$kind $a failed: see $OUT/logs/*-$kind-$a.log"
    [ "$DRY" = 1 ] || printf '%s\n' "$key" > "$pre/.done"
}

# a check that cannot pass on a JIT-free runtime that still carries a code generator: the dylib must not export the
# JIT's entry points (mono_compile_method compiles IL to machine code when called; DISABLE_JIT builds keep only a stub
# that refuses). Read from the symbol table, reported, and the build stops if the code generator is there.
check_nojit() {
    local lib=$1
    [ "$DRY" = 1 ] && { say "dry run: would check $lib for the JIT's code generator (mono_arch_output_basic_block)"; return; }
    # nm's list is read whole first: under pipefail, grep -q stopping at the first match kills nm with SIGPIPE and the
    # pipe reads as failed whatever grep found (the JIT check then passed and the loader check failed, both wrongly)
    local syms; syms=$( [ "$TARGET" = win32 ] && "$MGP-nm" -a "$lib" 2>/dev/null || nm -a "$lib" 2>/dev/null )
    if grep -q 'mono_arch_output_basic_block\|_mono_arch_emit_prolog' <<<"$syms"; then
        die "$lib still holds the JIT's code generator (mono_arch_output_basic_block): the runtime was not built with --enable-minimal=jit"
    fi
    if grep -q 'mono_interp_transform_method\|_mono_interp_exec_method\|mono_interp_init' <<<"$syms"; then
        die "$lib still holds the interpreter (mono_interp_*): the runtime was not built with --enable-minimal=interpreter"
    fi
    grep -q 'mono_aot_get_method' <<<"$syms" || die "$lib has no AOT loader (mono_aot_get_method): it cannot run the images"
    say "$(basename "$lib"): no code generator, no interpreter, AOT loader present"
}

findlib() {   # the runtime library: the Mac dylib (Mono 2.6 calls it libmono.0.dylib), or the 32-bit Windows DLL
    if [ "$TARGET" = win32 ]; then ls "$1"/bin/libmonobdwgc-2.0*.dll "$1"/bin/libmonoboehm-2.0*.dll "$1"/bin/libmono-2.0*.dll 2>/dev/null | head -1 || true; return; fi
    ls "$1"/lib/libmonobdwgc-2.0.dylib "$1"/lib/libmonoboehm-2.0.dylib "$1"/lib/libmono-2.0.dylib "$1"/lib/libmono.0.dylib 2>/dev/null | head -1 || true; }
findmono() { for x in "$1"/bin/*mono-bdwgc "$1"/bin/*mono-boehm "$1"/bin/*mono-sgen "$1"/bin/mono; do [ -x "$x" ] && file "$x" | grep -q Mach-O && { echo "$x"; return; }; done; [ "$DRY" = 1 ] && echo "$1/bin/mono" || true; }

# ---- 2b. the class library a legacy game's scripts run on -----------------------------------------------------------
# The fork's own 4.x library (profile $BCL, e.g. unityjit-win32: the Windows flavour Unity's own Windows players ship,
# so the scripts see Windows paths, which the runtime patches turn into the game's Mac folders), built once per branch
# and patch set. mcs builds inside its source tree, so a copy of the clone is configured in place (an in-tree configure
# of the shared clone would stop its out-of-tree runtime builds). The C# compiler is bootstrapped with monolite, the
# prebuilt compiler Mono publishes for this corlib version (fetched by the fork's own make get-monolite-latest);
# the runtime that runs it is this copy's own, with its JIT: a build tool that never ships.
# the lines that say why the class library stopped (a sources list naming a missing file, a compiler error), from its
# logs, so the failure names the file instead of pointing at a log
classlib_errors() {
    local e; e=$(grep -hE 'error CS|[Ee]rror\(s\) in file|not found|does not exist|No such file|cannot find|Error [0-9]+' \
        "$OUT/logs/make-classlibs.log" "$OUT/logs/make-classlibs-$BCL.log" 2>/dev/null | head -20 || true)
    [ -n "$e" ] && printf '\n%s' "$e"
    return 0
}
classlibs() {
    local cs="$CACHE/src/$BRANCH-classlibs" pro="$CACHE/build/$BRANCH/classlibs" key
    local cc="$CLANG -arch $HOSTARCH -isysroot $SDK -mmacosx-version-min=$MINOS"
    local CLRELAX="-Wno-error=int-conversion -Wno-error=incompatible-pointer-types -Wno-error=incompatible-function-pointer-types"
    local clcommon; clcommon=$(printf '%s\n' $COMMON | grep -vx -- '--disable-mcs-build' | tr '\n' ' ')
    local gcf; gcf=$(gcflags "$SRC") || exit 1   # the copy below is of this tree: the same configure
    key=$(buildkey classlibs "$BCL" "$cc" "$CLRELAX" "$clcommon" "$gcf")
    if [ -f "$pro/.done" ] && [ "$(cat "$pro/.done")" = "$key" ] && [ -d "$pro/$BCL" ]; then say "class library $BCL: cached at $pro"; return; fi
    run rm -rf "$cs" "$pro"; run mkdir -p "$pro"
    run cp -R "$SRC" "$cs"
    say "class library $BCL: configure, the runtime and mcs with monolite (this takes a while once)"
    # the C errors clang 16 and later make of old C that are harmless here: pointer types that differ only in what they
    # point to (Xcode's clang 17: boehm-gc.c passes MonoObject ** for void **). An implicit declaration stays an error:
    # on arm64 it would cut a returned pointer to an int (CLRELAX, above)
    # Boehm configured as Unity configures it (COMMON: no thread-local allocation, no parallel marking, no thread
    # discovery). Without them this runtime - the one that runs mcs - crashed in GC_unregister_my_thread_inner as each
    # of mcs's threads ended on arm64; the runtime and compiler builds, which have them, run. Only
    # --disable-mcs-build is left out: this build is the one that makes mcs
    ( cd "$cs" 2>/dev/null || [ "$DRY" = 1 ]
      runlog "$OUT/logs/configure-classlibs.log" env CC="$cc" CXX="${cc/#$CLANG/$CLANGXX}" CFLAGS="-O1 -g $CLRELAX" \
          ./configure --prefix="$pro/prefix" $clcommon --with-unityjit=yes $gcf &&
      runlog "$OUT/logs/monolite.log" make get-monolite-latest &&
      runlog "$OUT/logs/make-classlibs.log" make -j"$JOBS" native_unit_test_dirs= managed_unit_test_dirs= &&
      # the profile for the Windows players (HOST_PLATFORM=win32), as Unity's build.pl makes it after the main build
      # only this profile (PROFILE=unityjit, HOST_PLATFORM=win32 -> lib/unityjit-win32), and no test assemblies
      # (NO_TEST): from mcs's top with no PROFILE every profile was made again, and a test assembly's sources list
      # (System_xtest.dll.sources) names a file this fork's commit does not have, which stopped the whole build
      runlog "$OUT/logs/make-classlibs-$BCL.log" make -C mcs -j"$JOBS" PROFILE="${BCL%-*}" HOST_PLATFORM="${BCL##*-}" NO_TEST=1 ) \
        || die "the class library failed: see $OUT/logs/*classlibs*.log and monolite.log$(classlib_errors)"
    if [ "$DRY" != 1 ]; then
        [ -f "$cs/mcs/class/lib/$BCL/mscorlib.dll" ] || die "the class library build made no $BCL/mscorlib.dll (see $OUT/logs/make-classlibs-$BCL.log)"
        mkdir -p "$pro/$BCL" "$pro/etc/mono/4.5"
        cp -p "$cs/mcs/class/lib/$BCL"/*.dll "$pro/$BCL/"
        # the 4.x runtime reads <config dir>/mono/4.5/machine.config (configuration sections, the web stack's handlers);
        # a legacy game ships only 2.0's
        cp -p "$cs/data/net_4_5/machine.config" "$pro/etc/mono/4.5/machine.config" || die "no data/net_4_5/machine.config in the fork"
        printf '%s\n' "$key" > "$pro/.done"
    fi
}
if [ -n "$BCL" ]; then
    classlibs
    # the game's own assemblies with the library's in place of its 2.0 framework copies (tools/unity.py legacy-bcl)
    run rm -rf "$OUT/managed-in" "$OUT/etc"
    if [ "$DRY" = 1 ]; then run python3 -I -B "$H/tools/unity.py" legacy-bcl "$MANAGED" "$CACHE/build/$BRANCH/classlibs/$BCL" "$OUT/managed-in"
    else
        python3 -I -B "$H/tools/unity.py" legacy-bcl "$MANAGED" "$CACHE/build/$BRANCH/classlibs/$BCL" "$OUT/managed-in" > "$OUT/bcl.json" || die "legacy-bcl failed"
        # (no backslash inside an f-string: the Mac's own python3 is 3.9, which refuses one, and this line said nothing)
        say "class library: $(python3 -I -c 'import json,sys; j=json.load(open(sys.argv[1])); print("%d framework assemblies replaced, %d added, %d of the game kept" % (len(j["replace"]), len(j["add"]), len(j["keep"])))' "$OUT/bcl.json")"
        cp -R "$CACHE/build/$BRANCH/classlibs/etc" "$OUT/etc"
    fi
    MANAGED="$OUT/managed-in"
fi

# ---- 3 + 4. per arch: runtime, compiler, AOT images ----------------------------------------------------------------
mkdir -p "$OUT/managed" "$OUT/runtime"
run cp -p "$MANAGED"/*.dll "$OUT/managed/"
# corlib first: every other image refers to it, and the compiler loads its image to compile the rest
ASMS=$(cd "$MANAGED" && { ls mscorlib.dll 2>/dev/null; ls *.dll | { grep -vx mscorlib.dll || true; }; })   # a game with corlib alone: grep finding nothing is no failure
FAILED=0
for a in $ARCHES; do
    RT="$CACHE/build/$BRANCH/prefix-runtime-$a"; CP="$CACHE/build/$BRANCH/prefix-compiler-$a"
    build runtime "$a" "$RT"
    build compiler "$a" "$CP"
    LIB=$(findlib "$RT"); [ -n "$LIB" ] || [ "$DRY" = 1 ] || die "runtime $a: no Mono runtime library in $RT"
    LIB=${LIB:-$( [ "$TARGET" = win32 ] && echo "$RT/bin/libmonobdwgc-2.0.dll" || echo "$RT/lib/libmonobdwgc-2.0.dylib" )}
    check_nojit "$LIB"
    MONO=$(findmono "$CP"); [ -n "$MONO" ] || die "compiler $a: no mono executable in $CP/bin"
    run mkdir -p "$OUT/obj/$a"
    for x in $ASMS; do
        log="$OUT/logs/aot-$a-$x.log"
        # full: every method, wrapper and trampoline the program can reach, nothing left to a JIT or an interpreter
        # (the runtime has neither; the bridge sets MONO_AOT_MODE_FULL);
        # gsharedvt: one shared body for generic code over value types the compiler cannot see (the usual hole of
        # full AOT); the trampoline counts are sized for a large game (the defaults run out in UnityEngine)
        # Mono 2.6 has neither gsharedvt nor print-skipped (what it leaves out it says in the log as it goes)
        if [ "$FLAVOUR" = legacy ]; then opt=(); aot="full,asmonly,outfile=$OUT/obj/$a/$x.s,nimt-trampolines=4096,ntrampolines=16384,nrgctx-trampolines=16384"
        else opt=(-O=gsharedvt); aot="full,asmonly,print-skipped,outfile=$OUT/obj/$a/$x.s,nimt-trampolines=4096,ntrampolines=16384,nrgctx-trampolines=16384,ngsharedvt-trampolines=8192"; fi
        if ! runlog "$log" env MONO_PATH="$MANAGED" "$MONO" ${opt[@]+"${opt[@]}"} --aot="$aot" "$MANAGED/$x"; then
            say "AOT $a $x: FAILED (see $log)"; FAILED=$((FAILED + 1)); continue
        fi
        if [ "$TARGET" = win32 ]; then
            # a 32-bit Windows DLL named as the runtime looks for it on Windows (<image name>.dll); the runtime finds
            # its tables by GetProcAddress, so every symbol is exported
            run "$MGP-gcc" -c "$OUT/obj/$a/$x.s" -o "$OUT/obj/$a/$x.o"
            run "$MGP-gcc" -shared -static-libgcc -Wl,--export-all-symbols -o "$OUT/obj/$a/$x.dll" "$OUT/obj/$a/$x.o"
            continue
        fi
        run "$CLANG" -arch "$a" -isysroot "$SDK" -mmacosx-version-min="$MINOS" -c "$OUT/obj/$a/$x.s" -o "$OUT/obj/$a/$x.o"
        run "$CLANG" -arch "$a" -isysroot "$SDK" -mmacosx-version-min="$MINOS" -dynamiclib -undefined dynamic_lookup \
            -install_name "@rpath/$x.dylib" -o "$OUT/obj/$a/$x.dylib" "$OUT/obj/$a/$x.o"
    done
    # the 32-bit runtime goes under the name the engine loads; the images beside their assemblies; nothing to join
    if [ "$TARGET" = win32 ]; then
        run cp -p "$LIB" "$OUT/runtime/mono-2.0-bdwgc.dll"
        if [ -n "$BCL" ]; then
            # a legacy engine loads X_Data/Mono/mono.dll: DAISY's shim under that name, over the runtime beside it
            # (tools/unity_legacy32.py: every function passed on, the legacy ones MBE changed or lacks answered)
            run mkdir -p "$OUT/obj/$a/shim"
            run python3 -I -B "$H/tools/unity_legacy32.py" "$(J folder)/$(J engine)" "$LIB" "$OUT/obj/$a/shim"
            run "$MGP-gcc" -shared -O2 -static-libgcc -o "$OUT/runtime/mono.dll" "$OUT/obj/$a/shim/shim.c" "$OUT/obj/$a/shim/stubs.s" "$OUT/obj/$a/shim/mono.def"
        fi
        for x in $ASMS; do [ -f "$OUT/obj/$a/$x.dll" ] || [ "$DRY" = 1 ] && run cp -p "$OUT/obj/$a/$x.dll" "$OUT/managed/$x.dll"; done
        continue
    fi
    run cp -p "$LIB" "$OUT/runtime/$(basename "$LIB").$a"
    PH=$(ls "$RT"/lib/libMonoPosixHelper.dylib 2>/dev/null || true); [ -n "$PH" ] && run cp -p "$PH" "$OUT/runtime/libMonoPosixHelper.dylib.$a"
done

# one universal file per output, beside the assembly it belongs to (the runtime opens <assembly>.dylib)
for x in $ASMS; do
    [ "$TARGET" = win32 ] && break
    parts=(); for a in $ARCHES; do [ -f "$OUT/obj/$a/$x.dylib" ] || [ "$DRY" = 1 ] && parts+=("$OUT/obj/$a/$x.dylib"); done
    [ ${#parts[@]} -gt 0 ] && run lipo -create -output "$OUT/managed/$x.dylib" "${parts[@]}"
done
for f in libmonobdwgc-2.0.dylib libmonoboehm-2.0.dylib libmono-2.0.dylib libmono.0.dylib libMonoPosixHelper.dylib; do
    parts=(); for a in $ARCHES; do [ -f "$OUT/runtime/$f.$a" ] && parts+=("$OUT/runtime/$f.$a"); done
    [ ${#parts[@]} -gt 0 ] || continue
    run lipo -create -output "$OUT/runtime/$f" "${parts[@]}"
    run install_name_tool -id "@rpath/$f" "$OUT/runtime/$f"
done

# ---- 5. manifest and the work list ----------------------------------------------------------------------------------
if [ "$DRY" = 0 ]; then
    {
        echo "unity $VER"; echo "fork $REPO $BRANCH $COMMIT"; echo "arches $ARCHES"; echo "gc $(gcflags)"; echo "noexec $(noexec_flags | tr '\n' ' ')"
        echo "flavour $GAMEFLAVOUR runtime ${RUNTIME:-own} bcl ${BCL:-game} target $TARGET"
        ( cd "$OUT" && find runtime managed -type f \( -name '*.dylib' -o -name '*.dll.dll' -o -name 'mono-2.0-bdwgc.dll' \) -print0 | sort -z | xargs -0 shasum -a 256 )
    } > "$OUT/manifest.txt"
    # mono prints one "Compiled: N/M ... Failed: K" style line per image and, with print-skipped, each method left out
    grep -h -E 'Compiled:|Skip|FAILED|Failed' "$OUT"/logs/aot-*.log > "$OUT/skipped.txt" 2>/dev/null || true
    say "images: $(ls "$OUT"/managed/*.dll.dylib "$OUT"/managed/*.dll.dll 2>/dev/null | wc -l | tr -d ' ') of $(echo $ASMS | wc -w | tr -d ' ') assemblies; assemblies that failed: $FAILED"
    say "methods not compiled ahead of time: $(grep -c -i 'skip' "$OUT/skipped.txt" || true) (list: $OUT/skipped.txt)"
fi
[ "$FAILED" = 0 ] || die "$FAILED assemblies did not compile; the game cannot run without every image"
if [ "$TARGET" = win32 ]; then say "done: $OUT/runtime/mono-2.0-bdwgc.dll (the 32-bit Windows runtime)$( [ -n "$BCL" ] && echo ', $OUT/runtime/mono.dll (the legacy engine'"'"'s shim)' || true) and $OUT/managed/*.dll.dll (the images): rewrite them with the engine (docs/UNITY.md 7)"
else say "done: $OUT/runtime (the Mac runtime), $OUT/managed (assemblies + their images)"; fi
