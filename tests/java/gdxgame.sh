#!/bin/bash
# gdxgame.sh [DAISY.app] [out dir]: the Java route's game test, through DAISY.app's own convert.sh.
# GdxProbe (tests/java/gdxgame: a small libGDX game on LWJGL 3, built as a Windows/Linux-only game is distributed, with
# no Mac natives) is dropped on a copy of DAISY.app whose convert.sh and java2mac.py/intake.py are this checkout's,
# converted (games, apps and work folders under the out dir; the kit copy in ~/Library/Application Support/DAISY/kit is
# refreshed by convert.sh, as on every conversion), and the converted app is run twice in the logged-in user's GUI
# session: as DAISY installed it (App Sandbox, DAISY's default), then the same app signed without the sandbox (Full
# access). DAISY_TEST_DRIVE makes it drive itself (GdxProbe.java): window, a GL pixel read back, keys through the
# window's GLFW key callback, OpenAL, saves read back, the window's close.
# Each run passes when: GDXPROBE OK, dispose ran, main returned, the shutdown hook ran, exit code 0, the local save is
# on disk in the game's DAISY folder, and the program ran sandboxed or not as installed. A key from the keyboard itself
# and sound reaching a listener need a person: the program checks the paths a key and a sound take, not those two.
# Wants a JDK's javac and jar (JAVA_HOME, PATH, or the kit java2mac fetches), the network once (Maven Central, the
# pinned jars of tests/java/gdxgame/jars.sha256), a Mac logged in at its screen, and room to build. Exit 0 = both runs
# passed.
set -u
H=$(cd "$(dirname "$0")/../.." && pwd)
APP="${1:-/Applications/DAISY.app}"; [ -e "$APP/Contents/Resources/convert.sh" ] || APP="$H/build/DAISY.app"
O="${2:-$H/.scratch/gdxgame}"
[ -e "$APP/Contents/Resources/convert.sh" ] || { echo "gdxgame: no DAISY.app (give its path; app/build_app.sh builds one)"; exit 2; }
J=""
if [ -n "${JAVA_HOME:-}" ] && [ -x "$JAVA_HOME/bin/javac" ]; then J="$JAVA_HOME/bin"
elif command -v javac >/dev/null 2>&1 && javac -version >/dev/null 2>&1; then J=$(dirname "$(command -v javac)")
else J=$(find "$HOME/Library/Caches/DAISY/java" -path '*/bin/javac' 2>/dev/null | head -1); J=${J:+$(dirname "$J")}; fi
[ -n "$J" ] || { echo "gdxgame: no javac (set JAVA_HOME, or convert any jar once so java2mac fetches its kit)"; exit 2; }
uid=$(id -u)
launchctl print "gui/$uid" >/dev/null 2>&1 || { echo "gdxgame: nobody is logged in at this Mac's screen (gui/$uid): a window cannot open"; exit 2; }

rm -rf "$O"; mkdir -p "$O/build" "$O/games" "$O/apps" "$O/work"
O=$(cd "$O" && pwd -P)
# the machine checked before anything is built (tools/preflight.sh): bash, a fresh work dir with room, every test
# script parsing, javac, someone at the screen, the DAISY.app matching this checkout; a NO stops here. Its lines are
# kept in $O/logs/preflight.log; the conversion's and each run's logs stay in $O.
PATH="${JAVA_HOME:+$JAVA_HOME/bin:}$J:$PATH" /bin/bash "$H/tools/preflight.sh" "$H" "$O" javac gui audio "app=$APP" > "$O/preflight.log" 2>&1
pf=$?; mkdir -p "$O/logs"; mv "$O/preflight.log" "$O/logs/preflight.log"; cat "$O/logs/preflight.log"
[ "$pf" = 0 ] || { echo "gdxgame: the machine is not ready (above): nothing was built"; exit 2; }
/bin/bash "$H/tests/java/gdxgame/build.sh" "$O/build" "$J" || { echo "gdxgame: FAIL the game did not build"; exit 1; }

# DAISY.app with this checkout's Java route in it
cp -R "$APP" "$O/DAISY.app" || exit 1
R="$O/DAISY.app/Contents/Resources"
cp "$H/app/convert.sh" "$R/convert.sh" && chmod +x "$R/convert.sh" && cp "$H/tools/java2mac.py" "$H/tools/intake.py" "$R/kit/tools/" || exit 1
echo "gdxgame: converting with $R/convert.sh (native-image: several minutes)"
set -m
DAISY_TITLE=GdxProbe DAISY_GAMES="$O/games" DAISY_APPS="$O/apps" DAISY_WORK="$O/work" "$R/convert.sh" "$O/build/GdxProbe" > "$O/convert.log" 2>&1 &
cp_=$!
# the watchdog's sleep is its own child, ended with the watchdog by its TERM trap, and the watchdog holds none of this
# script's output: killing a "( sleep N; ... ) &" subshell left its sleep running with the script's stdout open, and
# a caller reading through a pipe (| tail) waited the whole N seconds (a Transmission run hung 4 h that way)
( trap 'kill "$s" 2>/dev/null; exit 0' TERM; sleep 2700 & s=$!; wait "$s"
  kill -TERM -- "-$cp_" 2>/dev/null && echo "gdxgame: convert.sh stopped after 45 min" >> "$O/convert.log" ) </dev/null >/dev/null 2>&1 & wd=$!
