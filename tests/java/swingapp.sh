#!/bin/bash
# swingapp.sh [DAISY.app] [out dir]: the Java route's whole-app test, through DAISY.app's own convert.sh.
# SwingPad.java (a small Swing editor) is compiled into a jar, dropped on a copy of DAISY.app whose convert.sh and
# java2mac.py/intake.py are this checkout's, converted (games, apps and work folders under the out dir; the kit copy
# in ~/Library/Application Support/DAISY/kit is refreshed by convert.sh, as on every conversion), and the converted app
# is run twice in the logged-in user's GUI session: as DAISY installed it (App Sandbox, DAISY's default), then the same
# app signed without the sandbox (DAISY's Full access). DAISY_TEST_DRIVE makes it drive itself (SwingPad.java) and
# its helper answer the system file panels and send Quit (java2mac.py LAUNCH_C).
# Each run passes when: SWINGAPP OK, the quit handler and the shutdown hook ran, exit code 0, at least 3 system file
# panels shown and none left open, the file saved through the panel is on disk with the text, and (sandboxed run) the
# program ran sandboxed. The panel's own OK by code is reported UNKNOWN when the panel answered another file (macOS 27:
# the remote panel takes a folder and name only from a person; the test then saves to its own file, so the program's
# save and open paths still run). Wants a JDK's javac and jar (JAVA_HOME, PATH, or the kit java2mac fetched), a Mac logged in at
# its screen, and room to build (native-image takes several GB). Exit 0 = both runs passed.
set -u
H=$(cd "$(dirname "$0")/../.." && pwd)
APP="${1:-/Applications/DAISY.app}"; [ -e "$APP/Contents/Resources/convert.sh" ] || APP="$H/build/DAISY.app"
O="${2:-$H/.scratch/swingapp}"
[ -e "$APP/Contents/Resources/convert.sh" ] || { echo "swingapp: no DAISY.app (give its path; app/build_app.sh builds one)"; exit 2; }
J=""
if [ -n "${JAVA_HOME:-}" ] && [ -x "$JAVA_HOME/bin/javac" ]; then J="$JAVA_HOME/bin"
elif command -v javac >/dev/null 2>&1 && javac -version >/dev/null 2>&1; then J=$(dirname "$(command -v javac)")
else J=$(find "$HOME/Library/Caches/DAISY/java" -path '*/bin/javac' 2>/dev/null | head -1); J=${J:+$(dirname "$J")}; fi
[ -n "$J" ] || { echo "swingapp: no javac (set JAVA_HOME, or convert any jar once so java2mac fetches its kit)"; exit 2; }
uid=$(id -u)
launchctl print "gui/$uid" >/dev/null 2>&1 || { echo "swingapp: nobody is logged in at this Mac's screen (gui/$uid): a window cannot open"; exit 2; }

rm -rf "$O"; mkdir -p "$O/src" "$O/cls" "$O/drop/SwingPad" "$O/drive" "$O/games" "$O/apps" "$O/work"
O=$(cd "$O" && pwd -P)
# the machine checked before anything is built (tools/preflight.sh): bash, a fresh work dir with room, every test
# script parsing, javac, someone at the screen, the DAISY.app matching this checkout; a NO stops here. Its lines are
# kept in $O/logs/preflight.log; the conversion's and each run's logs stay in $O.
PATH="${JAVA_HOME:+$JAVA_HOME/bin:}$J:$PATH" /bin/bash "$H/tools/preflight.sh" "$H" "$O" javac gui "app=$APP" > "$O/preflight.log" 2>&1
pf=$?; mkdir -p "$O/logs"; mv "$O/preflight.log" "$O/logs/preflight.log"; cat "$O/logs/preflight.log"
[ "$pf" = 0 ] || { echo "swingapp: the machine is not ready (above): nothing was built"; exit 2; }
cp "$H/tests/java/SwingPad.java" "$O/src/"
"$J/javac" -d "$O/cls" "$O/src/SwingPad.java" || { echo "swingapp: SwingPad.java did not compile"; exit 1; }
printf 'Main-Class: SwingPad\n' > "$O/manifest.txt"
"$J/jar" cfm "$O/drop/SwingPad/SwingPad.jar" "$O/manifest.txt" -C "$O/cls" . || exit 1

