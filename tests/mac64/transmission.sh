#!/bin/bash
# tests/mac64/transmission.sh [DAISY.app] [out dir]: a real Intel-only Mac app, rewritten for Apple silicon through
# DAISY's own convert.sh and driven from inside with M64_TEST (runtime/m64/m64test.m). Transmission 3.00 (GPL; its
# release disk image pinned below; every Mach-O in it x86_64 only: the app, Sparkle.framework and its helpers, a Quick
# Look plug-in). Needs an Apple-silicon Mac with someone logged in at its screen (the app opens windows), DAISY.app
# (app/build_app.sh; this checkout's mac64 route is copied into a copy of it), and network for the disk image.
#
# The drive and its pass criteria, each read from the app's own output:
#   1 the first-launch alert ("I Accept") is answered
#   2 the main window ("Transmission") is shown
#   3 a .torrent made here from a local file (tests/mac64/mktorrent.py: 300,000 bytes, no third-party download) is
#     opened, added, and the app's own list of torrents holds its name and size (the delegate's fTorrents.name and
#     .size: bencode parsed, SHA-1 through LibreSSL standing in for OpenSSL 0.9.8)
#   4 Preferences opens (its "General" window)
#   5 Quit ends the app with exit status 0 (the quit-with-transfers alert answered)
set -u
H=$(cd "$(dirname "$0")/../.." && pwd)
APP="${1:-/Applications/DAISY.app}"; [ -e "$APP/Contents/Resources/convert.sh" ] || APP="$H/build/DAISY.app"
O="${2:-$H/.scratch/transmission}"
URL=https://github.com/transmission/transmission/releases/download/3.00/Transmission-3.00.dmg
SHA=f9984b6ba51a02bb8f880c538b28e2c7d6a3b7a22257a166cc3e1d55a133ab34
[ -e "$APP/Contents/Resources/convert.sh" ] || { echo "transmission: no DAISY.app (give its path; app/build_app.sh builds one)"; exit 2; }
[ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ] || { echo "SKIP: not an Apple silicon Mac"; exit 0; }
uid=$(id -u)
launchctl print "gui/$uid" >/dev/null 2>&1 || { echo "transmission: nobody is logged in at this Mac's screen (gui/$uid): a window cannot open"; exit 2; }
mkdir -p "$O"; O=$(cd "$O" && pwd -P)
bash "$H/tools/preflight.sh" "$H" "$O" capstone gui || exit 2   # the machine ready before a long run (tools/preflight.sh)
rm -rf "$O/games" "$O/apps" "$O/work" "$O/DAISY.app"; mkdir -p "$O/games" "$O/apps" "$O/work"
FAILS=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; FAILS=$((FAILS + 1)); }

# the pinned disk image
D="$O/Transmission-3.00.dmg"
if [ ! -f "$D" ] || [ "$(shasum -a 256 "$D" | cut -d' ' -f1)" != "$SHA" ]; then
    curl -sL -o "$D.part" "$URL" || { echo "transmission: the download failed"; exit 1; }
    [ "$(shasum -a 256 "$D.part" | cut -d' ' -f1)" = "$SHA" ] || { echo "transmission: the disk image is not the pinned one"; rm -f "$D.part"; exit 1; }
    mv "$D.part" "$D"
fi

# DAISY.app with this checkout's mac64 route in it
cp -R "$APP" "$O/DAISY.app" || exit 1
R="$O/DAISY.app/Contents/Resources"
cp "$H/app/convert.sh" "$R/convert.sh" && chmod +x "$R/convert.sh" || exit 1
rsync -a --exclude __pycache__ --exclude '*.pyc' "$H/runtime" "$H/pe2mac" "$R/kit/" || exit 1
for t in build_m64.py m64sigs.py cxx_kit.py rt_swap.py m64_rtapp.sh intake.py; do cp "$H/tools/$t" "$R/kit/tools/" || exit 1; done
echo "transmission: converting with $R/convert.sh (the lift is long)"
set -m
DAISY_TITLE=Transmission DAISY_GAMES="$O/games" DAISY_APPS="$O/apps" DAISY_WORK="$O/work" "$R/convert.sh" "$D" > "$O/convert.log" 2>&1 &
cp_=$!
# the watchdog's sleep is its own child: killing the subshell left it running for 4 h with this script's stdout, and a
# caller reading the output through a pipe (| tail) waited for it. It is ended with the watchdog, and holds no output.
( trap 'kill "$s" 2>/dev/null; exit 0' TERM; sleep 14400 & s=$!; wait "$s"
  kill -TERM -- "-$cp_" 2>/dev/null && echo "transmission: convert.sh stopped after 4 h" >> "$O/convert.log" ) </dev/null >/dev/null 2>&1 & wd=$!