wait "$cp_"; crc=$?; kill "$wd" 2>/dev/null; set +m
grep -E "^(NOTE|FAILED|DONE)" "$O/convert.log"
A=$(sed -n 's/^DONE //p' "$O/convert.log" | tail -1)
[ "$crc" = 0 ] && [ -n "$A" ] && [ -x "$A/Contents/MacOS/GdxProbe" ] || { echo "gdxgame: FAIL the conversion (convert.sh exit $crc)"; tail -30 "$O/convert.log"; exit 1; }
D="$O/games/GdxProbe"
echo "gdxgame: converted: $A (its DAISY folder $D)"
echo "---- the build's java2mac lines"; grep -h "^java2mac:" "$D/build.log" 2>/dev/null | cut -c1-300 || echo "(no build.log in $D)"
codesign -d --entitlements - "$A" 2>/dev/null | grep -q app-sandbox && echo "gdxgame: the app is sandboxed (DAISY's default)" || echo "gdxgame: the app is NOT sandboxed"

run() {   # run <app> <tag> <want sandboxed 1|0>: one run in the GUI session, judged; 0 = passed
    local app="$1" tag="$2" wantsb="$3" label="com.nullmoth.daisy.gdxgame.$$.$2" plist="$O/$2.plist" k=0 rc="" st bad=0
    rm -f "$D/data/save.dat" "$O/$tag.out" "$O/$tag.err"
    cat > "$plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$label</string>
<key>ProgramArguments</key><array><string>$app/Contents/MacOS/GdxProbe</string></array>
<key>EnvironmentVariables</key><dict><key>DAISY_TEST_DRIVE</key><string>$D</string></dict>
<key>StandardOutPath</key><string>$O/$tag.out</string>
<key>StandardErrorPath</key><string>$O/$tag.err</string>
<key>RunAtLoad</key><true/>
</dict></plist>
PLIST
    launchctl bootstrap "gui/$uid" "$plist" || { echo "gdxgame: [$tag] launchd refused the job"; return 1; }
    while [ $k -lt 180 ]; do
        sleep 1; k=$((k + 1))
        st=$(launchctl print "gui/$uid/$label" 2>/dev/null) || break
        case "$st" in *"state = running"*) continue;; esac
        rc=$(printf '%s\n' "$st" | awk -F'= ' '/last exit code/ {print $2; exit}')
        [ -n "$rc" ] && break
    done
    if [ -z "$rc" ]; then echo "gdxgame: [$tag] no exit after 180 s (hung): stopped"; launchctl kill KILL "gui/$uid/$label" 2>/dev/null; rc=124; fi
    launchctl bootout "gui/$uid/$label" 2>/dev/null; rm -f "$plist"
    echo "---- [$tag] program output"; cat "$O/$tag.out" 2>/dev/null
    echo "---- [$tag] errors, start-up stages and LWJGL's loader ($(wc -c < "$O/$tag.err" 2>/dev/null | tr -d ' ') bytes)"; tail -200 "$O/$tag.err" 2>/dev/null
    echo "gdxgame: [$tag] last start-up stage: $(grep 'GDXPROBE stage:' "$O/$tag.err" 2>/dev/null | tail -1 | sed 's/^GDXPROBE stage: //')"
    judge() { if [ "$1" = 1 ]; then echo "  ok    $2"; else echo "  FAIL  $2"; bad=1; fi; }
    has() { grep -q "$1" "$O/$tag.out" 2>/dev/null && echo 1; }
    echo "---- [$tag] verdict"
    judge "$([ "$rc" = 0 ] && echo 1)" "exit code 0 (was $rc)"
    judge "$(grep -qx "GDXPROBE OK" "$O/$tag.out" 2>/dev/null && echo 1)" "every in-game check passed (GDXPROBE OK)"
    judge "$(has '^GDXPROBE dispose ran')" "the game was disposed (the window's close ended its loop)"
    judge "$(has '^GDXPROBE main returned')" "main returned after the loop"
    judge "$(has '^GDXPROBE exit: shutdown hooks ran')" "the program ended cleanly (shutdown hooks ran)"
    judge "$(grep -qx 'x=60' "$D/data/save.dat" 2>/dev/null && echo 1)" "the local save is on disk in the game's DAISY folder ($D/data/save.dat)"
    judge "$(has "sandboxed $([ "$wantsb" = 1 ] && echo true || echo false)")" "sandboxed: $([ "$wantsb" = 1 ] && echo yes || echo no), as installed"
    echo "gdxgame: [$tag] exit $rc, $(grep -c '^ok ' "$O/$tag.out" 2>/dev/null) ok / $(grep -c '^FAIL ' "$O/$tag.out" 2>/dev/null) FAIL in the game"
    [ $bad = 0 ] && echo "gdxgame: [$tag] PASS" || echo "gdxgame: [$tag] FAIL"
    return $bad
}

res=0
run "$A" sandboxed 1 || res=1
# the same app as DAISY's Full access signs it: no entitlements (its Preferences then go to the real home, removed after)
F="$O/apps/GdxProbe-full.app"; rm -rf "$F"; cp -R "$A" "$F" && codesign -s - -f --deep "$F" >/dev/null 2>&1 || { echo "gdxgame: could not re-sign a full-access copy"; exit 1; }
run "$F" fullaccess 0 || res=1
rm -f "$HOME/.prefs/daisy-gdxprobe"; rmdir "$HOME/.prefs" 2>/dev/null
echo "gdxgame: $([ $res = 0 ] && echo "PASS both runs" || echo "FAIL") on $(uname -m) ($(sw_vers -productVersion))"
exit $res
