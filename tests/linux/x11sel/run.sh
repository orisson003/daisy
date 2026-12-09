#!/bin/sh
# tests/linux/x11sel/run.sh [work folder]: builds selftest.c with the X11 layer (linux/lx_x11.c, lx_x11mac.m,
# lx_common.c) for this Mac and runs it: selections, the clipboard with the Mac's pasteboard (text, HTML, PNG, INCR
# both ways), PRIMARY, drag and drop. Small: three compiles and a run of a few seconds, hidden windows, a private
# pasteboard. X11 headers: DAISY_X11_INC (a folder holding X11/, xcb/, GL/, KHR/), else Debian's, fetched once into
# DAISY's cache (tools/elf2mac.py debfetch: pinned, SHA-256 checked). lx_x11.c is compiled with LX_X11_REQUIRE: with no
# headers it is an error, never a layer compiled to nothing (which once passed a "compiles clean" check).
set -e
here=$(cd "$(dirname "$0")" && pwd); top=$(cd "$here/../../.." && pwd)
W=${1:-$top/build/x11sel}; mkdir -p "$W"; W=$(cd "$W" && pwd); PY=${DAISY_PY:-python3}
bash "$top/tools/preflight.sh" "$top" "$W" || exit 1   # an absolute, fresh work folder (logs stay in it), bash, disk
hc=${DAISY_X11_HEADERS:-$HOME/Library/Caches/DAISY/linux-kit/x11-headers}
inc=${DAISY_X11_INC:-$hc/usr/include}
if [ ! -e "$inc/X11/Xlib.h" ]; then
    "$PY" -B "$top/tools/elf2mac.py" debfetch amd64 "$hc" libx11-dev x11proto-dev libxcb1-dev libxext-dev libgl-dev \
        libglx-dev libegl-dev libxau-dev libxdmcp-dev > "$W/fetch.log" 2>&1 || { tail -3 "$W/fetch.log"; echo "x11sel: FAIL (headers)"; exit 1; }
    inc=$hc/usr/include
fi
L=$top/linux; cc="clang -mmacosx-version-min=14.4 -O1 -I $L -I $inc"
$cc -DLX_X11_REQUIRE -c "$L/lx_x11.c" -o "$W/lx_x11.o"
# negative control: without the headers the same compile must stop
if clang -mmacosx-version-min=14.4 -DLX_X11_REQUIRE -fsyntax-only -I "$L" "$L/lx_x11.c" 2>/dev/null; then echo "x11sel: FAIL (lx_x11.c compiled without X11 headers)"; exit 1; fi
$cc -fno-objc-arc -c "$L/lx_x11mac.m" -o "$W/lx_x11mac.o"
$cc -c "$L/lx_common.c" -o "$W/lx_common.o"
$cc -Wall "$here/selftest.c" "$W/lx_x11.o" "$W/lx_x11mac.o" "$W/lx_common.o" -o "$W/x11sel" \
    -framework Cocoa -framework QuartzCore -framework CoreText -framework OpenGL
"$W/x11sel" & pid=$!
# the watchdog's sleep is its own child, ended with the watchdog by its TERM trap, and the watchdog holds none of this
# script's output: killing a "( sleep N; ... ) &" subshell left its sleep running with the script's stdout open, and
# a caller reading through a pipe (| tail) waited the whole N seconds (a Transmission run hung 4 h that way)
( trap 'kill "$s" 2>/dev/null; exit 0' TERM; sleep 60 & s=$!; wait "$s"; kill $pid 2>/dev/null ) </dev/null >/dev/null 2>&1 & guard=$!
wait $pid; rc=$?; kill $guard 2>/dev/null || true
[ $rc = 0 ] && echo "x11sel: PASS" || echo "x11sel: FAIL (exit $rc)"
exit $rc
