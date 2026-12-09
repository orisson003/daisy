#!/bin/bash
# convert.sh <Windows game folder, installer or archive | old 32-bit Mac .app or .dmg>   |   --check   |   --install-tools   |   --send-logs
# What DAISY.app runs: unpack the game (intake.py), rewrite and build it for the Mac (daisy64.py, on this Mac),
# and install <title>.app in /Applications (~/Applications when that is not writable), its files in
# ~/Library/Application Support/DAISY/Games/<title>.
# Python, capstone and 7-Zip ship inside the app; only Apple's compiler (Command Line Tools) comes from the system.
# Output the app reads: "STAGE <text>", "PROGRESS <0-100>", and last "DONE <folder>" or "FAILED: <reason>".
# The machine code of a converted program, for 32-bit and 64-bit programs alike: native code for the Mac it is
# converted on (arm64 on Apple silicon, x86_64 on Intel). hw.optional.arm64 is 1 on Apple silicon even when this script
# runs under Rosetta. DAISY_ARCH overrides it: arm64, x86_64 (for Intel Macs), or universal (both in one app: each Mac
# runs its own half natively). No default is x86_64 on Apple silicon: DAISY rewrites programs, Rosetta is never the route.
# Plug-ins follow the same rule: a host app on Apple silicon loads only arm64 plug-ins unless it runs under Rosetta itself.
if [ -n "$DAISY_ARCH" ]; then ARCH="$DAISY_ARCH"
elif [ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ]; then ARCH=arm64
else ARCH=x86_64; fi
A64="$ARCH"; PARCH="$ARCH"
R="$(cd "$(dirname "$0")" && pwd)"; K="$HOME/Library/Application Support/DAISY"; OUT="${DAISY_GAMES:-$HOME/Library/Application Support/DAISY/Games}"
# the app goes where Mac software goes, so Launchpad and Spotlight list it; the program's own files (game data,
# saves it writes, learned shaders) stay in Application Support, named by Contents/Resources/daisy-root
APPS="${DAISY_APPS:-/Applications}"; [ -w "$APPS" ] || APPS="$HOME/Applications"
[ -n "$DAISY_TMP" ] && export TMPDIR="$DAISY_TMP/"   # the compiler's own temporary files go with the build, not to the system disk
# The converted app is boxed in (docs/SECURITY.md): a program from the internet could be malware, and rewriting it
# makes it new code no antivirus knows.
#  - App Sandbox: the program reaches its own DAISY folder (its C:\daisy and learned files), files the user picks,
#    and game controllers; the network only when the program uses one (NET). A Windows path such as C:\Users\...
#    lands on the real /Users and the sandbox stops it there.
#  - Full access (no sandbox) for a game the user marks (<game folder>/full-access, or DAISY_FULL_ACCESS=1 for this
#    run) and for one converted from a Steam library (the Steam bridge talks to Steam itself).
#  - The quarantine of what was dropped (SRC_Q) goes onto the app: Gatekeeper and XProtect check it at first launch,
#    as they check any app from the internet (a locally built app carried none).
# Plists written by hand carry names from the program (a plug-in's or vendor's name, a folder): each value is
# XML-escaped ("Foo & Bar" made an invalid Info.plist, the Audio Unit never registered, and DONE was still printed),
# keys are set with plutil (PlistBuddy split "Airwindows Consolidated" at its space and named the executable
# "Airwindows", and the loop's "set --" overwrote the script's own first argument), and every plist is checked.
xesc() { printf '%s' "$1" | /usr/bin/sed -e 's/&/\&amp;/g' -e 's/</\&lt;/g' -e 's/>/\&gt;/g' -e 's/"/\&quot;/g'; }
plset() { /usr/bin/plutil -replace "$2" -"$3" "$4" "$1" >/dev/null 2>&1; }   # plset <plist> <key> <string|bool|integer> <value>
plok() { /usr/bin/plutil -lint -s "$1" >/dev/null 2>&1; }
# the converted program's files the user or the program made since the last conversion (saves, settings, files in
# its data folder) carry over to the new one: a reconversion rebuilt the DAISY folder from scratch and lost them.
# What is newer in the old folder wins; the game's own files come fresh from the new copy.
keep_data() { [ -d "$D/data" ] && [ -d "$B/data" ] && rsync -a --update "$D/data/" "$B/data/" 2>/dev/null; [ -f "$D/.daisy-registry" ] && [ ! -f "$B/.daisy-registry" ] && cp -p "$D/.daisy-registry" "$B/" 2>/dev/null; return 0; }
uses_net() {   # uses_net <folder>...: a program or library there names a network library or call
    [ $# -gt 0 ] || return 1
    find "$@" -type f \( -iname '*.exe' -o -iname '*.dll' -o -iname '*.so' -o -iname '*.so.*' -o -perm -u+x \) -size -400M 2>/dev/null \
      | head -4000 | tr '\n' '\0' | xargs -0 grep -laiE 'ws2_32\.dll|wsock32\.dll|wininet\.dll|winhttp\.dll|urlmon\.dll|System\.Net\.(Http|Sockets)|getaddrinfo|libcurl|SDL2_net|steam_api|CFNetwork|NSURLSession|nw_connection|SCNetworkReachability' 2>/dev/null | head -1 | grep -q .
}
uses_mic() {   # uses_mic <folder>...: a program there calls a sound-capture function (tools/capscan.py decides: imports,
               # not a sound library's own exports or backends; WASAPI by its IID; Unity by its Microphone class)
    [ $# -gt 0 ] || return 1
    find "$@" -type f \( -iname '*.exe' -o -iname '*.dll' -o -iname '*.so' -o -iname '*.so.*' -o -perm -u+x \) -size -400M 2>/dev/null \
      | head -4000 | tr '\n' '\0' | "$PY" -I -B "$K/kit/tools/capscan.py" --stdin0 >/dev/null 2>&1
}
unity_info() {   # unity_info <game folder>: route, flavour, target, runtime DLL, Managed folder and the reason, tab-separated
                 # (tools/unity.py detect --json; "-" for a field it does not give, as for a program that is not Unity)
    "$PY" -I -B "$K/kit/tools/unity.py" detect "$1" --json 2>/dev/null | "$PY" -I -c 'import json, sys
try: d = json.load(sys.stdin)
except ValueError: d = {}
print("\t".join(str(d.get(k) or "-") for k in ("route", "flavour", "target", "runtime_dll", "managed", "why")))'
}
install_app() {   # install_app <title> <work folder>: the .app in $1.app moves to $APPS, signed in place
    printf '%s\n' "$2" > "$1.app/Contents/Resources/daisy-root"
    local full="" net="${NET:-}" ent="$2/.entitlements.plist"
    case "$DAISY_FULL_ACCESS" in 1) : > "$2/full-access";; 0) rm -f "$2/full-access";; esac   # the app's checkbox; unset keeps it
    [ -e "$2/full-access" ] && full=1
    [ -n "$FLAGGED_ALLOWED" ] && full=""   # a program the malware check flagged is never given full access
    case "$SRC_PATH" in */steamapps/common/*) [ -z "$FLAGGED_ALLOWED" ] && full=1;; esac
    # the program's own files only: the app also holds DAISY's layers, which name every network library
    # (its data folder on the Windows routes, the package in the app on the Linux route; build leftovers beside them
    # hold DAISY's own layers too)
    # the folders to scan, as an array: a game's folder sits under "Application Support", and the unquoted
    # $( ... ) this replaced split that path at its space, so the scan found nothing and a networked game was
    # sandboxed without the network (Jenga: curl could not even make its loopback pair, EPERM)
    local scan=(); [ -d "$2/data" ] && scan+=("$2/data"); [ -d "$1.app/Contents/Resources/root" ] && scan+=("$1.app/Contents/Resources/root")
    # a converted Mac app: its own code is the app itself (Contents/MacOS, Frameworks), and what it was entitled to
    # (network, microphone, camera...) carries over: Transmission and Electron apps were sandboxed without the network
    if [ -n "$MAC_APP" ]; then
        for x in MacOS Frameworks; do [ -d "$1.app/Contents/$x" ] && scan+=("$1.app/Contents/$x"); done
        local oe="$MAC_ENTS"
        case " $oe " in *" com.apple.security.network.client "*|*" com.apple.security.network.server "*) net=1;; esac
        case " $oe " in *" com.apple.security.device.audio-input "*|*" com.apple.security.device.microphone "*) MIC_KEEP=1;; esac
        ORIG_ENTS="$oe"
    fi
    [ -z "$net" ] && [ ${#scan[@]} -gt 0 ] && uses_net "${scan[@]}" && net=1
    # a program that records sound may ask for the microphone: macOS still asks the user the first time (the usage
    # text below is what it shows); a program with no capture call gets neither the entitlement nor the text
    local mic="${MIC_KEEP:-}"; [ -z "$mic" ] && [ ${#scan[@]} -gt 0 ] && uses_mic "${scan[@]}" && mic=1
    # the usage text goes into every app: macOS ends a process that opens the microphone without one, and a capture
    # call the scan above cannot see (a name built at run time, a library loaded later) must not end the program. The
    # text is only shown when a program records; the sandbox entitlement below stays with the programs found.
    plutil -replace NSMicrophoneUsageDescription -string "This program records sound, as it does on Windows (a voice chat, a tuner, a recorder)." "$1.app/Contents/Info.plist" 2>/dev/null
    # an app of the same name that DAISY did not make (the original Intel app in Applications, the user's own) is never
    # replaced: the converted one is installed beside it with " (DAISY)" in its name; one DAISY made is a reconversion
    local an="$1"
    if [ -e "$APPS/$1.app" ] && [ ! -f "$APPS/$1.app/Contents/Resources/daisy-root" ]; then
        an="$1 (DAISY)"; [ -e "$APPS/$an.app" ] && [ ! -f "$APPS/$an.app/Contents/Resources/daisy-root" ] && { echo "FAILED: $APPS already holds $1.app and $an.app, neither made by DAISY"; exit 1; }
        echo "NOTE $APPS already holds an app named $1 that DAISY did not make: this one is installed as $an"
        plset "$1.app/Contents/Info.plist" CFBundleName string "$an"
    fi
    mkdir -p "$APPS"; rm -rf "$APPS/$an.app"; mv "$1.app" "$APPS/$an.app" || { echo "FAILED: could not install $1 in $APPS"; exit 1; }
    set -- "$an" "$2"

    if [ -z "$full" ]; then
        # the game's DAISY folder: home-relative under the user's real home (the sandbox resolves it against the account's
        # home, not $HOME), else by its absolute path (DAISY_GAMES on another disk)
        rh=$(dscl . -read "/Users/$(id -un)" NFSHomeDirectory 2>/dev/null | awk '{print $2}'); gd=$(cd "$2" && pwd -P)
        case "$gd/" in "$rh"/*) ek=home-relative-path; ev="${gd#"$rh"}";; *) ek=absolute-path; ev="$gd";; esac
        # written by plistlib: the folder's path is the user's and may hold "&" or "<" (printf made a broken plist);
        # a program that uses the network also listens: Windows lets any program bind and listen on loopback, and
        # libraries count on it (curl's resolver wakes its thread through a socket pair it binds and accepts on
        # 127.0.0.1; the sandbox refused bind/listen with EPERM and every lookup failed to start); a converted Mac app
        # keeps the device and personal-data entitlements it had
        "$PY" -I -c 'import plistlib, sys
ek, ev, net, mic, orig, out = sys.argv[1:7]
d = {"com.apple.security.app-sandbox": True, "com.apple.security.files.user-selected.read-write": True, "com.apple.security.device.usb": True}
if net: d["com.apple.security.network.client"] = d["com.apple.security.network.server"] = True
if mic: d["com.apple.security.device.audio-input"] = True
keep = ("com.apple.security.device.", "com.apple.security.personal-information.", "com.apple.security.print", "com.apple.security.files.downloads.", "com.apple.security.assets.")
for k in orig.split():
    if k.startswith(keep): d[k] = True
d["com.apple.security.temporary-exception.files.%s.read-write" % ek] = [ev + "/"]
open(out, "wb").write(plistlib.dumps(d))' "$ek" "$ev" "$net" "$mic" "${ORIG_ENTS:-}" "$ent" && plok "$ent" || { echo "FAILED: the sandbox settings for $1 could not be written"; exit 1; }
        local se; se=$(codesign -s - -f --deep --entitlements "$ent" "$APPS/$1.app" 2>&1) || se=$(codesign -s - -f --entitlements "$ent" "$APPS/$1.app" 2>&1) \
            || { echo "FAILED: $1 could not be signed (macOS will not open it): $(printf '%s' "$se" | tail -1)"; exit 1; }
        if [ -n "$FLAGGED_ALLOWED" ]; then echo "NOTE It runs in a sandbox: its own files${net:+ and the network}, and files you choose."
        else echo "NOTE It runs in a sandbox: its own files${net:+ and the network}, and files you choose. If it needs more, mark it for full access in DAISY."; fi
    else
        local se; se=$(codesign -s - -f --deep "$APPS/$1.app" 2>&1) || se=$(codesign -s - -f "$APPS/$1.app" 2>&1) \
            || { echo "FAILED: $1 could not be signed (macOS will not open it): $(printf '%s' "$se" | tail -1)"; exit 1; }
    fi
    if [ -n "$SRC_Q" ]; then
        xattr -w com.apple.quarantine "$SRC_Q" "$APPS/$1.app" 2>/dev/null \
          && echo "NOTE It came from the internet: the first time you open it, macOS checks it and asks you to confirm (Privacy & Security, Open Anyway)."
    fi
    echo "PROGRESS 100"; echo "DONE $APPS/$1.app"
}
HOSTARCH=x86_64; [ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ] && HOSTARCH=arm64   # the CPU, not uname -m: a Mac with a changed model identity answers a model name
PY="${DAISY_PY:-$R/py/$HOSTARCH/bin/python3}"; export PYTHONDONTWRITEBYTECODE=1 PATH="$R/bin:/usr/bin:/bin:/usr/sbin:/sbin"   # system tools only, as on any Mac

check() {
    local rc=0
    if ! xcode-select -p >/dev/null 2>&1 || ! xcrun -f clang >/dev/null 2>&1; then echo "NEED clang"; rc=1; fi
    "$PY" -I -B -c 'import capstone' >/dev/null 2>&1 || { echo "BROKEN python or capstone missing from the app"; rc=1; }
    return $rc
}
[ "$1" = --check ] && { check; exit $?; }
[ "$1" = --install-tools ] && { xcode-select --install >/dev/null 2>&1; exit 0; }   # Apple's own installer dialog
# the app's list of the game's programs before converting (a folder only; an installer is not unpacked for it)
[ "$1" = --candidates ] && { "$PY" -I -B "$R/kit/tools/intake.py" --list "$2"; exit $?; }
[ "$1" = --send-logs ] && { "$PY" -I -B "$R/kit/tools/sendlogs.py" "$2" "$3" "$4"; exit $?; }   # the Send logs button: <version> <notes> <contact>
[ -e "$1" ] || { echo "FAILED: nothing at $1"; exit 1; }
check >/dev/null || { echo "FAILED: Apple's developer tools are not installed yet"; exit 1; }

echo "STAGE Preparing"; echo "PROGRESS 0"
# the shared kit copy is brought up to date by one conversion at a time (two at once rsync --delete'd each other's
# files mid-copy); a lock left by a conversion that died is taken over
mkdir -p "$K"; kl="$K/.kit.lock"; kw=0
until mkdir "$kl" 2>/dev/null; do
    op=$(cat "$kl/pid" 2>/dev/null); [ -n "$op" ] && ! kill -0 "$op" 2>/dev/null && { rm -rf "$kl"; continue; }
    kw=$((kw + 1)); [ $kw -gt 300 ] && { echo "FAILED: another conversion has held DAISY's tools for 5 minutes"; exit 1; }; sleep 1
done
echo $$ > "$kl/pid"; rsync -a --delete "$R/kit/" "$K/kit/"; ksr=$?; rm -rf "$kl"
[ $ksr = 0 ] || { echo "FAILED: could not copy the tools"; exit 1; }
W="${DAISY_WORK:-$K/work}"; rm -rf "$W"; mkdir -p "$W"   # DAISY_WORK: a separate folder, so two conversions can run at once
# where the program came from: the dropped item's quarantine (a download; for a folder, the folder's or the first
# quarantined program in it), carried to the converted app by install_app
SRC_PATH=$(cd "$(dirname "$1")" 2>/dev/null && pwd -P)/$(basename "$1")
SRC_Q=$(xattr -p com.apple.quarantine "$1" 2>/dev/null)
[ -z "$SRC_Q" ] && [ -d "$1" ] && SRC_Q=$(find "$1" -maxdepth 4 -type f \( -iname '*.exe' -o -iname '*.dll' -o -iname '*.jar' -o -perm -u+x \) 2>/dev/null | head -200 \
    | while IFS= read -r x; do q=$(xattr -p com.apple.quarantine "$x" 2>/dev/null) && { printf '%s' "$q"; break; }; done)
# ---- plug-ins (each becomes a VST 3, a CLAP, a VST 2 and an Audio Unit): old 32-bit Mac VST 2 bundles (.vst) and Windows VST 2 plug-ins (.dll), given alone, in a folder, a
# zip or a disk image. Each becomes a 64-bit VST 2 in ~/Library/Audio/Plug-Ins/VST and, for an effect or instrument,
# an Audio Unit in .../Components. A 64-bit host reserves the low 4 GB the rewritten code needs, so the plug-in a host
# loads is a small shim (kit/m32/shim) and the rewritten plug-in runs beside it as Contents/Helpers/<Name>-host (a
# Windows plug-in's own files beside it in Contents/Helpers/data). Its editor runs in the helper and shows in the
# host's plug-in window (shim/editview.m).
PLUGS=(); PD=""
winscan() { while IFS= read -r l; do PLUGS+=("win${l%% *}|${l#* }"); done < <("$PY" -I -B "$K/kit/tools/winplug.py" scan "$@" 2>/dev/null); }
macscan() { while IFS= read -r p; do PLUGS+=("mac|$p"); done < <(find "$1" -maxdepth 3 \( -name '*.vst' -o -name '*.component' \) -type d 2>/dev/null); }
# Linux VST 2 plug-ins (x86-64 .so files exporting VSTPluginMain): lifted with DAISY's Linux helper (linux/plug/lxplug.c)
lxscan() { while IFS= read -r p; do PLUGS+=("lx|$p"); done < <("$PY" -I -B "$K/kit/tools/elf2mac.py" plugscan "$1" 2>/dev/null); }
noapps() { [ -z "$(find "$1" -maxdepth 3 \( -name '*.app' -o \( -iname '*.exe' ! -iname 'unins*' \) \) 2>/dev/null | head -1)" ]; }
case "$1" in
*.vst|*.vst/|*.component|*.component/) PLUGS=("mac|${1%/}");;   # an old Mac VST or Audio Unit
*.[dD][lL][lL]) winscan "$1";;
*.[vV][sS][tT]3|*.[vV][sS][tT]3/) winscan "${1%/}";;   # a Windows VST 3 plug-in (a module, or its bundle)
*.so) lxscan "$1";;
*.[zZ][iI][pP])
    mkdir -p "$W/unzip" && ditto -x -k "$1" "$W/unzip" 2>/dev/null && noapps "$W/unzip" && { macscan "$W/unzip"; winscan "$W/unzip"; lxscan "$W/unzip"; };;
*.[dD][mM][gG])
    PD=$(hdiutil attach -nobrowse -readonly -noautoopen "$1" 2>/dev/null | grep -o '/Volumes/.*' | head -1)
    if [ -n "$PD" ] && [ -z "$(find "$PD" -maxdepth 2 -name '*.app' -type d 2>/dev/null | head -1)" ]; then
        mkdir -p "$W/dmg"; while IFS= read -r p; do cp -R "$p" "$W/dmg/" && PLUGS+=("mac|$W/dmg/$(basename "$p")"); done < <(find "$PD" -maxdepth 3 \( -name '*.vst' -o -name '*.component' \) -type d 2>/dev/null)
        [ ${#PLUGS[@]} -gt 0 ] || { cp -R "$PD/." "$W/dmg/" 2>/dev/null; winscan "$W/dmg"; }
    fi
    [ -n "$PD" ] && hdiutil detach "$PD" -quiet;;
*)  if [ -d "$1" ] && noapps "$1"; then macscan "$1"; winscan "$1"; lxscan "$1"; fi;;
esac
plugins_run() {   # converts and installs everything in PLUGS, then ends the run
    PLUG="${DAISY_PLUGINS:-$HOME/Library/Audio/Plug-Ins}"; done_n=0; total=${#PLUGS[@]}; k=0; made=""
    for E in "${PLUGS[@]}"; do
        kind="${E%%|*}"; V="${E#*|}"; k=$((k + 1))
        t=$(basename "$V"); t="${t%.*}"
        n=$(printf '%s' "$t" | tr -cd 'A-Za-z0-9._ -' | sed 's/^[-. ]*//' | cut -c1-48); [ -n "$n" ] || continue   # a leading '-' would be read by plutil as an option
        B=$(mktemp -d "${DAISY_TMP:-/tmp}/daisy.XXXXXX") || exit 1
        RES=""; DATA=""
        case "$kind" in
        mac)
            exe=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$V/Contents/Info.plist" 2>/dev/null); [ -f "$V/Contents/MacOS/$exe" ] || exe=$(ls "$V/Contents/MacOS" | head -1)
            x="$V/Contents/MacOS/$exe"; ar=$(lipo -archs "$x" 2>/dev/null) || { rm -rf "$B"; continue; }
            # skipped only when it already runs on this Mac: code for its processor, and (an Audio Unit) registered the way
            # macOS still reads (Info.plist AudioComponents); one registered only by its resource file loads on no Mac now
            case " $ar " in *" $HOSTARCH "*)
                if [ "${V##*.}" != component ] || /usr/libexec/PlistBuddy -c 'Print :AudioComponents' "$V/Contents/Info.plist" >/dev/null 2>&1; then
                    echo "SKIP $t: it already runs natively on this Mac"; rm -rf "$B"; continue
                fi;;
            esac
            case " $ar " in *" i386 "*) ;; *) echo "SKIP $t: no 32-bit Intel code"; rm -rf "$B"; continue;; esac
            echo "STAGE Rewriting $t"; echo "PROGRESS $((5 + 85 * (k - 1) / total))"
            case "$ar" in i386) cp "$x" "$B/thin";; *) lipo -thin i386 "$x" -o "$B/thin" || { rm -rf "$B"; continue; };; esac
            if ! MACOSX_DEPLOYMENT_TARGET=13.0 "$PY" -I -B "$K/kit/tools/build_m32.py" --arch "$HOSTARCH" --plugin "$B/thin" "$B/o" > "$B/build.log" 2>&1 || [ ! -x "$B/o/program" ]; then
                cp "$B/build.log" "$K/last-build.log" 2>/dev/null   # the reason, for Send logs
                echo "SKIP $t: could not be rewritten ($(grep -m1 -E 'error|not supported' "$B/build.log"))"; rm -rf "$B"; continue
            fi
            HELPER="$B/o/program"; RES="$V/Contents/Resources"
            # the bundle's resources beside the helper's folder, as they will be in each front (an Audio Unit's
            # identity is read from its .rsrc by the helper: m32/au.m)
            [ -d "$RES" ] && ln -s "$RES" "$B/Resources";;
        win32)
            echo "STAGE Rewriting $t"; echo "PROGRESS $((5 + 85 * (k - 1) / total))"
            "$PY" -I -B "$K/kit/tools/winplug.py" stage "$V" "$B/data" || { echo "SKIP $t: could not copy its files"; rm -rf "$B"; continue; }
            if ! MACOSX_DEPLOYMENT_TARGET=13.0 "$PY" -I -B "$K/kit/tools/build.py" "$B/data" "$B/o" "$(basename "$V")" --auto --plugin --arch "$PARCH" > "$B/build.log" 2>&1; then :; fi
            HELPER="$B/o/$(printf '%s' "$t" | tr 'A-Z' 'a-z')"
            [ -x "$HELPER" ] || { echo "SKIP $t: could not be rewritten ($(grep -m1 -E 'error|FAILED|not supported' "$B/build.log"))"; rm -rf "$B"; continue; }
            ln -s ../data "$B/o/data"; DATA="$B/data";;
        win64)
            # the build's own name: letters and digits (its build script took "Airwindows Consolidated" as two words);
            # the installed bundles keep the plug-in's name
            nn=$(printf '%s' "$n" | tr -cd 'A-Za-z0-9'); [ -n "$nn" ] || nn=plugin
            echo "STAGE Rewriting $t"; echo "PROGRESS $((5 + 85 * (k - 1) / total))"
            "$PY" -I -B "$K/kit/tools/winplug.py" stage "$V" "$B/data" || { echo "SKIP $t: could not copy its files"; rm -rf "$B"; continue; }
            MACOSX_DEPLOYMENT_TARGET=13.0 DAISY_HOST=local DAISY_OUT="$B/o" DAISY_SYS="$K/kit/sys" "$PY" -I -B "$K/kit/tools/daisy64.py" "$B/data" "$(basename "$V")" "$nn" --plugin --arch "$PARCH" > "$B/build.log" 2>&1
            HELPER="$B/o/$nn.app/Contents/MacOS/$nn"
            [ -x "$HELPER" ] || { echo "SKIP $t: could not be rewritten ($(grep -m1 -E 'error|failed|not supported' "$B/build.log"))"; rm -rf "$B"; continue; }
            ln -s "$B/o/data" "$(dirname "$HELPER")/data"; DATA="$B/o/data";;
        lx)
            # the prebuilt Linux helper (kit/linux/lxplug) with this plug-in's file name in its slot, lifted with the
            # plug-in by elf2mac. The package is the plug-in and the libraries beside it (lib*.so*, not the other plug-ins
            # of its folder), copied: elf2mac takes no library whose real path is outside the package
            nn=$(printf '%s' "$n" | tr -cd 'A-Za-z0-9'); [ -n "$nn" ] || nn=plugin; so=$(basename "$V")
            [ -f "$K/kit/linux/lxplug" ] || { echo "SKIP $t: this DAISY has no Linux plug-in helper"; rm -rf "$B"; continue; }
            echo "STAGE Rewriting $t"; echo "PROGRESS $((5 + 85 * (k - 1) / total))"
            mkdir -p "$B/pkg/usr/bin" "$B/pkg/usr/lib"; cp "$V" "$B/pkg/usr/lib/$so"
            for l in "$(dirname "$V")"/lib*.so*; do [ -f "$l" ] && cp "$l" "$B/pkg/usr/lib/"; done
            "$PY" -I -B "$K/kit/tools/elf2mac.py" plugslot "$K/kit/linux/lxplug" "$so" "$B/pkg/usr/bin/$nn-lx" > "$B/build.log" 2>&1 \
                && "$PY" -I -B "$K/kit/tools/elf2mac.py" build "$B/pkg/usr/bin/$nn-lx" "$B/o" --name "$nn-host" --root "$B/pkg" --dlopen "$so" \
                     --arch "$([ "$PARCH" = universal ] && echo "$HOSTARCH" || echo "$PARCH")" >> "$B/build.log" 2>&1
            HELPER="$B/o/$nn-host"
            [ -x "$HELPER" ] || { echo "SKIP $t: could not be rewritten ($(grep -m1 -E 'PROBLEM|elf2mac:|error' "$B/build.log"))"; cp "$B/build.log" "$K/last-build.log" 2>/dev/null; rm -rf "$B"; continue; };;
        *)  rm -rf "$B"; continue;;
        esac
        # the rewritten plug-in on its own, once: it must open and answer with its identity before it is installed
        info=$(cd "$(dirname "$HELPER")" && M32_VST_FRAMES=2048 M32_VST_INFO="$B/daisy-plugin.info" "$HELPER" 2>&1); id=$(printf '%s\n' "$info" | sed -n 's/^vst: AEffect at [^,]*, id \(....\),.*/\1/p' | head -1)
        flags=$(printf '%s\n' "$info" | sed -n 's/.*flags 0x\([0-9a-f]*\)$/\1/p' | head -1); vendor=$(printf '%s\n' "$info" | sed -n "s/.*vendor '\(.*\)'$/\1/p" | head -1)
        nin=$(printf '%s\n' "$info" | sed -n 's/.*parameters, \([0-9]*\) in,.*/\1/p' | head -1)
        [ -n "$id" ] || { echo "SKIP $t: the rewritten plug-in did not open"; printf '%s\n' "$info" | tail -3 >> "$B/build.log"; cp "$B/build.log" "$K/last-build.log" 2>/dev/null; rm -rf "$B"; continue; }
        printf '%s' "$id" | LC_ALL=C grep -q '^[ -~]\{4\}$' || id=dsy0
        manu=$(printf '%s' "$vendor" | LC_ALL=C tr -cd 'A-Za-z0-9' | cut -c1-4); manu=$(printf '%-4s' "$manu" | tr ' ' '0'); manu="$(printf '%s' "${manu:0:1}" | tr a-z A-Z)${manu:1}"
        [ "$manu" = 0000 ] && manu=Dsy0
        # each plug-in's editor classes get names of their own: a host loads many converted plug-ins at once
        cls=$(printf '%s%s' "$n" "$id" | LC_ALL=C tr -cd 'A-Za-z0-9'); VIEW=(-DDV_CLASS="DaisyEditView_$cls" -DDV_FACTORY="DaisyViewFactory_$cls")
        helper_in() {   # helper_in <bundle Contents>: the rewritten plug-in and, for a Windows one, its files
            cp "$HELPER" "$1/Helpers/$n-host"; strip -S "$1/Helpers/$n-host" 2>/dev/null
            [ -n "$DATA" ] && cp -R "$DATA" "$1/Helpers/data"
            codesign -s - -f "$1/Helpers/$n-host" >/dev/null 2>&1
        }
        # VST 2: the shim, the helper, the plug-in's own Info.plist and resources
        S="$B/$n.vst/Contents"; mkdir -p "$S/MacOS" "$S/Helpers" "$S/Resources"
        [ -n "$RES" ] && cp -R "$RES/." "$S/Resources/" 2>/dev/null
        if [ "$kind" = mac ] && cp "$V/Contents/Info.plist" "$S/Info.plist" 2>/dev/null; then :; else printf '<?xml version="1.0"?><plist version="1.0"><dict/></plist>' > "$S/Info.plist"; fi
        plutil -convert xml1 "$S/Info.plist" 2>/dev/null
        plset "$S/Info.plist" CFBundleExecutable string "$n"; plset "$S/Info.plist" CFBundlePackageType string BNDL
        plset "$S/Info.plist" CFBundleIdentifier string "daisy.vst.$(printf '%s' "$n" | tr -cd 'A-Za-z0-9')"; plset "$S/Info.plist" CFBundleName string "$n"
        plok "$S/Info.plist" && [ "$(/usr/bin/plutil -extract CFBundleExecutable raw -o - "$S/Info.plist" 2>/dev/null)" = "$n" ] || { echo "SKIP $t: its Info.plist could not be written"; rm -rf "$B"; continue; }
        printf 'BNDL????' > "$S/PkgInfo"; helper_in "$S"
        clang -bundle -O2 -arch x86_64 -arch arm64 -mmacosx-version-min=11.0 "${VIEW[@]}" "$K/kit/m32/shim/vstshim.c" "$K/kit/m32/shim/editview.m" -framework Cocoa -o "$S/MacOS/$n" >> "$B/build.log" 2>&1 \
            || clang -bundle -O2 -mmacosx-version-min=11.0 "${VIEW[@]}" "$K/kit/m32/shim/vstshim.c" "$K/kit/m32/shim/editview.m" -framework Cocoa -o "$S/MacOS/$n" >> "$B/build.log" 2>&1 || { echo "SKIP $t: the shim did not build"; rm -rf "$B"; continue; }
        codesign -s - -f --deep "$B/$n.vst" >/dev/null 2>&1
        mkdir -p "$PLUG/VST"; rm -rf "$PLUG/VST/$n.vst"; mv "$B/$n.vst" "$PLUG/VST/$n.vst" || { echo "FAILED: could not install $n in $PLUG/VST"; exit 1; }
        made="$made $n.vst"
        # VST 3 (m32/shim/vst3shim.c): the same helper behind a VST 3 front, for hosts that prefer or only take VST 3.
        # Its class id comes from the plug-in's name and id, so a converted plug-in keeps it across conversions.
        V3="$B/$n.vst3/Contents"; mkdir -p "$V3/MacOS" "$V3/Helpers" "$V3/Resources"
        [ -n "$RES" ] && cp -R "$RES/." "$V3/Resources/" 2>/dev/null
        cid=$(printf 'daisy.vst3:%s:%s' "$n" "$id" | md5 -q | tr 'a-f' 'A-F')
        sub=Fx; [ $(( 0x${flags:-0} & 0x100 )) != 0 ] && sub="Instrument|Synth"
        cat > "$V3/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>$(xesc "$n")</string>
