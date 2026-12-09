#!/bin/bash
# Greenshot end to end on a converted app, with no person at the keyboard. DAISY's test hook (W64_TEST_KEYS,
# w64/user32.m) drives the program from inside: the region hot key, a pointer the program sees (the real one does
# not move), keys, the tray icon's menu and buttons by their text. It runs in a sandbox home, so the user's own
# Greenshot settings are not touched; the Mac pasteboard is (it is set to a marker first).
#   1 other Mac programs' windows are listed and one is captured (needs Screen Recording permission)
#   2 region capture -> editor opens; the capture goes to the pasteboard as PNG. Greenshot's editor has no
#     copy-image key (its Ctrl+C copies selected drawn elements), so the capture uses the Clipboard destination,
#     the same exporter as the editor's Copy button.
#   3 About opens; 4 Settings opens and each plug-in's settings open (Configure); 5 a quick setting (capture the
#     mouse pointer) is changed from the tray menu, the program quits from the tray menu, and Greenshot.ini holds it.
#   0 (first) a first launch as a person gets it: no Greenshot.ini, so the language dialog shows; Return answers it
#     (its OK is the dialog's accept button), Greenshot writes its ini with the language and goes on starting
# A sandboxed app (as DAISY installs it) has its home in its container (~/Library/Containers/<bundle id>/Data), not
# HOME: its ini is there. An ini the user already has there is set aside for the run and put back after.
# usage: tests/net/greenshot_e2e.sh <Greenshot.app> [seconds]     GS_PLUGINS=<n> plug-ins to try (12)
# Prints PASS/FAIL per step; the exit status is the number of failures.
set -u
OSA=${GS_OSASCRIPT:-/usr/bin/osascript}   # the script's own check runs a stand-in here
APP=${1:?usage: greenshot_e2e.sh <Greenshot.app> [seconds] [work dir]}; LIMIT=${2:-480}; NPLUG=${GS_PLUGINS:-12}
CK=$(cd "$(dirname "$0")/../.." && pwd)
exe=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$APP/Contents/Info.plist" 2>/dev/null)
bin="$APP/Contents/MacOS/$exe"
[ -n "$exe" ] && [ -x "$bin" ] || { echo "FAIL no program in $APP"; exit 1; }
if pgrep -x "$exe" >/dev/null; then echo "FAIL $exe is already running (Greenshot runs one copy); quit it first"; exit 1; fi
W=${3:-$(mktemp -d "${TMPDIR:-/private/var/tmp}/gs-e2e.XXXXXX")} || exit 1; mkdir -p "$W"; W=$(cd "$W" && pwd -P)
bash "$CK/tools/preflight.sh" "$CK" "$W" gui || exit 2   # the machine ready before the run (tools/preflight.sh)
H="$W/home"; LOG="$W/run.log"
SANDBOX=0; codesign -d --entitlements - "$APP" 2>/dev/null | grep -q 'com.apple.security.app-sandbox' && SANDBOX=1
if [ $SANDBOX = 1 ]; then
    bid=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$APP/Contents/Info.plist" 2>/dev/null)
    rh=$(dscl . -read "/Users/$(id -un)" NFSHomeDirectory 2>/dev/null | awk '{print $2}')
    PH="$rh/Library/Containers/$bid/Data"   # the program's home
    echo "greenshot_e2e: sandboxed; its home is $PH"
