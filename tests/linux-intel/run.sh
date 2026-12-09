#!/bin/bash
# tests/linux-intel/run.sh [work folder]: every Linux proof and app DAISY 1.3 must pass on an Intel Mac, built for x86_64
# and run natively there, one after another, then a PASS/FAIL table. Run it on the Intel Mac itself, from the worktree
# (it refuses Apple silicon: there the x86_64 slice runs under Rosetta, which is not the Intel proof).
#
#   elf2mac selftest   tools/elf2mac.py --selftest: the no-libc probes of every route (x86-64, i386, arm64, armhf,
#                      riscv64, ppc64le, mips64el, mipsel), each slice for this Mac, and the packaging/bridge arms
#   x86-64 suite       tests/linux/build.sh: static, threads, xstate, signals, dynamic, i386 static, and the glibc set
#                      (hello, C, C++, dlopen, SDL2, SDL2+GL, audio, Vulkan, Xlib, GLX, XCB) against a Debian amd64
#                      root this script fetches (pinned snapshot, every package SHA-256 checked: elf2mac debfetch)
#   i386 glibc         tests/linux/dyn32/proof.sh
#   arm64 glibc        tests/linux-a64/glibc/proof.sh <work> x86_64
#   armhf              tests/linux-arm32/proof.sh <work> x86_64 all (static probe, glibc set, routines)
#   glift glibc        tests/linux-glift/glibc/proof.sh <riscv64|ppc64le|mips64el|mipsel> <static|dynamic> <work> x86_64
#   Blob Wars          Debian's blobwars (amd64) with its Depends, converted for x86_64, run for APP_SECS seconds
#   mousepad           Debian's mousepad (amd64, GTK3) the same way
#
# An app passes when it is still running after APP_SECS seconds (default 30) and its log has no memory fault, crash or
# missing-library line; it is then stopped. Apps draw windows: run this from a logged-in session on the Mac (Terminal,
# or Screen Sharing), not from a plain ssh shell, or the app rows read FAIL for want of a window server.
# Needs (tools/preflight.sh checks them first, and that the work folder is absolute and fresh): the Mac's clang, ld.lld
# (DAISY_LLVM: an LLVM folder with bin/ld.lld; else ~/toolchains/llvm-22.1.8, ~/toolchains/llvm-mingw-20261202, Homebrew's), a Python with capstone (DAISY_PY), network access to snapshot.debian.org and github.com
# (the pinned SDL2 and MoltenVK, tools/elf2mac.py MAC_LIBS; DAISY_SDL2 to use another). ONLY=<row name substring> runs the matching rows only.
# Exit status 0 only when every row is PASS.
set -u
D="$(cd "$(dirname "$0")/../.." && pwd)"; cd "$D" || exit 2
W="${1:-$D/build/linux-intel}"; mkdir -p "$W"; W="$(cd "$W" && pwd)"
PY="${DAISY_PY:-python3}"; export DAISY_PY="$PY"; APP_SECS="${APP_SECS:-30}"; ONLY="${ONLY:-}"
if [ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ]; then echo "run.sh: this is Apple silicon; run it on the Intel Mac"; exit 2; fi
# ld.lld: the first of DAISY_LLVM, ~/toolchains/llvm-22.1.8, ~/toolchains/llvm-mingw-20261202,
# Homebrew's. Only ld.lld is put on PATH, through a folder of its own (a toolchain's clang - llvm-mingw's targets
# Windows - must not replace the Mac's), and DAISY_LLVM names that folder for preflight and the scripts below.
for b in ${DAISY_LLVM:+"$DAISY_LLVM/bin"} "$HOME/toolchains/llvm-22.1.8/bin" "$HOME/toolchains/llvm-mingw-20261202/bin" /usr/local/opt/llvm/bin /usr/local/opt/lld/bin; do
    if [ -x "$b/ld.lld" ]; then mkdir -p "$W/lld/bin"; ln -sf "$b/ld.lld" "$W/lld/bin/ld.lld"; export DAISY_LLVM="$W/lld" PATH="$W/lld/bin:$PATH"; break; fi
done
bash "$D/tools/preflight.sh" "$D" "$W" capstone lld gui || exit 1
echo "run.sh: $(sw_vers -productVersion) $(uname -m); python $("$PY" -c 'import sys; print(sys.version.split()[0])'); ld.lld $(command -v ld.lld || echo MISSING); work $W"
LOGS="$W/logs"; mkdir -p "$LOGS"; ROWS=()