<key>CFBundleIdentifier</key><string>daisy.vst3.$(printf '%s' "$n" | tr -cd 'A-Za-z0-9')</string>
<key>CFBundleName</key><string>$(xesc "$n")</string><key>CFBundlePackageType</key><string>BNDL</string>
<key>CFBundleSignature</key><string>????</string><key>CFBundleVersion</key><string>1.0</string>
</dict></plist>
PLIST
        plok "$V3/Info.plist" || echo "NOTE $t: the VST 3 version's Info.plist is not valid"
        printf 'BNDL????' > "$V3/PkgInfo"; helper_in "$V3"
        v3name=$(printf '%s' "$n" | tr -d '"\\'); v3vendor=$(printf '%s' "${vendor:-DAISY}" | tr -d '"\\')
        if clang -bundle -O2 -arch x86_64 -arch arm64 -mmacosx-version-min=11.0 "${VIEW[@]}" -DV3_NAME="\"$v3name\"" -DV3_VENDOR="\"$v3vendor\"" -DV3_CID="\"$cid\"" -DV3_SUB="\"$sub\"" \
               "$K/kit/m32/shim/vst3shim.c" "$K/kit/m32/shim/editview.m" -framework Cocoa -framework CoreFoundation -o "$V3/MacOS/$n" >> "$B/build.log" 2>&1 \
           || clang -bundle -O2 -mmacosx-version-min=11.0 "${VIEW[@]}" -DV3_NAME="\"$v3name\"" -DV3_VENDOR="\"$v3vendor\"" -DV3_CID="\"$cid\"" -DV3_SUB="\"$sub\"" \
               "$K/kit/m32/shim/vst3shim.c" "$K/kit/m32/shim/editview.m" -framework Cocoa -framework CoreFoundation -o "$V3/MacOS/$n" >> "$B/build.log" 2>&1; then
            codesign -s - -f --deep "$B/$n.vst3" >/dev/null 2>&1
            mkdir -p "$PLUG/VST3"; rm -rf "$PLUG/VST3/$n.vst3"; mv "$B/$n.vst3" "$PLUG/VST3/$n.vst3" && made="$made $n.vst3"
        else echo "NOTE $t: the VST 3 version did not build (the VST 2 and Audio Unit ones did)"; fi
        # CLAP (m32/shim/clapshim.c): the same helper behind a CLAP front (Bitwig, REAPER, FL Studio)
        CB="$B/$n.clap/Contents"; mkdir -p "$CB/MacOS" "$CB/Helpers" "$CB/Resources"
        [ -n "$RES" ] && cp -R "$RES/." "$CB/Resources/" 2>/dev/null
        clid="systems.nullmoth.daisy.$(printf '%s' "$n" | tr -cd 'A-Za-z0-9').$(printf '%s' "$id" | LC_ALL=C tr -cd 'A-Za-z0-9')"
        clsynth=0; [ $(( 0x${flags:-0} & 0x100 )) != 0 ] && clsynth=1
        printf '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict><key>CFBundleExecutable</key><string>%s</string><key>CFBundleIdentifier</key><string>%s</string><key>CFBundleName</key><string>%s</string><key>CFBundlePackageType</key><string>BNDL</string><key>CFBundleVersion</key><string>1.0</string></dict></plist>\n' "$(xesc "$n")" "$(xesc "$clid")" "$(xesc "$n")" > "$CB/Info.plist"
        printf 'BNDL????' > "$CB/PkgInfo"; helper_in "$CB"
        if clang -bundle -O2 -arch x86_64 -arch arm64 -mmacosx-version-min=11.0 "${VIEW[@]}" -DCL_NAME="\"$v3name\"" -DCL_VENDOR="\"$v3vendor\"" -DCL_ID="\"$clid\"" -DCL_SYNTH=$clsynth \
               "$K/kit/m32/shim/clapshim.c" "$K/kit/m32/shim/editview.m" -framework Cocoa -o "$CB/MacOS/$n" >> "$B/build.log" 2>&1 \
           || clang -bundle -O2 -mmacosx-version-min=11.0 "${VIEW[@]}" -DCL_NAME="\"$v3name\"" -DCL_VENDOR="\"$v3vendor\"" -DCL_ID="\"$clid\"" -DCL_SYNTH=$clsynth \
               "$K/kit/m32/shim/clapshim.c" "$K/kit/m32/shim/editview.m" -framework Cocoa -o "$CB/MacOS/$n" >> "$B/build.log" 2>&1; then
            codesign -s - -f --deep "$B/$n.clap" >/dev/null 2>&1
            mkdir -p "$PLUG/CLAP"; rm -rf "$PLUG/CLAP/$n.clap"; mv "$B/$n.clap" "$PLUG/CLAP/$n.clap" && made="$made $n.clap"
        else echo "NOTE $t: the CLAP version did not build"; fi
        # Audio Unit: an effect ('aufx') or, for a synth (effFlagsIsSynth), an instrument ('aumu') played by MIDI
        autype=""; [ $(( 0x${flags:-0} & 0x100 )) != 0 ] && autype=aumu; [ -z "$autype" ] && [ "${nin:-0}" -gt 0 ] && autype=aufx
        if [ -n "$autype" ]; then
            C="$B/$n.component/Contents"; mkdir -p "$C/MacOS" "$C/Helpers" "$C/Resources"
            [ -n "$RES" ] && cp -R "$RES/." "$C/Resources/" 2>/dev/null
            cp "$B/daisy-plugin.info" "$C/Resources/"   # what the unit tells hosts before its helper runs
            cat > "$C/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>$(xesc "$n")</string>