else PH="$H"; fi
INI="$PH/Library/Application Support/Greenshot/Greenshot.ini"
mkdir -p "$H" "$W/tmp" || exit 1
KEEP=""; if [ -f "$INI" ]; then KEEP="$W/user-Greenshot.ini"; mv "$INI" "$KEEP"; fi
restore() { rm -f "$INI"; [ -n "$KEEP" ] && mv "$KEEP" "$INI"; }
trap restore EXIT
runit() {   # runit <log> <keys> <seconds>: the program with the test hook; sets pid, t, stopped, rc
    /usr/bin/env -i HOME="$H" PATH=/usr/bin:/bin:/usr/sbin:/sbin USER="$(id -un)" LOGNAME="$(id -un)" LANG=en_US.UTF-8 \
        TMPDIR="$W/tmp/" W64_TRACE_TEST=1 W64_TEST_KEYS="$2" DAISY_TRACE_EXCEPTIONS=1 "$bin" > "$1" 2>&1 &
    pid=$!; t=0
    while kill -0 "$pid" 2>/dev/null && [ "$t" -lt "$3" ]; do sleep 1; t=$((t + 1)); done
    stopped=0; if kill -0 "$pid" 2>/dev/null; then kill -TERM "$pid" 2>/dev/null; sleep 3; kill -KILL "$pid" 2>/dev/null; stopped=1; fi
    wait "$pid" 2>/dev/null; rc=$?
}
FAILS=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; FAILS=$((FAILS + 1)); }
# 0. the first launch: no ini at all; the language dialog is the program's one window: Return, then a while for
# Greenshot to save its ini and start (it is stopped after: the run below is the long one)
echo "greenshot_e2e: first launch (log $W/first.log)"
runit "$W/first.log" "9000:@WindowsForms10,w1000,0x0d,w8000" 25
if grep -qiE '^[[:space:]]*Language[[:space:]]*=[[:space:]]*[a-z]' "$INI" 2>/dev/null; then pass "first launch: the language dialog answered with Return; Greenshot.ini says $(grep -i '^ *Language' "$INI" | tr -d '\r' | head -1)"
else fail "first launch: no language saved after Return in its dialog ($(grep -m1 'w64: test focus' "$W/first.log" | cut -c1-120); $(grep -m1 'daisy: exception' "$W/first.log" | cut -c1-160))"; fi
mkdir -p "$(dirname "$INI")" || exit 1
# the capture goes to the editor and the pasteboard; no first-run balloon; no save prompt when the editor closes
# Language set: without it Greenshot's first start shows its language dialog and registers no hot keys and no tray
# icon until someone picks one (a person converting it sees that dialog; this run answers it in the settings instead)
printf '[Core]\r\nLanguage=en-US\r\nDestinations=Editor,Clipboard\r\nCaptureMousepointer=False\r\nIsFirstLaunch=False\r\n\r\n[Editor]\r\nSuppressSaveDialogAtClose=True\r\n' > "$INI"
"$OSA" -e 'set the clipboard to "greenshot-e2e"' >/dev/null 2>&1

up() { local s="" i; for ((i = 0; i < $1; i++)); do s+=",0x26"; done; printf '%s' "$s"; }   # Up arrow n times
K="9000:e"
# region: Print Screen's hot key, the capture form, Return at one corner (press) and the other (release)
K+=",h0x2c,w3000,@WindowsForms10,n,c200/200,w300,0x0d,w500,c600/450,w500,0x0d,?,w2500,p"
# tray menu from the bottom: Exit, About, Donate, Help, Settings, Quick preferences
K+=",n,t,w1000$(up 2),0x0d,?,w1500,x,w1000"
K+=",n,t,w1000$(up 5),0x0d,?,w2000,@SysTabControl32,^0x09,^0x09,^0x09,^0x09,^0x09,w1000"   # the sixth tab: Plugins
for ((i = 0; i < NPLUG; i++)); do K+=",@SysListView32,s$i,n,bConfigure,?,w1000,x,w1000"; done
K+=",@SysTabControl32,x,w1500"
K+=",t,w1000$(up 6),0x27,w800,0x0d,w1000"   # Quick preferences > Capture mouse pointer
K+=",t,w1000$(up 1),0x0d"                   # Exit (settings are written)

echo "greenshot_e2e: $bin (log $LOG)"
runit "$LOG" "$K" "$LIMIT"
line() { grep -m1 -E "$1" "$LOG"; }
n=$(line 'w64: test foreign windows')
case "$n" in
    *"foreign windows 0,"*) fail "other Mac windows: none listed ($n)";;
    *"picture 0x0"*"screen recording not allowed"*) echo "UNKNOWN other Mac windows: listed, no picture: this app has no Screen Recording permission (a person grants it: System Settings > Privacy & Security > Screen Recording): ${n#w64: test }";;
    *"picture 0x0"*) fail "other Mac windows: listed, no picture although screen recording is allowed: ${n#w64: test }";;
    "") fail "other Mac windows: the test hook never ran (no 'w64: test' lines; W64_TEST_KEYS reached the program?)";;
    *) pass "other Mac windows: ${n#w64: test }";;