row() {   # row <name> <PASS|FAIL|UNKNOWN> <detail>
    ROWS+=("$(printf '%-26s %-8s %s' "$1" "$2" "$3")"); echo "== $1: $2 $3"
}
want() { [ -z "$ONLY" ] || case "$1" in *"$ONLY"*) return 0;; *) return 1;; esac; }

script_row() {   # script_row <name> <log> <command...>: the row from the command's exit status and its PASS/FAIL/UNKNOWN lines
    local n="$1" log="$2"; shift 2
    want "$n" || return 0
    echo "== $n: $*"; local t0=$SECONDS
    "$@" > "$log" 2>&1; local rc=$?
    local p f u; p=$(grep -cE '(^| )PASS|^ok ' "$log"); f=$(grep -cE '(^| )FAIL' "$log"); u=$(grep -E '^UNKNOWN' "$log" | grep -cv '^UNKNOWN glibc i386')   # the i386 glibc row runs that proof
    local det="$p pass, $f fail, $u unknown, $((SECONDS - t0)) s; $log"
    if [ $rc != 0 ] || [ "$f" != 0 ]; then row "$n" FAIL "exit $rc, $det; $(grep -m1 -E '(^| )FAIL' "$log" | cut -c1-120)"
    elif [ "$u" != 0 ]; then row "$n" UNKNOWN "$det; $(grep '^UNKNOWN' "$log" | grep -v '^UNKNOWN glibc i386' | head -1 | cut -c1-120)"
    else row "$n" PASS "$det"; fi
}

# a Debian amd64 root for the x86-64 glibc set's compiles and its userland (named packages only, pinned and checked)
debroot() {
    local R="$W/debroot-amd64"
    [ -e "$R/usr/lib/x86_64-linux-gnu/libc.so.6" ] && [ -e "$R/.run-sh-done" ] && { echo "$R"; return 0; }
    "$PY" -B tools/elf2mac.py debfetch amd64 "$R" \
        libc6 libc6-dev libcrypt1 libcrypt-dev libgcc-s1 libgcc-14-dev libstdc++6 libstdc++-14-dev linux-libc-dev hello \
        libsdl2-2.0-0 libsdl2-dev libgl1 libgl-dev libglx0 libglx-dev libegl1 libegl-dev libopengl0 libopengl-dev libglvnd0 \
        libasound2t64 libasound2-dev libpulse0 libpulse-dev libvulkan1 libvulkan-dev \
        libx11-6 libx11-dev libxext6 libxext-dev libxcb1 libxcb1-dev libxau6 libxau-dev libxdmcp6 libxdmcp-dev x11proto-dev \
        > "$LOGS/debroot.log" 2>&1 || { tail -3 "$LOGS/debroot.log" >&2; return 1; }
    touch "$R/.run-sh-done"; echo "$R"
}