<key>CFBundleIdentifier</key><string>daisy.au.$(printf '%s' "$n" | tr -cd 'A-Za-z0-9')</string>
<key>CFBundleName</key><string>$(xesc "$n")</string>
<key>CFBundlePackageType</key><string>BNDL</string>
<key>CFBundleVersion</key><string>1.0</string>
<key>AudioComponents</key><array><dict>
<key>type</key><string>$(xesc "$autype")</string><key>subtype</key><string>$(xesc "$id")</string><key>manufacturer</key><string>$(xesc "$manu")</string>
<key>name</key><string>$(xesc "${vendor:-DAISY}: $n")</string><key>description</key><string>$(xesc "$n") (converted plug-in)</string>
<key>version</key><integer>65536</integer><key>factoryFunction</key><string>M32AUFactory</string>
</dict></array>
</dict></plist>
PLIST
            plok "$C/Info.plist" || { echo "NOTE $t: the Audio Unit's Info.plist is not valid: the Audio Unit is left out"; C=""; }
            [ -n "$C" ] && helper_in "$C"
            if [ -n "$C" ] && { clang -bundle -O2 -arch x86_64 -arch arm64 -mmacosx-version-min=11.0 -DDV_AU "${VIEW[@]}" "$K/kit/m32/shim/aushim.c" "$K/kit/m32/shim/editview.m" -framework AudioToolbox -framework AudioUnit -framework Cocoa -framework CoreFoundation -o "$C/MacOS/$n" >> "$B/build.log" 2>&1 \
               || clang -bundle -O2 -mmacosx-version-min=11.0 -DDV_AU "${VIEW[@]}" "$K/kit/m32/shim/aushim.c" "$K/kit/m32/shim/editview.m" -framework AudioToolbox -framework AudioUnit -framework Cocoa -framework CoreFoundation -o "$C/MacOS/$n" >> "$B/build.log" 2>&1; }; then
                codesign -s - -f --deep "$B/$n.component" >/dev/null 2>&1
                mkdir -p "$PLUG/Components"; rm -rf "$PLUG/Components/$n.component"; mv "$B/$n.component" "$PLUG/Components/$n.component" && made="$made $n.component"
                echo "AU $n $autype $id $manu"
            fi
        fi
        rm -rf "$B"; done_n=$((done_n + 1))
    done
    rm -rf "$W"
    [ $done_n -gt 0 ] || { echo "FAILED: none of these plug-ins could be converted"; exit 1; }
    killall -9 AudioComponentRegistrar >/dev/null 2>&1    # the system rereads the Components folder
    echo "PROGRESS 100"; echo "DONE $PLUG ($done_n plug-ins:$made)"; exit 0
}
[ ${#PLUGS[@]} -gt 0 ] && plugins_run
rm -rf "$W/unzip" "$W/dmg"
# ---- an old 32-bit Mac program: an .app (or a disk image holding one) whose code is 32-bit Intel only ----
MA="$1"; DMG=""
case "$1" in *.[dD][mM][gG])
    # a disk image with a licence to accept: the licence is the user's to read and accept (attach would wait for an
    # answer on a terminal that is not there), so DAISY says how, and never accepts it for them
    if hdiutil imageinfo "$1" 2>/dev/null | grep -qiE 'Software License Agreement: *true'; then
        echo "FAILED: this disk image asks you to accept a licence first. Open it once in Finder and accept it there, then drop the app from it on DAISY."; exit 1; fi
    DMG=$(hdiutil attach -nobrowse -readonly -noautoopen "$1" < /dev/null 2>/dev/null | grep -o '/Volumes/.*' | head -1)
    # several apps in one image: the one named like the image's volume, else the largest (an uninstaller or helper is
    # small), and the user is told which (find's order picked one at random)
    if [ -n "$DMG" ]; then
        dapps=(); while IFS= read -r -d '' a; do dapps+=("$a"); done < <(find "$DMG" -maxdepth 2 -name '*.app' -type d -print0 2>/dev/null)
        MA="${dapps[0]:-}"
        if [ ${#dapps[@]} -gt 1 ]; then
            pick=""; for a in "${dapps[@]}"; do [ "$(basename "$a" .app)" = "$(basename "$DMG")" ] && pick="$a"; done
            [ -n "$pick" ] || pick=$(for a in "${dapps[@]}"; do printf '%s\t%s\n' "$(du -sk "$a" 2>/dev/null | cut -f1)" "$a"; done | sort -rn | head -1 | cut -f2-)
            MA="$pick"; echo "NOTE The disk image holds ${#dapps[@]} apps; converting $(basename "$MA"). To convert another, drop it from the disk image instead."
        fi
    fi
    [ -n "$MA" ] && { cp -R "$MA" "$W/" && MA="$W/$(basename "$MA")"; }
    [ -n "$DMG" ] && hdiutil detach "$DMG" -quiet
    [ -d "$MA/Contents/MacOS" ] || { echo "FAILED: no Mac app found in that disk image"; exit 1; };;
esac
# a Mac app's own entitlements (network, microphone, camera...), read now while it is at hand: install_app keeps them
MAC_APP=""; MAC_ENTS=""
if [ -d "$MA/Contents/MacOS" ]; then MAC_APP=1; MAC_ENTS=$(codesign -d --entitlements - --xml "$MA" 2>/dev/null | "$PY" -I -c 'import plistlib, sys
try: d = plistlib.loads(sys.stdin.buffer.read())
except Exception: d = {}
print(" ".join(k for k, v in d.items() if v is True))' 2>/dev/null); fi
# ---- a 64-bit Intel Mac app on Apple silicon: its program rewritten to arm64 (tools/build_m64.py, docs/MAC64.md) ----
# The bundle is kept as it is (Info.plist, resources, nibs); its main program is replaced by the rewritten one and the
# program's image goes into Resources. An app that already has arm64 code runs natively and needs nothing.
if [ -d "$MA/Contents/MacOS" ] && [ "$HOSTARCH" = arm64 ]; then
    m64main=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$MA/Contents/Info.plist" 2>/dev/null)
    m64ar=$(lipo -archs "$MA/Contents/MacOS/$m64main" 2>/dev/null)
    case " $m64ar " in *" arm64 "*) echo "FAILED: this app already has Apple silicon code; it runs natively and needs no converting"; exit 1;; esac
    case " $m64ar " in *" x86_64 "*)
        t=$(basename "${MA%/}"); t="${t%.app}"; t=$(printf '%s' "$t" | tr -d '/:'); n=$(printf '%s' "$t" | tr -cd 'A-Za-z0-9' | cut -c1-24); [ -n "$n" ] || n=game
        case "$t" in ''|.|..|-*|*/*) t="$n";; esac
        D="$OUT/$t"; B=$(mktemp -d "${DAISY_TMP:-/tmp}/daisy.XXXXXX") || exit 1; : > "$B/build.log"
        trap 'rm -rf "$B"' EXIT
        # an app built on a language runtime (Electron, a bundled Java, self-contained .NET, a Node helper): the runtime
        # becomes its arm64 build of the same version (tools/rt_swap.py); what x86-64 code is left - native modules and
        # JNI libraries the runtime loads, a launcher - is rewritten: a library with --library, beside where it was
        m64rt=$("$PY" -I -B "$K/kit/tools/rt_swap.py" detect "$MA" 2>>"$B/build.log") \
            || { cp "$B/build.log" "$K/last-build.log" 2>/dev/null; tail -3 "$B/build.log"; echo "FAILED: DAISY could not read which runtime this app is built on"; exit 1; }
        if [ -n "$m64rt" ] && [ "$m64rt" != "[]" ]; then
            echo "STAGE Replacing the app's runtime with its Apple silicon build"; echo "PROGRESS 10"
            ditto "$MA" "$B/$t.app" || { cp "$B/build.log" "$K/last-build.log" 2>/dev/null; echo "FAILED: could not copy the app"; exit 1; }
            if ! PY="$PY" bash "$K/kit/tools/m64_rtapp.sh" "$B/$t.app" "$B/rtw" 2>>"$B/build.log"; then
                cp "$B/build.log" "$K/last-build.log" 2>/dev/null; grep -m3 -E 'rt_swap:|build_m64:|m64_rtapp:' "$B/build.log"; echo "FAILED: the app's runtime could not be replaced"; exit 1; fi
            rm -rf "$B/rtw"
            for k in LSArchitecturePriority LSRequiresNativeExecution; do /usr/libexec/PlistBuddy -c "Delete :$k" "$B/$t.app/Contents/Info.plist" >/dev/null 2>&1; done
            cp "$B/build.log" "$K/last-build.log" 2>/dev/null
            rm -f "$B/build.log"; rm -rf "$W"
            keep_data; rm -rf "$D"; mkdir -p "$OUT"; mv "$B" "$D"; chmod 755 "$D"; trap - EXIT; cd "$D" || exit 1
            install_app "$t" "$D"; exit 0
        fi
        echo "STAGE Rewriting $m64main for Apple silicon"; echo "PROGRESS 10"
        # the app's other x86-64 code: plug-ins and libraries it loads by itself (dlopen, NSBundle) go in with the program
        # (build_m64 carries the libraries it links already); other programs in it (helpers, XPC services) are
        # rewritten one by one below
        m64with=(); m64helpers=(); m64sysplug=()
        while IFS= read -r -d '' f; do
            [ "$f" = "$MA/Contents/MacOS/$m64main" ] && continue
            fk=$(file -b "$f")
            case "$fk" in *arm64*) continue;; esac   # it has Apple silicon code already: it runs as it is
            case "$fk" in
                *executable*x86_64*|*x86_64*executable*) m64helpers+=("$f");;
                *bundle*x86_64*|*x86_64*bundle*|*dynamically\ linked\ shared\ library*x86_64*|*x86_64*dynamically\ linked\ shared\ library*)
                    # a plug-in the Mac itself loads (Quick Look, Spotlight), not the app: an arm64 library of its own
                    case "$f" in */Library/QuickLook/*|*/Library/Spotlight/*) m64sysplug+=("$f");; *) m64with+=(--with "$f");; esac;;
            esac
        done < <(find "$MA/Contents" -type f -perm -u+x -print0 2>/dev/null; find "$MA/Contents" -type f \( -name '*.dylib' -o -name '*.so' \) -print0 2>/dev/null)
        if ! MACOSX_DEPLOYMENT_TARGET=11.0 "$PY" -I -B "$K/kit/tools/build_m64.py" "$MA/Contents/MacOS/$m64main" "$B/m64" ${m64with[@]+"${m64with[@]}"} >> "$B/build.log" 2>&1; then
            cp "$B/build.log" "$K/last-build.log" 2>/dev/null
            grep -m3 -E 'build_m64:|error' "$B/build.log"; echo "FAILED: this Intel Mac app could not be rewritten for Apple silicon yet"; exit 1
        fi
        echo "STAGE Building the Mac app"; echo "PROGRESS 90"
        cp -R "$MA" "$B/$t.app" && cp "$B/m64/program" "$B/$t.app/Contents/MacOS/$m64main" && mkdir -p "$B/$t.app/Contents/Resources" \
            && cp "$B/m64/program.img" "$B/$t.app/Contents/Resources/m64.img" || { cp "$B/build.log" "$K/last-build.log" 2>/dev/null; echo "FAILED: could not assemble the app"; exit 1; }
        for f in "$B"/m64/program.[0-9]*.img; do [ -f "$f" ] || continue; k=${f##*/program.}; cp "$f" "$B/$t.app/Contents/Resources/m64.$k"; done
        # a C++ program's libc++ with x86-64's layouts (tools/cxx_kit.py): the program finds it in the app's Frameworks
        if [ -f "$B/m64/libdaisycxx.dylib" ]; then mkdir -p "$B/$t.app/Contents/Frameworks" && cp "$B/m64/libdaisycxx.dylib" "$B/$t.app/Contents/Frameworks/"; fi
        hk=0
        for f in ${m64helpers[@]+"${m64helpers[@]}"}; do
            hk=$((hk + 1)); rel=${f#"$MA/"}; hn=$(basename "$f")
            echo "STAGE Rewriting $hn for Apple silicon"
            if MACOSX_DEPLOYMENT_TARGET=11.0 "$PY" -I -B "$K/kit/tools/build_m64.py" "$f" "$B/m64h$hk" >> "$B/build.log" 2>&1; then
                [ -f "$B/m64h$hk/libdaisycxx.dylib" ] && { mkdir -p "$(dirname "$B/$t.app/$rel")/../Frameworks"; cp "$B/m64h$hk/libdaisycxx.dylib" "$(dirname "$B/$t.app/$rel")/../Frameworks/"; }
                hr="$(dirname "$B/$t.app/$rel")/../Resources"; mkdir -p "$hr" && cp "$B/m64h$hk/program" "$B/$t.app/$rel" \
                    && cp "$B/m64h$hk/program.img" "$hr/$hn.m64.img" && for g in "$B/m64h$hk"/program.[0-9]*.img; do [ -f "$g" ] || continue; cp "$g" "$hr/$hn.m64.${g##*/program.}"; done
            else
                echo "WARNING: $rel (a helper program in the app) could not be rewritten: the app runs without it"; grep -m2 'build_m64:' "$B/build.log" | tail -1
            fi
            rm -rf "$B/m64h$hk"
        done
        for f in ${m64sysplug[@]+"${m64sysplug[@]}"}; do
            hk=$((hk + 1)); rel=${f#"$MA/"}; bn=$(basename "$f")
            echo "STAGE Rewriting $bn for Apple silicon"
            if MACOSX_DEPLOYMENT_TARGET=11.0 "$PY" -I -B "$K/kit/tools/build_m64.py" "$f" "$B/m64q$hk" --library >> "$B/build.log" 2>&1; then
                for g in "$B/m64q$hk/$bn" "$B/m64q$hk/$bn".img "$B/m64q$hk/$bn".[0-9]*.img "$B/m64q$hk/libdaisycxx.dylib"; do [ -f "$g" ] && cp "$g" "$(dirname "$B/$t.app/$rel")/"; done
            else
                echo "WARNING: $rel (a plug-in the Mac loads) could not be rewritten: the app runs without it"
            fi
            rm -rf "$B/m64q$hk"
        done
        # the Intel-only switches an app may carry: they would send macOS to Rosetta for an arm64 program
        for k in LSArchitecturePriority LSRequiresNativeExecution; do /usr/libexec/PlistBuddy -c "Delete :$k" "$B/$t.app/Contents/Info.plist" >/dev/null 2>&1; done
        cp "$B/build.log" "$K/last-build.log" 2>/dev/null
        rm -rf "$B/m64" "$B/build.log" "$W"
        keep_data; rm -rf "$D"; mkdir -p "$OUT"; mv "$B" "$D"; chmod 755 "$D"; trap - EXIT; cd "$D" || exit 1
        install_app "$t" "$D"; exit 0;;
    esac
fi
if [ -d "$MA/Contents/MacOS" ]; then
    t=$(basename "${MA%/}"); t="${t%.app}"; t=$(printf '%s' "$t" | tr -d '/:'); n=$(printf '%s' "$t" | tr -cd 'A-Za-z0-9' | cut -c1-24); [ -n "$n" ] || n=game
    case "$t" in ''|.|..|-*|*/*) t="$n";; esac
    D="$OUT/$t"; B=$(mktemp -d "${DAISY_TMP:-/tmp}/daisy.XXXXXX") || exit 1; : > "$B/build.log"
    echo "STAGE Reading $t"; echo "PROGRESS 5"
    main=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$MA/Contents/Info.plist" 2>/dev/null); ok=""; any32=""; has64=""
    # The libraries the app ships inside it (Frameworks): rewritten with the program, 32-bit Intel ones only.
    libs=(); k=0; kind=""
    while IFS= read -r f; do
        ar=$(lipo -archs "$f" 2>/dev/null) || continue; case " $ar " in *" i386 "*) ;; *) continue;; esac
        k=$((k + 1)); lt="$B/lib$k"; case "$ar" in i386) cp "$f" "$lt";; *) lipo -thin i386 "$f" -o "$lt" || continue;; esac; libs+=(--lib "$lt")
    done < <(find "$MA/Contents/Frameworks" -type f -perm -u+x 2>/dev/null | grep -v '/Headers/\|/Resources/' | sort -u)
    # First pass: an SDL game anywhere in the bundle (an SDL game often ships a Cocoa launcher as the bundle's main
    # program). Second pass: the bundle's own program as a Cocoa or Carbon app, with its libraries.
    for pass in sdl app; do
        for x in "$MA/Contents/MacOS/$main" "$MA/Contents/MacOS"/*; do   # the bundle's own program first, then the others in it
            [ -f "$x" ] || continue; ar=$(lipo -archs "$x" 2>/dev/null) || continue
            case " $ar " in *" x86_64 "*|*" arm64 "*) has64=1; continue;; esac
            case " $ar " in *" i386 "*) ;; *) continue;; esac
            any32=1; thin="$B/thin"; case "$ar" in i386) cp "$x" "$thin";; *) lipo -thin i386 "$x" -o "$thin" || continue;; esac
            # only programs (Mach-O file type 2): a library beside the program (Firefox keeps a 14 MB XUL there) is
            # not a program to try, and rewriting it only to find no main took over half an hour
            [ "$(od -An -tu4 -j12 -N4 "$thin" | tr -d ' ')" = 2 ] || continue
            echo "STAGE Rewriting $(basename "$x")"; echo "PROGRESS 15"
            if [ $pass = sdl ]; then
                M32_REQUIRE_SDL=1 MACOSX_DEPLOYMENT_TARGET=13.0 "$PY" -I -B "$K/kit/tools/build_m32.py" --arch "$HOSTARCH" "$thin" "$B/o" >> "$B/build.log" 2>&1 && [ -x "$B/o/program" ] && { ok=1; break 2; }
            else
                MACOSX_DEPLOYMENT_TARGET=13.0 "$PY" -I -B "$K/kit/tools/build_m32.py" --arch "$HOSTARCH" "$thin" "$B/o" "${libs[@]}" >> "$B/build.log" 2>&1 && [ -x "$B/o/program" ] && { ok=1; kind=app; break 2; }
                rm -rf "$B/o"; break                  # an app is its bundle's own program, not a helper beside it
            fi
            rm -rf "$B/o"
        done
    done
    cp "$B/build.log" "$K/last-build.log" 2>/dev/null
    if [ -z "$ok" ]; then
        [ -z "$any32" ] && [ -n "$has64" ] && { echo "FAILED: this app already has a 64-bit version; it does not need converting"; exit 1; }
        [ -z "$any32" ] && { echo "FAILED: no 32-bit Intel program in this app (PowerPC-only apps are not supported)"; exit 1; }
        cp "$B/build.log" "$K/last-build.log" 2>/dev/null; grep -E "not supported|error|ndefined" "$B/build.log" | head -4; echo "FAILED: this 32-bit Mac app is not a kind DAISY can convert yet"; exit 1
    fi
    echo "STAGE Building the Mac app"; echo "PROGRESS 90"
    mkdir -p "$B/$n.app/Contents/MacOS" "$B/$n.app/Contents/Resources" "$B/data"
    cp "$B/o/program" "$B/$n.app/Contents/MacOS/$n"
    if [ "$kind" = app ]; then       # a Cocoa or Carbon app: its own Info.plist (document types, main nib) and resources
        cp -R "$MA/Contents/Resources/." "$B/$n.app/Contents/Resources/" 2>/dev/null; cp "$MA/Contents/Info.plist" "$B/$n.app/Contents/Info.plist"
        plutil -convert xml1 "$B/$n.app/Contents/Info.plist" 2>/dev/null
        plset "$B/$n.app/Contents/Info.plist" CFBundleExecutable string "$n"; plset "$B/$n.app/Contents/Info.plist" LSMinimumSystemVersion string 13.0
        /usr/libexec/PlistBuddy -c "Delete :LSRequiresCarbon" "$B/$n.app/Contents/Info.plist" >/dev/null 2>&1
    else
        cp -R "$MA/Contents/Resources/." "$B/data/" 2>/dev/null
        printf '<?xml version="1.0"?><plist version="1.0"><dict><key>CFBundleExecutable</key><string>%s</string><key>CFBundleIdentifier</key><string>daisy.%s</string><key>CFBundleName</key><string>%s</string><key>CFBundlePackageType</key><string>APPL</string><key>LSMinimumSystemVersion</key><string>13.0</string><key>NSHighResolutionCapable</key><false/></dict></plist>' "$(xesc "$n")" "$(xesc "$n")" "$(xesc "$n")" > "$B/$n.app/Contents/Info.plist"
    fi
    echo "STAGE Finishing"; echo "PROGRESS 97"
    rm -rf "$B/o" "$B/thin" "$B"/lib[0-9]* "$B/build.log" "$W"; [ -d "$D/data" ] && cp -Rn "$D/data/." "$B/data/" 2>/dev/null   # files the user added to data are kept
    rm -rf "$D"; mkdir -p "$OUT"; mv "$B" "$D"; chmod 755 "$D"; cd "$D" || exit 1
    [ "$n" = "$t" ] || mv "$n.app" "$t.app"
    /usr/bin/plutil -replace CFBundleName -string "$t" "$t.app/Contents/Info.plist" >/dev/null 2>&1
    # App Nap stretched the timers of a program whose window was covered (Audacity sat on its splash screen for
    # minutes, each start-up sleep taking seconds): a converted program keeps its timing in the background, as on Windows
    /usr/libexec/PlistBuddy -c "Add :LSAppNapIsDisabled bool true" "$t.app/Contents/Info.plist" >/dev/null 2>&1
    # plain http:// is allowed, as it is on Windows and on the Macs these old apps came from (App Transport Security
    # refused TrackMania's master server, http://nations.trackmaniaforever.com, so the game said it was not online)
    /usr/libexec/PlistBuddy -c "Add :NSAppTransportSecurity dict" -c "Add :NSAppTransportSecurity:NSAllowsArbitraryLoads bool true" "$t.app/Contents/Info.plist" >/dev/null 2>&1
    # the app's own icon: an app bundle keeps its own Info.plist and icon; an SDL game gets the largest .icns its bundle
    # carried (now in data); DAISY's only when there is none
    if [ "$kind" != app ]; then
        ic=$(ls -S "$D/data"/*.icns 2>/dev/null | head -1); [ -n "$ic" ] || ic="$R/daisy.icns"
        [ -f "$ic" ] && cp "$ic" "$t.app/Contents/Resources/AppIcon.icns" && /usr/libexec/PlistBuddy -c 'Add :CFBundleIconFile string AppIcon' "$t.app/Contents/Info.plist" >/dev/null 2>&1
    fi
    strip -S "$t.app/Contents/MacOS/"* 2>/dev/null; install_app "$t" "$D"; exit 0
fi
# DAISY_EXE=<program>: the user chose the game's program (DAISY.app's list or its Choose button), absolute or relative
# to the game's folder. A dropped folder is checked here, so a wrong choice stops before anything is copied; for an
# installer or archive the folder exists only once intake has unpacked it, and intake checks it there the same way.
if [ -n "$DAISY_EXE" ]; then
    if [ -d "$1" ]; then
        DAISY_EXE=$("$PY" -I -B "$K/kit/tools/intake.py" --check-exe "${1%/}" "$DAISY_EXE" 2>&1) || { echo "FAILED: $DAISY_EXE"; exit 1; }
    fi
    export DAISY_EXE; echo "program chosen: $DAISY_EXE"
fi
echo "STAGE Unpacking $(basename "$1")"; echo "PROGRESS 2"
# unpacking reports by size: a folder copies 1:1; an installer or archive is assumed to expand to about 2.5x
src=$(du -sk "$1" | cut -f1); [ -d "$1" ] || src=$((src * 5 / 2)); [ "$src" -gt 0 ] || src=1
( while sleep 1; do n=$(du -sk "$W/game" 2>/dev/null | cut -f1); echo "PROGRESS $((2 + 10 * ${n:-0} / src > 11 ? 11 : 2 + 10 * ${n:-0} / src))"; done ) & mon=$!
j=$("$PY" -I -B "$K/kit/tools/intake.py" "$1" "$W/game" 2>"$W/intake.err"); rc=$?; kill $mon 2>/dev/null; wait $mon 2>/dev/null; j=$(printf '%s\n' "$j" | tail -1)
get() { "$PY" -I -B -c 'import json,sys; v=json.loads(sys.argv[1]).get(sys.argv[2]); print("" if v is None else v)' "$j" "$1"; }
# Known malware is caught here, before anything is built (tools/malscan.py, docs/SECURITY.md): every program, library
# and jar of what was unpacked, against open malware rules. A match stops the conversion and hands the app what was
# found ("FLAGGED <json>"); the app explains it and asks, with Don't Allow as the default. Allow Anyway runs again with
# DAISY_ALLOW_FLAGGED=1: the scan still runs, and a flagged program is always sandboxed (Full access is ignored for
# it), so a false alarm costs nothing and a real one stays boxed in. A scan that cannot run stops too (never clean).
SCANDIR=$( [ $rc = 0 ] && [ -n "$j" ] && { get top; } ); [ -n "$SCANDIR" ] || SCANDIR=$( [ $rc = 0 ] && [ -n "$j" ] && get folder )
FLAGGED_ALLOWED=""
if [ -n "$SCANDIR" ]; then
    echo "STAGE Checking for known malware"
    sr=$("$PY" -I -B "$K/kit/tools/malscan.py" "$SCANDIR" --json 2>/dev/null); src=$?
    # exit 1 is a finding only with the report that says so: Python also exits 1 when the scanner itself crashes,
    # which read as "known malware" (a crash is a scan that could not run: handled below as one)
    if [ "$src" = 1 ] && [ "$(printf '%s' "$sr" | "$PY" -I -c 'import json, sys
try: r = json.load(sys.stdin); print("found" if r.get("status") == "found" and r.get("matches") else "")
except Exception: print("")' 2>/dev/null)" != found ]; then src=3; fi
    if [ "$src" = 1 ] && [ -z "$DAISY_ALLOW_FLAGGED" ]; then
        echo "FLAGGED $(printf '%s' "$sr" | tr -d '\n')"
        what=$(printf '%s' "$sr" | "$PY" -I -c 'import json,sys; m=json.load(sys.stdin)["matches"]; print("; ".join(x["file"] + ": " + ", ".join(a["family"] for a in x["about"]) for x in m[:3]) + (" and %d more" % (len(m) - 3) if len(m) > 3 else ""))')
        echo "FAILED: DAISY found what looks like known malware ($what). Nothing was converted. To convert it anyway, run again with DAISY_ALLOW_FLAGGED=1."; exit 1
    elif [ "$src" = 1 ]; then
        FLAGGED_ALLOWED=1; echo "NOTE You chose to convert a program DAISY flagged as malware. It always runs in the sandbox."
    elif [ "$src" != 0 ] && [ -z "$DAISY_ALLOW_FLAGGED" ]; then
        echo "FAILED: DAISY could not check this download for malware (its scanner is missing or damaged). Reinstall DAISY, or run again with DAISY_ALLOW_FLAGGED=1 to convert it unchecked."; exit 1
    fi
fi
# a Java program (intake.py says kind "java"): the jar compiled ahead of time into a Mac program (tools/java2mac.py,
# GraalVM Native Image, fetched once), started in the package's folder, where it reads its files
if [ $rc = 0 ] && [ -n "$j" ] && [ "$(get kind)" = java ]; then
    lf=$(get folder); jar=$(get jar)
    t="${DAISY_TITLE:-$(get title)}"; [ -n "$t" ] || t=$(basename "$jar" .jar); t=$(printf '%s' "$t" | tr -d '/:')
    n=$(printf '%s' "$t" | tr -cd 'A-Za-z0-9' | cut -c1-24); [ -n "$n" ] || n=program
    case "$t" in ''|.|..|-*|*/*) t="$n";; esac
    D="$OUT/$t"; B=$(mktemp -d "${DAISY_TMP:-/tmp}/daisy.XXXXXX") || exit 1; trap 'rm -rf "$B"' EXIT
    echo "STAGE Compiling $(basename "$jar") for the Mac"; echo "PROGRESS 15"
    "$PY" -I -B "$K/kit/tools/java2mac.py" "$lf" "$jar" "$B/o" --name "$n" --fetch > "$B/build.log" 2>&1
    NET=1   # a jar's classes are compressed: its network use cannot be read from its bytes
    [ -x "$B/o/$n" ] || { cp "$B/build.log" "$K/last-build.log" 2>/dev/null; grep -E "java2mac:|Error|error" "$B/build.log" | tail -8; echo "FAILED: the Java program did not build"; exit 1; }
    echo "PROGRESS 90"; echo "STAGE Finishing"
    # the program is the app's own executable: the App Sandbox starts only a bundle's main executable (a script here
    # that ran it had the sandbox stop it at launch); before Java starts it moves itself into its DAISY folder's data
    # (named by daisy-root): the program's files, where it may write as beside its jar on Windows (local saves)
    A="$B/$n.app/Contents"; mkdir -p "$A/MacOS" "$A/Resources"; mv "$B/o/$n" "$A/MacOS/$n"
    for l in "$B/o"/*.dylib; do [ -e "$l" ] && mv "$l" "$A/MacOS/"; done
    # the runtime the program ships (a JRE, a jlink image) stays out: java2mac tells it by what it holds, as it does for
    # the classpath (a game's own lib/runtime/ folder of jars was left out by its name)
    jx=(); while IFS= read -r jr; do [ -n "$jr" ] && jx+=(--exclude "/$jr"); done < <("$PY" -I -B "$K/kit/tools/java2mac.py" --runtimes "${lf%/}" 2>/dev/null)
    rsync -a ${jx[@]+"${jx[@]}"} "${lf%/}/" "$B/data/" || { echo "FAILED: could not copy the program's files"; exit 1; }
    printf '<?xml version="1.0"?><plist version="1.0"><dict/></plist>' > "$A/Info.plist"
    plset "$A/Info.plist" CFBundleExecutable string "$n"; plset "$A/Info.plist" CFBundleIdentifier string "com.nullmoth.daisy.java.$n"; plset "$A/Info.plist" CFBundlePackageType string APPL
    plset "$A/Info.plist" CFBundleIconFile string AppIcon; plset "$A/Info.plist" LSMinimumSystemVersion string 13.0
    /usr/bin/plutil -replace CFBundleName -string "$t" "$A/Info.plist" >/dev/null 2>&1
    cp "$R/daisy.icns" "$A/Resources/AppIcon.icns" 2>/dev/null
    rm -rf "$B/o" "$W"; keep_data; rm -rf "$D"; mkdir -p "$OUT"; mv "$B" "$D"; chmod 755 "$D"; cd "$D" || exit 1
    [ "$n" = "$t" ] || mv "$n.app" "$t.app"
    install_app "$t" "$D"; exit 0
fi
# a Linux program (intake.py says kind "linux", docs/LINUX.md section 8): elf2mac.py lifts it into a native program,
# the libraries the package holds linked in at build time (--root), and the package's files ride in the app
if [ $rc = 0 ] && [ -n "$j" ] && [ "$(get kind)" = linux ]; then
    lf=$(get folder); lexe=$(get exe); lroute=$(get route)
    # x86-64, i386 and 32-bit ARM: one lift for this Mac's processor (elf2mac's build picks the i386 and ARM routes from
    # the file, and stops by name on what it does not carry yet, docs/LINUX.md 8b); arm64, riscv64 and ppc64le: one lift
    # per slice, both when universal (docs/LINUX.md 1, 1b)
    case "$lroute" in
        lift-x86_64|lift-x86_64-dynamic|lift-i386|lift-arm|lift-mipsel) larch=$([ "$PARCH" = universal ] && echo "$HOSTARCH" || echo "$PARCH");;
        lift-arm64|lift-arm64-dynamic|lift-riscv64|lift-riscv64-dynamic|lift-ppc64le|lift-ppc64le-dynamic|lift-mips64el|lift-mips64el-dynamic) larch="$PARCH";;
        *) echo "FAILED: $lexe is a Linux program DAISY cannot convert yet (${lroute:-unknown kind})"; exit 1;;
    esac
    t="${DAISY_TITLE:-$(get title)}"; [ -n "$t" ] || t=$(basename "$lexe"); t=$(printf '%s' "$t" | tr -d '/:')
    n=$(printf '%s' "$t" | tr -cd 'A-Za-z0-9' | cut -c1-24); [ -n "$n" ] || n=program
    case "$t" in ''|.|..|-*|*/*) t="$n";; esac   # the folder below is replaced: it must be a plain child of OUT
    D="$OUT/$t"; B=$(mktemp -d "${DAISY_TMP:-/tmp}/daisy.XXXXXX") || exit 1; trap 'rm -rf "$B"' EXIT
    echo "STAGE Rewriting $(basename "$lexe")"; echo "PROGRESS 15"
    # an installed Flatpak app: its runtime (what the app sees as /usr) is the second library folder
    lkit=$(get kit); set -- ; [ -n "$lkit" ] && set -- --kit "$lkit"
    "$PY" -I -B "$K/kit/tools/elf2mac.py" build "$lf/$lexe" "$B/o" --name "$n" --root "$lf" --arch "$larch" "$@" > "$B/build.log" 2>&1
    [ -x "$B/o/$n" ] || { cp "$B/build.log" "$K/last-build.log" 2>/dev/null; grep -E "PROBLEM|error|not lifted" "$B/build.log" | grep -v "fetched and checked" | head -8; tail -12 "$B/build.log" | grep -v "fetched and checked"; echo "FAILED: the Linux program did not build"; exit 1; }   # the build's own last words: a grep that matches only progress lines hid every real error
    echo "PROGRESS 90"; echo "STAGE Finishing"
    A="$B/$n.app/Contents"; mkdir -p "$A/MacOS" "$A/Resources"; mv "$B/o/$n" "$A/MacOS/$n"
    # the Mac libraries the bridged calls go to (SDL2, MoltenVK for Vulkan), from DAISY's own Frameworks: the Linux
    # layer looks in the app's Frameworks folder (a Mac without Homebrew has neither)
    mkdir -p "$A/Frameworks"; for l in libSDL2-2.0.0.dylib libMoltenVK.dylib; do [ -f "$R/../Frameworks/$l" ] && cp "$R/../Frameworks/$l" "$A/Frameworks/"; done
    # the package's files (a .deb's with the Debian packages it depends on): the layer's path map (docs/LINUX.md 5,
    # lxc_pkg_path) serves an absolute path the Mac lacks from here (/usr/share/games/<pkg>, /usr/share/fonts, /opt/<pkg>)
    rsync -a "${lf%/}/" "$A/Resources/root/" || { echo "FAILED: could not copy the package's files"; exit 1; }
    # the package's other programs that the main one runs (its own bytes name them: a launcher and its game, a tool and
    # its helper) are converted too, each into Contents/MacOS, and Contents/Resources/lxexec.map names them: execve,
    # posix_spawn, system and popen of one of them run its Mac twin (linux/lx_common.c lxc_exec_target). A Linux program
    # of the package that is not in the map is refused by name when run, never run as Linux code. At most 8 (each one
    # is a lift of its own); DAISY_LINUX_SIBLINGS=0 turns this off
    printf '%s\t%s\n' "$lexe" "$n" > "$A/Resources/lxexec.map"   # the main program too (a helper may run it again)
    if [ "${DAISY_LINUX_SIBLINGS:-8}" != 0 ]; then
        "$PY" -I -B -c '
import json, os, sys
j, root, main, cap = json.loads(sys.argv[1]), sys.argv[2], sys.argv[3], int(sys.argv[4])
body = open(os.path.join(root, main), "rb").read()
out = []
for c in j.get("candidates") or []:
    e = c.get("exe") or ""; p = os.path.join(root, e)
    if not e or e == main or not os.path.isfile(p): continue
    with open(p, "rb") as f:
        if f.read(4) != b"\x7fELF": continue
    if os.path.basename(e).encode() not in body: continue
    out.append(e)
print("\n".join(out[:cap]))' "$j" "$lf" "$lexe" "${DAISY_LINUX_SIBLINGS:-8}" > "$B/siblings.txt" 2>/dev/null || : > "$B/siblings.txt"
        k=0
        while IFS= read -r sb; do
            [ -n "$sb" ] || continue
            k=$((k + 1)); sn="lx$k-$(basename "$sb" | tr -cd 'A-Za-z0-9._-' | cut -c1-32)"
            echo "STAGE Rewriting $(basename "$sb") (run by $(basename "$lexe"))"
            if "$PY" -I -B "$K/kit/tools/elf2mac.py" build "$lf/$sb" "$B/sib$k" --name "$sn" --root "$lf" --arch "$larch" > "$B/sib$k.log" 2>&1 && [ -x "$B/sib$k/$sn" ]; then
                mv "$B/sib$k/$sn" "$A/MacOS/$sn"; printf '%s\t%s\n' "$sb" "$sn" >> "$A/Resources/lxexec.map"
            else
                echo "NOTE $(basename "$sb") did not convert; $(basename "$lexe") cannot run it ($(grep -m1 -E 'elf2mac:|error' "$B/sib$k.log"))"
            fi
            rm -rf "$B/sib$k"
        done < "$B/siblings.txt"
    fi
    printf '<?xml version="1.0"?><plist version="1.0"><dict/></plist>' > "$A/Info.plist"
    plset "$A/Info.plist" CFBundleExecutable string "$n"; plset "$A/Info.plist" CFBundleIdentifier string "com.nullmoth.daisy.linux.$n"; plset "$A/Info.plist" CFBundlePackageType string APPL
    plset "$A/Info.plist" CFBundleIconFile string AppIcon; plset "$A/Info.plist" LSMinimumSystemVersion string 14.4; plset "$A/Info.plist" LSAppNapIsDisabled bool true
    /usr/bin/plutil -replace CFBundleName -string "$t" "$A/Info.plist" >/dev/null 2>&1
    cp "$R/daisy.icns" "$A/Resources/AppIcon.icns" 2>/dev/null
    rm -rf "$B/o" "$W"; keep_data; rm -rf "$D"; mkdir -p "$OUT"; mv "$B" "$D"; chmod 755 "$D"; cd "$D" || exit 1
    [ "$n" = "$t" ] || mv "$n.app" "$t.app"
    install_app "$t" "$D"; exit 0
fi
# a plug-in installer: what it unpacked holds VST plug-ins and no program of its own (at most its setup/uninstaller)
if [ -d "$W/game" ]; then
    gexe=$( [ $rc = 0 ] && [ -n "$j" ] && get exe )
    if [ -z "$gexe" ] || printf '%s' "$gexe" | grep -qi 'unins\|setup\|install'; then
        PLUGS=(); winscan "$W/game"; macscan "$W/game"; lxscan "$W/game"; [ ${#PLUGS[@]} -gt 0 ] && plugins_run
    fi
fi
# intake says why it stopped (a lone program in Downloads, a DRM-locked program, nothing to unpack); else the general reason
[ $rc = 0 ] && [ -n "$j" ] || { why=$(tail -1 "$W/intake.err" 2>/dev/null); [ -n "$why" ] || why="could not unpack or find the game's program"; echo "FAILED: $why"; exit 1; }
f=$(get folder); exe=$(get exe); bits=$(get bits); top=$(get top); [ -n "$top" ] || top="$f"
# A dropped folder is the game's whole folder even when its program sits in a sub-folder (files beside that
# sub-folder belong to the game too); an unpacked archive or installer likewise.
whole="$1"; [ -d "$1" ] || whole="$W/game"; whole=$(cd "$whole" 2>/dev/null && pwd -P); ff=$(cd "$f" 2>/dev/null && pwd -P)
case "$ff/" in "$whole"/*) top="$whole";; esac   # every route: 64-bit (--top), .NET (DAISY_NET_SUB), 32-bit (module paths)
[ -n "$exe" ] || { echo "FAILED: no Windows program found"; exit 1; }
# a Steam download: the game's app id beside its program (steam_appid.txt), so the Steam bridge can tell Steam for Mac
# which game this is, as Steam's own SDK has a developer do on Windows
if ls "$f"/[sS]team_api*.dll >/dev/null 2>&1 && [ ! -f "$f/steam_appid.txt" ]; then
    aid=$("$PY" -I -B "$K/kit/tools/steam_appid.py" "$f" "$top" 2>/dev/null)
    [ -n "$aid" ] && printf '%s\n' "$aid" > "$f/steam_appid.txt" 2>/dev/null
fi
[ "$bits" = 64 ] || [ "$bits" = 32 ] || { echo "FAILED: $exe is not a 32-bit or 64-bit Windows program"; exit 1; }
# Programs and libraries packed with UPX (their code is compressed and unpacks itself at start): unpacked with UPX's
# own unpacker in an APFS clone of the game folder (the user's files are never changed), then rewritten from there
packed=$("$PY" -I -B "$K/kit/tools/intake.py" --packed "$top" 2>/dev/null)
if [ -n "$packed" ]; then
    echo "STAGE Unpacking packed programs"
    U="$W/unpacked"; rm -rf "$U"; cp -cR "${top%/}" "$U" 2>/dev/null || cp -R "${top%/}" "$U" || { echo "FAILED: could not copy the game to unpack it"; exit 1; }
    rel="${f#"${top%/}"}"; f="$U$rel"; top="$U"
    printf '%s\n' "$packed" | while IFS= read -r p; do
        upx -d -q "$U/$p" >> "$W/upx.log" 2>&1 || echo "upx: $p was not unpacked" >> "$W/upx.log"
    done
fi
# other packers and copy protection, named (pe2mac/packers.py): a program DAISY cannot unpack without running it, or
# one protected against copying, stops here with the tool's name rather than deep in the rewrite with none
why=$("$PY" -I -B "$K/kit/tools/intake.py" --packer-stop "$f" "$exe" 2>&1)
[ -z "$why" ] || { echo "FAILED: $why"; exit 1; }
echo "PROGRESS 12"

# the app's name is the program's own (intake.py title): its version resource (ProductName, FileDescription), a Unity
# game's <name>_Data/app.info, its file name, then the folders dropped. "Build" (Unity's output folder), bin,
# x64, Release and the like never name an app: Kuppi's Jenga Game became Build.app. A program dropped by itself is
# named by what it is (FileDescription), so two tools from one folder stay two apps.
bare=0; b0=$(basename "$1" | tr 'A-Z' 'a-z'); b1=$(basename "$exe" | tr 'A-Z' 'a-z'); [ -f "$1" ] && [ "$b0" = "$b1" ] && bare=1   # the program itself, not an installer
in=$("$PY" -I -B "$K/kit/tools/intake.py" --title "$f" "$exe" "${1%/}" "$bare" 2>/dev/null)
if [ -z "$in" ]; then   # the reader failed: the program's file name
    in=$(basename "$exe"); in="${in%.*}"
fi
# the name is set in Info.plist with plutil: PlistBuddy parses its command line, and an apostrophe ("Kuppi's Jenga
# Game") was an unclosed quote, so the name was never set
t="${DAISY_TITLE:-$in}"; t=$(printf '%s' "$t" | tr -d '/:'); n=$(printf '%s' "$t" | tr -cd 'A-Za-z0-9' | cut -c1-24); [ -n "$n" ] || n=game
case "$t" in ''|.|..|-*|*/*) t="$n";; esac   # the folder below is replaced: it must be a plain child of OUT
D="$OUT/$t"; B=$(mktemp -d "${DAISY_TMP:-/tmp}/daisy.XXXXXX") || exit 1
# a failed conversion leaves its copy of the game behind; four of them filled a 1 TB disk and the next conversion
# could not even copy its files. On success the folder has been moved into place, so this removes nothing.
trap 'rm -rf "$B"' EXIT
[ -n "$(get managed)" ] || echo "STAGE Rewriting $exe"
# daisy64 prints "@P <stage> <fraction>"; each stage owns a slice of the bar: rewrite 12-50, copy 50-60, compile 60-97
known=$("$PY" -I -B -c 'import json,sys; print(json.load(open(sys.argv[1])).get(sys.argv[2].lower(), ""))' "$K/kit/tools/known.json" "$exe" 2>/dev/null)   # start-up settings a known program needs
[ -n "$known" ] || known=$(get args)   # else the arguments the store's launch entry gives it (GOG playTasks, Epic LaunchCommand)
# libraries in sub-folders (add-ins the program loads by name: "plugins", Qt "platforms"...) are built in too
# (every one: a program with 400 or more silently had none built, and failed when it loaded one)
plug=""; np=$(find "$top" -mindepth 2 -maxdepth 4 -iname '*.dll' 2>/dev/null | head -1 | wc -l); [ "$np" -gt 0 ] && plug="--plugins"
# Direct3D 12 and the Direct3D 11 stages that go through it (tessellation, geometry shaders): requests a run of the
# program recorded are built into converted shaders now, with the shader tools inside DAISY (kit/sc)
sc=(); if [ -d "$D/learn" ] && ls "$D/learn" 2>/dev/null | grep -q '\.req'; then rm -rf "$B/sc"; cp -R "$D/learn" "$B/sc" && sc=(--sc "$B/sc"); fi   # arrays: the folders' paths may hold spaces
export DAISY_DXC="$K/kit/sc/bin/dxc" DAISY_DXLIB="$K/kit/sc/lib/libdxcompiler.dylib" DAISY_DXASM="$K/kit/sc/bin/dxasm" DAISY_DXBC2DXIL="$K/kit/sc/bin/dxbc2dxil" DAISY_CONV12="$K/kit/sc/bin/conv12"
managed=$(get managed); asm=$(get asm)
if [ -n "$managed" ]; then
    # A .NET program: its IL is compiled ahead of time into one Mac program (daisynet.py: NativeAOT, no JIT and no
    # interpreter at run time), linked with DAISY's Windows layer. The compiler kit (Microsoft's NuGet packages) is
    # fetched the first time and checked against pinned SHA-512s. The program's own files (settings, languages,
    # plug-ins) go in the data folder beside the app's other files, as for every DAISY program: that folder is its
    # C:\daisy, where it reads and writes beside its exe, and the signed app is never written to.
    NK="${DAISY_NETKIT:-$K/net}"; M="$B/$n.app/Contents/MacOS"; mkdir -p "$M" "$B/$n.app/Contents/Resources" "$B/data"
    # the whole game folder when the program sits in a sub-folder of it (bin\Game.exe reading ..\Content): the program
    # starts in its own folder below C:\daisy (DAISY_NET_SUB, baked in by daisynet)
    tt=$(cd "$top" 2>/dev/null && pwd -P); sub=""; case "$ff" in "$tt"/*) sub="${ff#"$tt"/}";; esac
    echo "STAGE Copying program files"; rsync -a "${tt:-${f%/}}/" "$B/data/" || { echo "FAILED: could not copy the program files"; exit 1; }
    [ -n "$tt" ] || sub=""
    echo "PROGRESS 20"; echo "STAGE Compiling $asm for the Mac"
    ulimit -n 4096 2>/dev/null   # the compiler reads every assembly of the program and of the framework
    # IL has no processor of its own: the app is built for both (Intel and Apple silicon) unless DAISY_ARCH says one
    DAISY_NET_SUB="$sub" "$PY" -I -B "$K/kit/tools/daisynet.py" --fetch --kit "$NK" --exe "$B/data/${sub:+$sub/}$asm" --out "$M/$n" --arch "${DAISY_ARCH:-universal}" --work "$B/net" > "$B/build.log" 2>&1
    rc=$?; [ "$rc" -gt 128 ] && echo "the compiler was stopped by signal $((rc - 128)) (out of memory, or a crash)" >> "$B/build.log"
    rm -rf "$B/net"
    [ -x "$M/$n" ] && printf '<?xml version="1.0"?><plist version="1.0"><dict><key>CFBundleExecutable</key><string>%s</string><key>CFBundleIdentifier</key><string>daisy.%s</string><key>CFBundleName</key><string>%s</string><key>CFBundlePackageType</key><string>APPL</string><key>LSMinimumSystemVersion</key><string>13.0</string><key>NSHighResolutionCapable</key><false/></dict></plist>' "$(xesc "$n")" "$(xesc "$n")" "$(xesc "$n")" > "$B/$n.app/Contents/Info.plist"
    echo "PROGRESS 97"
elif [ "$bits" = 64 ]; then
# a failed unity_aot.sh: its own last words, then the last lines of the build log it was writing (configure, make,
# the AOT compiler), since the temporary folder holding them goes when this script ends; the logs are also kept in
# DAISY's folder (last-unity-logs) for a closer look
unity_failed() {
    tail -6 "$B/unity.log"
    local L; L=$(ls -t "$B"/unity/logs/*.log 2>/dev/null | head -1)
    [ -n "$L" ] && { echo "--- the last lines of ${L##*/}:"; tail -25 "$L"; }
    rm -rf "$K/last-unity-logs"; cp -R "$B/unity/logs" "$K/last-unity-logs" 2>/dev/null; cp "$B/unity.log" "$K/last-unity-logs/" 2>/dev/null
    echo "FAILED: the Unity game's C# code did not compile"
}
# A Unity Mono game: its IL is compiled ahead of time with Unity's own Mono of the game's version (tools/unity_aot.sh,
# docs/UNITY.md), cached per Unity version. IL2CPP and non-Unity programs go on as native programs. A game on Unity's
# legacy runtime (Unity 5 to 2018, .NET 3.5) runs on the MonoBleedingEdge runtime with its 4.x class library, on both
# Mac arches (unity.py detect, runtime "mbe"; the bridge answers the legacy engine, unity_gen.py LEGACY).
ua=(); IFS=$'\t' read -r uroute uflav utarget urt umg uwhy <<< "$(unity_info "$f")"
# a Unity Mono game no route compiles (unity.py names why) would run its Windows Mono, whose JIT writes code while it
# runs: refused by name instead of failing later
[ "$uroute" = refuse ] && [ "$uflav" != - ] && { echo "FAILED: $uwhy"; exit 1; }
if [ "$uroute" = aot ]; then
    echo "STAGE Compiling the game's C# code (Unity, ahead of time)"
    UC="$HOME/Library/Caches/DAISY/unity"; mkdir -p "$UC"
    bash "$K/kit/tools/unity_aot.sh" "$f" "$UC" "$B/unity" --arch "$A64" > "$B/unity.log" 2>&1 \
        || { unity_failed; exit 1; }
    ua=(--unity-aot "$B/unity")