esac
n=$(line 'w64: test hotkey 0x2c'); case "$n" in *fired) pass "region hot key (Print Screen) fired";; *) fail "region hot key: ${n:-no line}";; esac
# the windows the test found, in order: editor, About, Settings, then one per plug-in
WN=(); while IFS= read -r l; do WN+=("$l"); done < <(grep -E 'w64: test window ' "$LOG")   # bash 3.2: no mapfile
case "${WN[0]:-}" in *found*) pass "region capture -> editor: ${WN[0]#*found: }";; *) fail "region capture -> editor: ${WN[0]:-no line}";; esac
# read right after the capture ("p" step): later steps open other windows, which may put something else there
info=$(line 'w64: test pasteboard')
case "$info" in *png*|*PNG*) pass "pasteboard holds a PNG";; *) fail "pasteboard has no PNG after the capture: ${info:-no line}";; esac
case "${WN[1]:-}" in *found*) pass "About: ${WN[1]#*found: }";; *) fail "About: ${WN[1]:-no line}";; esac
case "${WN[2]:-}" in *found*) pass "Settings: ${WN[2]#*found: }";; *) fail "Settings: ${WN[2]:-no line}";; esac
# plug-ins: select i, Configure, a new window; a plug-in with nothing to configure has the button disabled
SL=(); while IFS= read -r l; do SL+=("$l"); done < <(grep -E 'w64: test select ' "$LOG")
BL=(); while IFS= read -r l; do BL+=("$l"); done < <(grep -E 'w64: test button ' "$LOG")
w=3; conf=0
for ((i = 0; i < NPLUG; i++)); do
    s=${SL[$i]:-}; b=${BL[$i]:-}
    case "$s" in *held) ;; *) [ "$i" = 0 ] && fail "plug-in list: no item could be selected (${s:-no line})"; break;; esac
    case "$b" in
        *clicked) case "${WN[$w]:-}" in *found*) pass "plug-in $i settings: ${WN[$w]#*found: }"; conf=$((conf + 1));; *) fail "plug-in $i: Configure clicked, no window (${WN[$w]:-no line})";; esac; w=$((w + 1));;
        *disabled) pass "plug-in $i: nothing to configure (button disabled)"; w=$((w + 1));;
        *) fail "plug-in $i: ${b:-no button line}"; w=$((w + 1));;
    esac
done
[ "$conf" -gt 0 ] || fail "no plug-in settings window opened"
# each plug-in has its own settings window: one title for all of them means the selection never reached the program
nt=$(for ((k = 3; k < ${#WN[@]}; k++)); do [[ "${WN[$k]}" == *found* ]] && echo "${WN[$k]#*found: }"; done | sort -u | wc -l | tr -d ' ')
[ "$conf" -lt 2 ] || [ "$nt" -gt 1 ] || fail "every plug-in opened the same settings window: the list selection did not reach the program"
if [ "$stopped" = 1 ]; then fail "Greenshot did not quit from the tray menu in ${LIMIT}s (stopped)"
else pass "quit from the tray menu (exit $rc after ${t}s)"; fi
if grep -qiE '^[[:space:]]*CaptureMousepointer[[:space:]]*=[[:space:]]*True' "$INI" 2>/dev/null; then pass "setting saved: Greenshot.ini CaptureMousepointer=True"
else fail "setting not saved: Greenshot.ini says $(grep -i 'CaptureMousepointer' "$INI" 2>/dev/null | tr -d '\r' | head -1)"; fi
# Greenshot's Photobucket plug-in ships language_photobucket-fr_FR.xml; the culture name it cuts from that file name is
# not a language tag, Windows throws there too and Greenshot skips the file (Language.cs ScanFiles), so it is no problem
n=$(grep -E 'w64: MISSING|daisy: exception' "$LOG" | grep -v 'language_photobucket-fr_FR' | head -1); [ -n "$n" ] && echo "NOTE first problem line: $(echo "$n" | cut -c1-160)"
n=$(grep -m1 'balloon tips' "$LOG"); [ -n "$n" ] && echo "NOTE ${n#w64: }"
echo "greenshot_e2e: $FAILS failed (log $LOG)"
exit "$FAILS"