# DAISY.app with this checkout's Java route in it
cp -R "$APP" "$O/DAISY.app" || exit 1
R="$O/DAISY.app/Contents/Resources"
cp "$H/app/convert.sh" "$R/convert.sh" && chmod +x "$R/convert.sh" && cp "$H/tools/java2mac.py" "$H/tools/intake.py" "$R/kit/tools/" || exit 1
echo "swingapp: converting with $R/convert.sh (native-image: several minutes)"
set -m
DAISY_TITLE=SwingPad DAISY_GAMES="$O/games" DAISY_APPS="$O/apps" DAISY_WORK="$O/work" "$R/convert.sh" "$O/drop/SwingPad" > "$O/convert.log" 2>&1 &
cp_=$!
# the watchdog's sleep is its own child, ended with the watchdog by its TERM trap, and the watchdog holds none of this
# script's output: killing a "( sleep N; ... ) &" subshell left its sleep running with the script's stdout open, and
# a caller reading through a pipe (| tail) waited the whole N seconds (a Transmission run hung 4 h that way)
( trap 'kill "$s" 2>/dev/null; exit 0' TERM; sleep 2700 & s=$!; wait "$s"
  kill -TERM -- "-$cp_" 2>/dev/null && echo "swingapp: convert.sh stopped after 45 min" >> "$O/convert.log" ) </dev/null >/dev/null 2>&1 & wd=$!
wait "$cp_"; crc=$?; kill "$wd" 2>/dev/null; set +m
grep -E "^(NOTE|FAILED|DONE)" "$O/convert.log"
A=$(sed -n 's/^DONE //p' "$O/convert.log" | tail -1)
[ "$crc" = 0 ] && [ -n "$A" ] && [ -x "$A/Contents/MacOS/SwingPad" ] || { echo "swingapp: FAIL the conversion (convert.sh exit $crc)"; tail -30 "$O/convert.log"; exit 1; }
echo "swingapp: converted: $A"
echo "---- the build's java2mac lines"; grep -h "^java2mac:" "$O/games/SwingPad/build.log" 2>/dev/null | cut -c1-300 || echo "(no build.log in $O/games/SwingPad)"
codesign -d --entitlements - "$A" 2>/dev/null | grep -q app-sandbox && echo "swingapp: the app is sandboxed (DAISY's default)" || echo "swingapp: the app is NOT sandboxed"
codesign -dv "$A" 2>&1 | grep -E "^Identifier"

