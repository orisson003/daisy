#!/bin/bash
# tests/linux/qt/run.sh [work dir] [app...]: Qt programs from Debian 13 amd64 converted and driven (docs/LINUX.md 5c).
# Apps: juffed (Qt 5) and featherpad (Qt 6) by default. Needs an Apple-silicon Mac with room for the lift (each app is
# about 50 modules), Python's capstone, and network for the Debian packages (pinned index, each package checked).
# DAISY_X11_TEST drives each program from inside (linux/lx_x11.c, the test hook): typing, Command-S (Control+S to the
# program), the clipboard both ways through the Mac's pasteboard, a resize, a picture of the window.
#
# Pass criteria, per app, from its own output and files:
#   build        elf2mac build reports nothing unresolved and makes the program
#   runs         still running at the end of the script's steps (no stop by name, no fault)
#   drew         x11: xcb_map_window over 200x200, and an xcb_put_image into a window with over 1,000 pixels unlike the first
#   typed+saved  the file the editor opened starts with what was typed (keys reached the editor, Command-S saved)
#   copy out     the Mac's pasteboard holds the file's text after Select All + Copy (the program's copy reached the Mac)
#   paste in     text put on the Mac's pasteboard is in the saved file after Paste + Save (the Mac's copy reached the program)
#   resize       the window's picture after a resize to 900x700 is 900x700 and not blank
#   shown        (a session with a window server, or this user at the console) the same, with the window on screen
set -u
H=$(cd "$(dirname "$0")/../../.." && pwd)
W=${1:-$(mktemp -d "${TMPDIR:-/private/var/tmp}/qt.XXXXXX")}; mkdir -p "$W"; W=$(cd "$W" && pwd -P); shift || true
bash "$H/tools/preflight.sh" "$H" "$W" capstone lld || exit 2   # the machine ready before a long run (tools/preflight.sh)
APPS=(juffed featherpad); [ $# -gt 0 ] && APPS=("$@")
[ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ] || { echo "SKIP: not an Apple silicon Mac"; exit 0; }
PY=python3; FAILS=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; FAILS=$((FAILS + 1)); }
bounded() { /usr/bin/perl -e 'alarm shift; exec @ARGV' "$@"; }
gui=0; /bin/launchctl managername 2>/dev/null | grep -q Aqua && gui=1
console=0; [ "$(/usr/bin/stat -f %Su /dev/console 2>/dev/null)" = "$(id -un)" ] && console=1

for app in "${APPS[@]}"; do
    A="$W/$app"; mkdir -p "$A"
    # the package, checked against the pinned Debian index, then its closure (elf2mac unpack fetches and checks each)
    "$PY" -I -B -c "