fi   # any other Unity route (IL2CPP, and the Mono kinds unity.py lists as work) goes on as a native program
MACOSX_DEPLOYMENT_TARGET=${MACOSX_DEPLOYMENT_TARGET:-13.0} DAISY_HOST=local DAISY_OUT="$B" DAISY_SYS="$K/kit/sys" "$PY" -I -B "$K/kit/tools/daisy64.py" "$f" "$exe" "$n" --top "$top" --arch "$A64" ${known:+--args "$known"} $plug ${sc[@]+"${sc[@]}"} ${ua[@]+"${ua[@]}"} 2>&1 \
  | /usr/bin/awk -v lf="$B/build.log" 'BEGIN { lo["rewrite"]=12; hi["rewrite"]=50; lo["data"]=50; hi["data"]=60; lo["compile"]=60; hi["compile"]=97
          name["data"]="Copying game files"; name["compile"]="Building the Mac app" }
       $1 == "@P" { if ($2 != last) { last = $2; if ($2 in name) print "STAGE " name[$2] }
                    print "PROGRESS " int(lo[$2] + (hi[$2] - lo[$2]) * $3); fflush(); next }
       { print > lf; fflush(lf) }'
    rc=${PIPESTATUS[0]}; if [ "$rc" -gt 128 ]; then echo "the converter was stopped by signal $((rc - 128)) (out of memory, or a crash)" >> "$B/build.log"; elif [ "$rc" -ne 0 ]; then echo "the converter stopped with error code $rc" >> "$B/build.log"; fi