wait "$cp_"; crc=$?; kill "$wd" 2>/dev/null; set +m
grep -E "^(NOTE|WARNING|FAILED|DONE)" "$O/convert.log"
A=$(sed -n 's/^DONE //p' "$O/convert.log" | tail -1)
[ "$crc" = 0 ] && [ -n "$A" ] && [ -x "$A/Contents/MacOS/Transmission" ] || { echo "transmission: FAIL the conversion (convert.sh exit $crc)"; tail -30 "$O/convert.log"; exit 1; }
lipo -archs "$A/Contents/MacOS/Transmission" | grep -qx arm64 && pass "converted: $A (arm64)" || fail "the converted program is $(lipo -archs "$A/Contents/MacOS/Transmission")"
grep -E 'build_m64: .*(instead|images|not lifted)' "$O/convert.log" "$O"/games/Transmission/*.log 2>/dev/null | cut -c1-200 | head -8

# the fixture, inside the app's own DAISY folder (the sandboxed app may read there)
G=$(cat "$A/Contents/Resources/daisy-root" 2>/dev/null); [ -d "$G" ] || G="$O/games/Transmission"
mkdir -p "$G/fixture"
python3 -c "open('$G/fixture/daisy-fixture.bin', 'wb').write(bytes((i * 7) & 255 for i in range(300000)))"
python3 -I -B "$H/tests/mac64/mktorrent.py" "$G/fixture/daisy-fixture.bin" "$G/fixture/daisy-fixture.torrent" > "$O/fixture.txt" || { echo "transmission: no fixture"; exit 1; }

# the drive, in the GUI session through launchd (as tests/java/swingapp.sh runs its app)
STEPS="12000:WI Accept|aI Accept|w3000|WTransmission|l|#$O/main.png|o$G/fixture/daisy-fixture.torrent|w4000|l|aAdd|w4000|vfTorrents.name|vfTorrents.size|mPreferences...|WGeneral|l|q|w3000|aQuit|w3000"
label="com.nullmoth.daisy.transmission.$$"; plist="$O/run.plist"
cat > "$plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$label</string>
<key>ProgramArguments</key><array><string>$A/Contents/MacOS/Transmission</string></array>
<key>EnvironmentVariables</key><dict><key>M64_TEST</key><string>$STEPS</string></dict>
<key>StandardOutPath</key><string>$O/run.out</string>
<key>StandardErrorPath</key><string>$O/run.err</string>
<key>RunAtLoad</key><true/>
</dict></plist>
PLIST
rm -f "$O/run.out" "$O/run.err"
launchctl bootstrap "gui/$uid" "$plist" || { echo "transmission: launchd refused the job"; exit 1; }
k=0; rc=""
while [ $k -lt 300 ]; do
    sleep 1; k=$((k + 1))
    st=$(launchctl print "gui/$uid/$label" 2>/dev/null) || break
    case "$st" in *"state = running"*) continue;; esac
    rc=$(printf '%s\n' "$st" | awk -F'= ' '/last exit code/ {print $2; exit}'); [ -n "$rc" ] && break
done
[ -z "$rc" ] && { echo "transmission: still running after 300 s: stopped"; launchctl kill KILL "gui/$uid/$label" 2>/dev/null; rc=124; }
launchctl bootout "gui/$uid/$label" 2>/dev/null; rm -f "$plist"
# a program that died before its first window says so first: the fault line and where it was
grep -m3 -E '^m64: (fault|die|the program)|^m64: .*(cannot|missing)' "$O/run.err" 2>/dev/null | sed 's/^/transmission: the program stopped: /'
echo "---- the drive"; grep '^m64: test' "$O/run.err"
echo "---- other runtime lines"; grep '^m64:' "$O/run.err" | grep -v '^m64: test' | head -12

E="$O/run.err"
grep -q 'm64: test button "I Accept" clicked' "$E" && pass "1 the first-launch alert answered" || fail "1 the first-launch alert: $(grep -m1 'test button "I Accept"\|test window "I Accept"' "$E")"
grep -q 'm64: test window "Transmission" found' "$E" && pass "2 the main window: $(grep -m1 'm64: test windows' "$E" | cut -c1-160)" || fail "2 no main window"
n=$(grep -m1 'm64: test value fTorrents.name' "$E"); s=$(grep -m1 'm64: test value fTorrents.size' "$E")
case "$n" in *daisy-fixture.bin*) pass "3a the torrent listed by name: ${n#m64: test }";; *) fail "3a the torrent's name: ${n:-no line}";; esac
case "$s" in *300000*) pass "3b the torrent's size: ${s#m64: test }";; *) fail "3b the torrent's size: ${s:-no line}";; esac
grep -q 'm64: test window "General" found' "$E" && pass "4 Preferences opened" || fail "4 Preferences: $(grep -m1 'test menu "Preferences' "$E")"
[ "$rc" = 0 ] && pass "5 quit, exit status 0" || fail "5 exit status $rc"
echo "transmission: $FAILS failed (work: $O)"
exit "$FAILS"