import sys, hashlib, urllib.request; sys.path.insert(0, '$H/tools'); import elf2mac
idx, _ = elf2mac.deb_index('amd64'); d = idx[sys.argv[1]]
b = urllib.request.urlopen(urllib.request.Request(f'https://snapshot.debian.org/archive/debian/{elf2mac.DEBIAN_SNAPSHOT}/{d[\"Filename\"]}', headers={'User-Agent': 'DAISY'}), timeout=300).read()
assert hashlib.sha256(b).hexdigest() == d['SHA256'], 'not the indexed package'
open(sys.argv[2], 'wb').write(b)" "$app" "$A/$app.deb" || { fail "$app: the package could not be fetched"; continue; }
    [ -d "$A/root/usr/bin" ] || "$PY" -I -B "$H/tools/elf2mac.py" unpack "$A/$app.deb" "$A/root" > "$A/unpack.json" 2> "$A/unpack.err" \
        || { fail "$app: unpack ($(tail -2 "$A/unpack.err" | tr '\n' ' '))"; continue; }
    if ! bounded 21600 "$PY" -I -B "$H/tools/elf2mac.py" build "$A/root/usr/bin/$app" "$A/out" --root "$A/root" --arch arm64 --name "$app" > "$A/build.log" 2>&1; then
        fail "$app: build ($(grep -E 'unresolved|PROBLEM|elf2mac:' "$A/build.log" | tail -3 | tr '\n' ' ' | cut -c1-300))"; continue; fi
    if grep -q 'unresolved' "$A/build.log"; then fail "$app: build: $(grep -m1 unresolved "$A/build.log" | cut -c1-200)"; else pass "$app: build, nothing unresolved"; fi
    BIN="$A/out/$app"
    # the drive: the editor opens a file of its own; type, save, select all + copy (out to the Mac), the Mac's text
    # pasted at the end and saved, a resize, pictures
    F="$A/edit.txt"; printf 'hello from the file\n' > "$F"
    STEPS="12000:#$A/first.ppm,tabc ,^s,w1500,^a,^c,w800,P$A/copied.txt,kEnd,p MAC-PASTED,^v,^s,w1500,z900x700,w1500,#$A/resized.ppm"
    run() {   # run <tag> <hidden 1/0>
        local tag=$1 hid=$2
        if [ "$hid" = 1 ]; then
            (cd "$A" && DAISY_X11_HIDDEN=1 DAISY_X11_TRACE=1 DAISY_X11_TEST="$STEPS" bounded 60 "$BIN" "$F" > "$A/$tag.out" 2> "$A/$tag.err"); echo $? > "$A/$tag.rc"
        else
            # a shown window from a session without one of its own: an app around the program, through LaunchServices
            local B="$A/$app-shown.app/Contents"; mkdir -p "$B/MacOS"; cp "$BIN" "$B/MacOS/$app"
            printf '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict><key>CFBundleExecutable</key><string>%s</string><key>CFBundleIdentifier</key><string>test.daisy.qt.%s</string><key>LSEnvironment</key><dict><key>DAISY_X11_TRACE</key><string>1</string><key>DAISY_X11_TEST</key><string>%s</string></dict></dict></plist>\n' "$app" "$app" "$STEPS" > "$B/Info.plist"
            codesign -s - -f --deep "$A/$app-shown.app" >/dev/null 2>&1
            /usr/bin/open -n --stdout "$A/$tag.out" --stderr "$A/$tag.err" "$A/$app-shown.app" --args "$F"
            sleep 60
            # still running at the end of the steps (the hidden run's criterion: alive at its 60 s stop), then stopped;
            # the process is found by its full path in this test's folder, the grep itself left out
            local pids; pids=$(ps -Axo pid=,command= | grep -F "$B/MacOS/$app" | grep -v grep | awk '{print $1}')
            if [ -n "$pids" ]; then echo 142 > "$A/$tag.rc"; kill $pids; else echo 1 > "$A/$tag.rc"; fi
        fi
    }
    judge() {   # judge <tag>
        local tag=$1 E="$A/$tag.err"
        [ "$(cat "$A/$tag.rc")" = 142 ] && pass "$app [$tag]: still running when the steps ended (stopped at 60 s)" \
            || fail "$app [$tag]: ended early (status $(cat "$A/$tag.rc")): $(grep -m2 -E 'stops|fault|signal|could not load the Qt platform' "$E" | tr '\n' ' ' | cut -c1-300)"
        local m; m=$(grep -E '^x11: xcb_map_window' "$E" | awk '{split($4, a, "x"); if (a[1] > 200 && a[2] > 200) print}' | head -1)
        local p; p=$(grep -E '^x11: xcb_put_image' "$E" | awk '{if ($8 + 0 > 1000) print}' | head -1)
        [ -n "$m" ] && [ -n "$p" ] && pass "$app [$tag]: drew (${m#x11: }; ${p#x11: })" || fail "$app [$tag]: no window over 200x200 drawn (map: ${m:-none}; image: ${p:-none})"
        grep -q '^abc hello from the file' "$F" && pass "$app [$tag]: typed and saved: $(head -1 "$F")" || fail "$app [$tag]: the file starts \"$(head -1 "$F")\""
        grep -q 'hello from the file' "$A/copied.txt" 2>/dev/null && pass "$app [$tag]: copy out: the Mac's pasteboard holds the program's text" \
            || fail "$app [$tag]: copy out: the pasteboard held \"$(head -c 80 "$A/copied.txt" 2>/dev/null)\""
        grep -q 'MAC-PASTED' "$F" && pass "$app [$tag]: paste in: the Mac's text is in the saved file" || fail "$app [$tag]: paste in: not in the file"
        local sz; sz=$(head -c 20 "$A/resized.ppm" 2>/dev/null | sed -n 2p)
        if [ "$sz" = "900 700" ] && [ "$(tail -c +16 "$A/resized.ppm" | LC_ALL=C tr -d '\000' | wc -c)" -gt 10000 ]; then pass "$app [$tag]: resize to 900x700, not blank"
        else fail "$app [$tag]: resize: picture ${sz:-missing}"; fi
    }
    printf 'hello from the file\n' > "$F"; run hidden 1; judge hidden
    if [ $gui = 1 ] || [ $console = 1 ]; then printf 'hello from the file\n' > "$F"; run shown 0; judge shown
    else echo "SKIP $app [shown]: no window server here and $(id -un) is not logged in at the console"; fi
done
echo "qt: $FAILS failed (work: $W)"
exit "$FAILS"