else   # 32-bit: the program and its libraries are rewritten and linked with the 32-bit runtime; its folder stays whole beside the app
    # the rewritten modules are kept per program (build.py reuses each one whose file and rewriter are unchanged), so
    # converting the same game again after a DAISY update rewrites only what changed; the 12 newest are kept
    O32="$K/cache/$(printf '%s|%s' "$ff" "$exe" | shasum | cut -c1-16)"; mkdir -p "$O32"; touch "$O32"
    ls -td "$K/cache"/*/ 2>/dev/null | tail -n +13 | while IFS= read -r d; do rm -rf "$d"; done
    # the whole game folder: a program in a sub-folder (System\Game.exe) reads files above it; build.py finds the
    # program by name below it and the runtime starts it in its own folder
    mkdir -p "$B/data"; echo "STAGE Copying game files"; rsync -a "${top%/}/" "$B/data/" || { echo "FAILED: could not copy the program files"; exit 1; }
    # a Clickteam Fusion game's runtime and extensions are packed inside its program: out first, so they are rewritten too
    "$PY" -I -B "$K/kit/tools/clickteam.py" "$B/data/$exe" "$B/data" >> "$B/build.log" 2>&1
    # A 32-bit Unity Mono game: the same fork built as a 32-bit Windows runtime and every assembly compiled ahead of
    # time into a 32-bit Windows DLL (tools/unity_aot.sh, docs/UNITY.md 7), put where the engine and Mono load them and
    # rewritten with the engine. build.py is told their names: Mono makes the images' names while it runs.
    uextra=(); IFS=$'\t' read -r uroute uflav utarget urt umg uwhy <<< "$(unity_info "$f")"
    [ "$uroute" = refuse ] && [ "$uflav" != - ] && { echo "FAILED: $uwhy"; exit 1; }   # as for 64-bit, above
    if [ "$uroute" = aot ] && [ "$utarget" = win32 ]; then
        echo "STAGE Compiling the game's C# code (Unity, ahead of time)"
        UC="$HOME/Library/Caches/DAISY/unity"; mkdir -p "$UC"
        bash "$K/kit/tools/unity_aot.sh" "$f" "$UC" "$B/unity" > "$B/unity.log" 2>&1 \
            || { unity_failed; exit 1; }
        gd="$B/data/$("$PY" -I -c 'import os, sys; print(os.path.relpath(sys.argv[1], sys.argv[2]))' "$f" "$top")"
        # the copy of the game keeps its links (rsync -a), and the runtime's and Managed folder's names are the game's:
        # a link there (mono-2.0-bdwgc.dll -> a file of the user's) would have cp write through it, out of the build
        in_data() { "$PY" -I -c 'import os, sys; b = os.path.realpath(sys.argv[1]); r = os.path.realpath(sys.argv[2]); sys.exit(0 if r.startswith(b + os.sep) else 1)' "$B/data" "$1"; }
        in_data "$gd/$urt" && in_data "$gd/$umg" || { echo "FAILED: the game's Mono runtime or Managed folder is a link out of its folder ($urt, $umg)"; exit 1; }
        if [ "$uflav" = legacy ]; then
            # a legacy engine (Unity 5 to 2018) loads X_Data/Mono/mono.dll: DAISY's shim goes there, the MBE runtime beside
            # it, the 4.x class library over the game's 2.0 framework assemblies, and the 4.x machine.config
            ud="$(dirname "$gd/$urt")"
            cp "$B/unity/runtime/mono.dll" "$gd/$urt" && cp "$B/unity/runtime/mono-2.0-bdwgc.dll" "$ud/mono-2.0-bdwgc.dll" \
                || { echo "FAILED: could not put the compiled Mono runtime in place"; exit 1; }
            for i in "$B/unity/managed/"*.dll; do case "$i" in *.dll.dll) continue;; esac; cp "$i" "$gd/$umg/" || { echo "FAILED: could not put $(basename "$i") in place"; exit 1; }; done
            [ -f "$B/unity/etc/mono/4.5/machine.config" ] && mkdir -p "$ud/etc/mono/4.5" && cp "$B/unity/etc/mono/4.5/machine.config" "$ud/etc/mono/4.5/"
            uextra=("$(basename "$urt")" "mono-2.0-bdwgc.dll")
        else
        cp "$B/unity/runtime/mono-2.0-bdwgc.dll" "$gd/$urt" || { echo "FAILED: could not put the compiled Mono runtime in place"; exit 1; }
        uextra=("$(basename "$urt")")
        fi
        for i in "$B/unity/managed/"*.dll.dll; do
            cp "$i" "$gd/$umg/" || { echo "FAILED: could not put $(basename "$i") beside its assembly"; exit 1; }
            uextra+=("$(basename "$i")")     # one argument each: an assembly's name may hold a space
        done
    fi
    echo "PROGRESS 20"; echo "STAGE Rewriting $exe"
    # a program that reads its own code (learned when it ran) is rewritten keeping every code address original
    grep -qx "\*" "$D/learn/code-read.txt" 2>/dev/null && export DAISY_ORIGINAL_CODE_PTRS=1
    MACOSX_DEPLOYMENT_TARGET=13.0 "$PY" -I -B "$K/kit/tools/build.py" "$B/data" "$O32" "$exe" --auto ${uextra[@]+"${uextra[@]}"} --arch "$ARCH" 2>&1 \
      | /usr/bin/awk -v lf="$B/build.log" '$1 == "@P" { print "PROGRESS " int(($2 == "rewrite" ? 20 : 90) + ($2 == "rewrite" ? 70 : 7) * $3); if ($2 == "compile") print "STAGE Building the Mac app"; fflush(); next }
           { print > lf; fflush(lf) }'
    rc=${PIPESTATUS[0]}; if [ "$rc" -gt 128 ]; then echo "the converter was stopped by signal $((rc - 128)) (out of memory, or a crash)" >> "$B/build.log"; elif [ "$rc" -ne 0 ]; then echo "the converter stopped with error code $rc" >> "$B/build.log"; fi
    x=$(printf '%s' "${exe%.*}" | tr 'A-Z' 'a-z')
    if [ "$rc" = 0 ] && [ -x "$O32/$x" ]; then   # the cache holds the last good build: a failed one must not ship it
        mkdir -p "$B/$n.app/Contents/MacOS"; cp "$O32/$x" "$B/$n.app/Contents/MacOS/$n"
        printf '<?xml version="1.0"?><plist version="1.0"><dict><key>CFBundleExecutable</key><string>%s</string><key>CFBundleIdentifier</key><string>daisy.%s</string><key>CFBundleName</key><string>%s</string><key>CFBundlePackageType</key><string>APPL</string><key>LSMinimumSystemVersion</key><string>13.0</string><key>NSHighResolutionCapable</key><false/></dict></plist>' "$(xesc "$n")" "$(xesc "$n")" "$(xesc "$n")" > "$B/$n.app/Contents/Info.plist"
        mkdir -p "$B/$n.app/Contents/Resources"
    fi
    rm -rf "$B/o32"
fi
cp "$B/build.log" "$K/last-build.log" 2>/dev/null   # kept for a failed conversion
# the reason, not just that it failed: Python stops the rewrite with a plain sentence ("... not a 64-bit x86 program"),
# and ld names its problem without the word "error"
[ -x "$B/$n.app/Contents/MacOS/$n" ] || { { grep -E "error|Undefined|failed|cannot|not a |ld: |Error|refused|stopped by signal|stopped with error" "$B/build.log" || grep -v "^@P" "$B/build.log" | tail -3; } | head -8; echo "FAILED: the build did not make an app"; exit 1; }
# Graphics: the app gets the shader tool (Contents/Helpers) and a learn folder beside it. A Direct3D 9 shader the game
# uses for the first time is recorded there, rewritten to Metal source by the tool and compiled by the system, so no
# Metal compiler is needed and nothing has to be learned ahead of time.
mkdir -p "$B/learn/d3d9" "$B/$n.app/Contents/Helpers"; [ -d "$D/learn" ] && cp -R "$D/learn/." "$B/learn/" 2>/dev/null
clang -arch x86_64 -arch arm64 -O1 -w -DDAISY_BUILDER -o "$B/$n.app/Contents/Helpers/shtool" "$K/kit/tools/shtool.c" "$K/kit/runtime/d3d9_shader.c" "$K/kit/runtime/d3d9_ff.c" 2>>"$B/build.log" \
    || { echo "FAILED: could not build the shader tool"; exit 1; }
# Direct3D 11: the same idea. Its shader rewriter is a Python tool, so a program that uses Direct3D 11 also gets the
# interpreter (the Intel one: the converted program is Intel code) and the tool; "dxshader" runs them.
if [ "$bits" = 64 ] && grep -qail 'd3d11\.dll' "$f"/*.[eE][xX][eE] "$f"/*.[dD][lL][lL] 2>/dev/null; then
    # Python and the tool go in Resources: under Helpers the system signing tool takes the Python folder for nested code
    # and refuses to sign the app
    H11="$B/$n.app/Contents/Helpers"; X11="$B/$n.app/Contents/Resources/dx"; mkdir -p "$H11" "$X11/tools" "$X11/pe2mac"
    cp -R "$R/py/x86_64" "$X11/py" && cp "$K/kit/tools/dxone.py" "$X11/tools/" && cp "$K/kit/pe2mac/dxbc.py" "$X11/pe2mac/" || { echo "FAILED: could not add the Direct3D 11 shader tool"; exit 1; }
    printf '#!/bin/sh\nPATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH\nd="${0%%/*}/../Resources/dx"\nPYTHONDONTWRITEBYTECODE=1 exec "$d/py/bin/python3" -I -B "$d/tools/dxone.py" "$@"\n' > "$H11/dxshader"; chmod 755 "$H11/dxshader"    # a program that compiles HLSL while it runs (D3DCompile; OBS builds every effect this way) gets the vkd3d-shader
    # compiler (LGPL-2.1, from the Wine project, unmodified; its licence goes with it)
    if grep -qail 'd3dcompiler' "$f"/*.[eE][xX][eE] "$f"/*.[dD][lL][lL] 2>/dev/null; then
        cp "$R/bin/hlslc" "$H11/hlslc" && chmod 755 "$H11/hlslc" && cp "$R/bin/hlslc-LICENSE.txt" "$X11/hlslc-LICENSE.txt" \
            || { echo "FAILED: could not add the HLSL compiler"; exit 1; }
    fi
fi
# Direct3D 12: the app carries Apple's shader converter (conv12 and its library), so a shader the program creates for the
# first time is converted then (w64/d3d12.h conv12_now) instead of after a learning run and a second conversion
if [ "$bits" = 64 ] && grep -qail 'd3d12\.dll' "$f"/*.[eE][xX][eE] "$f"/*.[dD][lL][lL] 2>/dev/null; then
    H12="$B/$n.app/Contents/Helpers"; F12="$B/$n.app/Contents/Frameworks"; mkdir -p "$H12" "$F12"
    cp "$K/kit/sc/bin/conv12" "$H12/conv12" && cp "$K/kit/sc/lib/libmetalirconverter.dylib" "$F12/" \
        && install_name_tool -add_rpath @executable_path/../Frameworks "$H12/conv12" 2>/dev/null \
        && codesign -s - -f "$H12/conv12" >/dev/null 2>&1 && codesign -s - -f "$F12/libmetalirconverter.dylib" >/dev/null 2>&1 \
        || { echo "FAILED: could not add the Direct3D 12 shader converter"; exit 1; }
fi
# the program's own icon, from the .exe's resources, read now: an archive's or installer's unpacked copy ($W) is
# removed below, and reading it after that gave every such app DAISY's icon
ep="$f/$exe"; [ -f "$ep" ] || ep=$(find "$f" -iname "$(basename "$exe")" 2>/dev/null | head -1)
mkdir -p "$B/$n.app/Contents/Resources"; "$PY" -I -B "$K/kit/tools/exeicon.py" "$ep" "$B/$n.app/Contents/Resources/AppIcon.icns" 2>>"$B/build-icon.log" || rm -f "$B/$n.app/Contents/Resources/AppIcon.icns"
echo "PROGRESS 99"
echo "STAGE Finishing"
rm -rf "$B"/{src,bin,bin.dSYM,obj,Resources,build.log} "$K/kit/build" "$W"; keep_data; rm -rf "$D"; mkdir -p "$OUT"; mv "$B" "$D"; chmod 755 "$D"
cd "$D" || exit 1
[ "$n" = "$t" ] || mv "$n.app" "$t.app"
/usr/bin/plutil -replace CFBundleName -string "$t" "$t.app/Contents/Info.plist" >/dev/null 2>&1
# App Nap stretched the timers of a program whose window was covered (Audacity sat on its splash screen for
# minutes, each start-up sleep taking seconds): a converted program keeps its timing in the background, as on Windows
/usr/libexec/PlistBuddy -c "Add :LSAppNapIsDisabled bool true" "$t.app/Contents/Info.plist" >/dev/null 2>&1
# a 32-bit program's start-up arguments (a 64-bit one has them built in): the app's environment carries them
[ "$bits" = 32 ] && [ -n "$known" ] && /usr/libexec/PlistBuddy -c "Add :LSEnvironment dict" -c "Add :LSEnvironment:W64_ARGS string $known" "$t.app/Contents/Info.plist" >/dev/null 2>&1
# plain http:// is allowed, as it is on Windows and on the Macs these old apps came from (App Transport Security
# refused TrackMania's master server, http://nations.trackmaniaforever.com, so the game said it was not online)
/usr/libexec/PlistBuddy -c "Add :NSAppTransportSecurity dict" -c "Add :NSAppTransportSecurity:NSAllowsArbitraryLoads bool true" "$t.app/Contents/Info.plist" >/dev/null 2>&1
# the program's own icon (read before the unpacked copy was removed, above); DAISY's only when it has none
[ -s "$t.app/Contents/Resources/AppIcon.icns" ] || cp "$R/daisy.icns" "$t.app/Contents/Resources/AppIcon.icns" 2>/dev/null
[ -f "$t.app/Contents/Resources/AppIcon.icns" ] && /usr/libexec/PlistBuddy -c 'Add :CFBundleIconFile string AppIcon' "$t.app/Contents/Info.plist" >/dev/null 2>&1
strip -S "$t.app/Contents/MacOS/"* 2>/dev/null; install_app "$t" "$D"