app_row() {   # app_row <name> <Debian package>
    local n="$1" pkg="$2" A="$W/app-$2"; want "$n" || return 0
    echo "== $n: Debian $pkg (amd64) converted for x86_64"; local t0=$SECONDS
    rm -rf "$A"; mkdir -p "$A"
    "$PY" -B tools/elf2mac.py debfetch amd64 "$A/deb" --deb "$pkg" > "$LOGS/$pkg-fetch.log" 2>&1 \
        || { row "$n" FAIL "fetch: $(tail -1 "$LOGS/$pkg-fetch.log" | cut -c1-120)"; return; }
    local deb; deb=$(ls "$A"/deb/*.deb | head -1)
    "$PY" -B tools/elf2mac.py unpack "$deb" "$A/root" > "$A/unpack.json" 2> "$LOGS/$pkg-unpack.log" \
        || { row "$n" FAIL "unpack: $(tail -1 "$LOGS/$pkg-unpack.log" | cut -c1-120)"; return; }
    local prog; prog=$("$PY" -c 'import json,sys; j=json.loads(open(sys.argv[1]).read().strip().splitlines()[-1]); print(j.get("program") or "")' "$A/unpack.json")
    [ -n "$prog" ] || { row "$n" FAIL "unpack named no program ($A/unpack.json)"; return; }
    "$PY" -B tools/elf2mac.py build "$A/root/$prog" "$A/out" --name "$pkg" --root "$A/root" --arch x86_64 > "$LOGS/$pkg-build.log" 2>&1
    [ -x "$A/out/$pkg" ] || { row "$n" FAIL "build: $(grep -m1 -E 'PROBLEM|elf2mac:|rror|not lifted' "$LOGS/$pkg-build.log" | cut -c1-120); $LOGS/$pkg-build.log"; return; }
    local bs=$((SECONDS - t0)) run="$LOGS/$pkg-run.log"
    ( cd "$A/root" && exec env LX_PKG_ROOT="$A/root" DAISY_X11_TRACE=1 "$A/out/$pkg" ) > "$run" 2>&1 &
    local pid=$! k=0
    while [ $k -lt "$APP_SECS" ] && kill -0 $pid 2>/dev/null; do sleep 1; k=$((k + 1)); done
    local alive=0; kill -0 $pid 2>/dev/null && alive=1
    [ $alive = 1 ] && { kill $pid 2>/dev/null; sleep 1; kill -9 $pid 2>/dev/null; }
    wait $pid 2>/dev/null; local st=$?
    local bad; bad=$(grep -m1 -iE 'memory fault|CRASH|was not found|cannot be preloaded|Segmentation|Abort trap' "$run" | cut -c1-120)
    if [ $alive = 1 ] && [ -z "$bad" ]; then row "$n" PASS "ran ${APP_SECS} s, stopped; build $bs s; $run"
    elif [ $alive = 1 ]; then row "$n" FAIL "ran ${APP_SECS} s but: $bad; $run"
    else row "$n" FAIL "exited after $k s, status $st: ${bad:-$(tail -1 "$run" | cut -c1-100)}; $run"; fi
}

script_row "elf2mac selftest" "$LOGS/selftest.log" "$PY" -B tools/elf2mac.py --selftest
if want "x86-64 suite"; then
    if R=$(debroot); then script_row "x86-64 suite" "$LOGS/x64.log" env DAISY_DEBROOT="$R" bash tests/linux/build.sh "$W/x64"
    else row "x86-64 suite" FAIL "the Debian amd64 root could not be fetched: $LOGS/debroot.log"; fi
fi
script_row "i386 glibc" "$LOGS/dyn32.log" bash tests/linux/dyn32/proof.sh "$W/dyn32"
script_row "arm64 glibc" "$LOGS/a64.log" bash tests/linux-a64/glibc/proof.sh "$W/a64" x86_64
script_row "armhf all" "$LOGS/arm32.log" bash tests/linux-arm32/proof.sh "$W/arm32" x86_64 all
for m in riscv64 ppc64le mips64el mipsel; do for k in static dynamic; do
    script_row "glift $m $k" "$LOGS/glift-$m-$k.log" bash tests/linux-glift/glibc/proof.sh "$m" "$k" "$W/glift-$m-$k" x86_64
done; done
# the Mac's SDL2 (and MoltenVK) for the bridges: the pinned universal builds DAISY.app ships, fetched and SHA-256
# checked into DAISY's cache (tools/elf2mac.py MAC_LIBS); the conversion fetches them too, this only makes the row's
# failure say so early. DAISY_SDL2 still names another file
if want "Blob Wars" && ! "$PY" -B -c "import sys; sys.path.insert(0, 'tools'); import elf2mac as E; E.mac_libs({'sdl2', 'vulkan'})" > "$LOGS/mac-libs.log" 2>&1; then
    row "Blob Wars" FAIL "the pinned SDL2 could not be fetched: $(tail -1 "$LOGS/mac-libs.log" | cut -c1-120)"
else app_row "Blob Wars" blobwars; fi
app_row "mousepad" mousepad

echo; echo "DAISY 1.3 Linux on Intel ($(sw_vers -productVersion), $(date -u +%Y-%m-%dT%H:%MZ)):"
printf '%-26s %-8s %s\n' row result detail; fails=0
for r in "${ROWS[@]}"; do echo "$r"; case "$r" in *" PASS "*) ;; *) fails=$((fails + 1));; esac; done
echo "$((${#ROWS[@]} - fails)) of ${#ROWS[@]} PASS"; [ $fails = 0 ]