run() {   # run <app> <tag> <want sandboxed 1|0> <panel folder>: one run in the GUI session, judged; 0 = passed
    local app="$1" tag="$2" wantsb="$3" dv="$4" label="com.nullmoth.daisy.swingapp.$$.$2" plist="$O/$2.plist" k=0 rc="" st bad=0
    mkdir -p "$dv"; rm -f "$dv/panel-save.txt" "$O/$tag.out" "$O/$tag.err"
    cat > "$plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$label</string>
<key>ProgramArguments</key><array><string>$app/Contents/MacOS/SwingPad</string></array>
<key>EnvironmentVariables</key><dict><key>DAISY_TEST_DRIVE</key><string>$dv</string></dict>
<key>StandardOutPath</key><string>$O/$tag.out</string>
<key>StandardErrorPath</key><string>$O/$tag.err</string>
<key>RunAtLoad</key><true/>
</dict></plist>
PLIST
    launchctl bootstrap "gui/$uid" "$plist" || { echo "swingapp: [$tag] launchd refused the job"; return 1; }
    while [ $k -lt 180 ]; do
        sleep 1; k=$((k + 1))
        st=$(launchctl print "gui/$uid/$label" 2>/dev/null) || break
        case "$st" in *"state = running"*) continue;; esac
        rc=$(printf '%s\n' "$st" | awk -F'= ' '/last exit code/ {print $2; exit}')
        [ -n "$rc" ] && break
    done
    if [ -z "$rc" ]; then echo "swingapp: [$tag] no exit after 180 s (hung): stopped"; launchctl kill KILL "gui/$uid/$label" 2>/dev/null; rc=124; fi
    launchctl bootout "gui/$uid/$label" 2>/dev/null; rm -f "$plist"
    echo "---- [$tag] program output"; cat "$O/$tag.out" 2>/dev/null; echo "---- [$tag] errors and the panel helper ($(wc -c < "$O/$tag.err" 2>/dev/null | tr -d ' ') bytes)"; tail -60 "$O/$tag.err" 2>/dev/null
    judge() { if [ "$1" = 1 ]; then echo "  ok    $2"; else echo "  FAIL  $2"; bad=1; fi; }
    local panels; panels=$(grep -c "(a system file panel)" "$O/$tag.err" 2>/dev/null); panels=${panels:-0}
    echo "---- [$tag] verdict"
    judge "$([ "$rc" = 0 ] && echo 1)" "exit code 0 (was $rc)"
    judge "$(grep -qx "SWINGAPP OK" "$O/$tag.out" 2>/dev/null && echo 1)" "every in-app check passed (SWINGAPP OK)"
    judge "$(grep -q "^SWINGAPP quit handler ran" "$O/$tag.out" 2>/dev/null && echo 1)" "Quit went through the program's quit handler"
    judge "$(grep -q "^SWINGAPP exit: shutdown hooks ran" "$O/$tag.out" 2>/dev/null && echo 1)" "the program ended cleanly (shutdown hooks ran)"
    judge "$([ "$panels" -ge 3 ] && echo 1)" "the system file panels showed ($panels of 3: Save As, Open, FileDialog)"
    judge "$(grep -q "did not close on its answer" "$O/$tag.err" 2>/dev/null || echo 1)" "every panel closed on its answer"
    judge "$([ -f "$dv/panel-save.txt" ] && grep -q "pasted!" "$dv/panel-save.txt" && echo 1)" "the file saved through the panel is on disk with the text ($dv)"
    judge "$(grep -q "sandboxed $([ "$wantsb" = 1 ] && echo true || echo false)" "$O/$tag.out" 2>/dev/null && echo 1)" "sandboxed: $([ "$wantsb" = 1 ] && echo yes || echo no), as installed"
    echo "swingapp: [$tag] exit $rc, quit handler $(grep -q "^SWINGAPP quit handler ran" "$O/$tag.out" 2>/dev/null && echo ran || echo 'did not run'), shutdown hooks $(grep -q "^SWINGAPP exit: shutdown hooks ran" "$O/$tag.out" 2>/dev/null && echo ran || echo 'did not run'), $panels system panels, $(grep -c '^ok ' "$O/$tag.out" 2>/dev/null) ok / $(grep -c '^FAIL ' "$O/$tag.out" 2>/dev/null) FAIL / $(grep -c '^UNKNOWN' "$O/$tag.out" 2>/dev/null) UNKNOWN in the program"
    [ $bad = 0 ] && echo "swingapp: [$tag] PASS" || echo "swingapp: [$tag] FAIL"
    return $bad
}

res=0
# sandboxed, the panel's folder is inside the program's DAISY folder: a panel answered by code grants the sandbox
# nothing (only a person's click in the system's remote panel does), so that run saves where the app may already
# write; the full-access run saves outside it
run "$A" sandboxed 1 "$O/games/SwingPad/drive" || res=1
# the same app as DAISY's Full access signs it: no entitlements
F="$O/apps/SwingPad-full.app"; rm -rf "$F"; cp -R "$A" "$F" && codesign -s - -f --deep "$F" >/dev/null 2>&1 || { echo "swingapp: could not re-sign a full-access copy"; exit 1; }
run "$F" fullaccess 0 "$O/drive" || res=1
# what no run could settle by code (the system save panel's own OK on macOS 27 needs a person's click): said, never a pass
nu=$(cat "$O/sandboxed.out" "$O/fullaccess.out" 2>/dev/null | grep -c '^UNKNOWN')
echo "swingapp: $([ $res = 0 ] && echo "PASS both runs" || echo "FAIL") on $(uname -m) ($(sw_vers -productVersion))$([ "$nu" -gt 0 ] && echo ", $nu UNKNOWN (above)")"
exit $res
