#!/bin/sh
# build.sh [out dir]: the Swing test jar compiled with a JDK, converted by java2mac.py (Liberica NIK Full, fetched once
# with --fetch), and run once. Wants a JDK 21 (javac, jar) on PATH or JAVA_HOME, and a Mac with room to build
# (native-image takes several GB of memory). Prints the program's SWING line; exit 0 = window shown, button pressed,
# red square drawn.
set -e
H=$(cd "$(dirname "$0")/../.." && pwd); O="${1:-$H/.scratch/java-swing}"
# a javac that works: JAVA_HOME's, one on PATH that answers -version (macOS has a /usr/bin/javac stub that only says
# no Java is installed), else the one in the kit java2mac fetched; said, so a run shows which
if [ -n "${JAVA_HOME:-}" ] && [ -x "$JAVA_HOME/bin/javac" ]; then J="$JAVA_HOME/bin/"
elif command -v javac >/dev/null 2>&1 && javac -version >/dev/null 2>&1; then J=""
else k=$(find "$HOME/Library/Caches/DAISY/java" -maxdepth 6 -path '*/bin/javac' -type f 2>/dev/null | head -1); [ -n "$k" ] || { echo "build.sh: FAIL no javac (JAVA_HOME, PATH, or the kit java2mac fetches)"; exit 1; }; J="${k%javac}"; fi
echo "build.sh: javac ${J:-from PATH}"
rm -rf "$O"; mkdir -p "$O/src" "$O/cls" "$O/prog"
cp "$H/tests/java/Hello.java" "$O/src/"
"${J}javac" -d "$O/cls" "$O/src/Hello.java"
printf 'Main-Class: Hello\n' > "$O/manifest.txt"
"${J}jar" cfm "$O/prog/hello.jar" "$O/manifest.txt" -C "$O/cls" .
python3 -I -B "$H/tools/java2mac.py" "$O/prog" "$O/prog/hello.jar" "$O/out" --name hello --fetch
ls -l "$O/out"
# The program needs the window server. From a shell that has none (ssh) while someone is logged in at the console, it
# runs as a one-shot job in that user's GUI session (launchd gui/<uid>), its output to files here, its exit code read
# from launchd; the job is removed after. Otherwise it runs here. Either way bounded: its own watchdog ends it at 30 s,
# this stops it at 60 s if even that never fires. BUILD_SH_GUI=0 always runs it here.
uid=$(id -u); label="com.nullmoth.daisy.swingtest.$$"
if [ "${BUILD_SH_GUI:-1}" = 1 ] && [ -n "$SSH_CONNECTION$SSH_TTY" ] && launchctl print "gui/$uid" >/dev/null 2>&1; then
    plist="$O/$label.plist"
    cat > "$plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$label</string>
<key>ProgramArguments</key><array><string>$O/out/hello</string></array>
<key>WorkingDirectory</key><string>$O/out</string>
<key>StandardOutPath</key><string>$O/run.out</string>
<key>StandardErrorPath</key><string>$O/run.err</string>
<key>RunAtLoad</key><true/>
</dict></plist>
PLIST
    rm -f "$O/run.out" "$O/run.err"
    launchctl bootstrap "gui/$uid" "$plist"
    echo "build.sh: running in the GUI session (gui/$uid, $label)"
    k=0; rc=""
    while [ $k -lt 60 ]; do
        sleep 1; k=$((k + 1))
        st=$(launchctl print "gui/$uid/$label" 2>/dev/null) || break
        case "$st" in *"state = running"*) continue;; esac
        rc=$(printf '%s\n' "$st" | awk -F'= ' '/last exit code/ {print $2; exit}')
        [ -n "$rc" ] && break
    done
    if [ -z "$rc" ]; then echo "build.sh: no exit after 60 s (hung): stopped"; launchctl kill KILL "gui/$uid/$label" 2>/dev/null; rc=124; fi
    launchctl bootout "gui/$uid/$label" 2>/dev/null || true; rm -f "$plist"
    cat "$O/run.out" "$O/run.err" 2>/dev/null
    case "$rc" in ''|*[!0-9]*) echo "build.sh: launchd gave no exit code ($rc)"; rc=125;; esac
else
    "$O/out/hello" & p=$!
    # the watchdog's sleep is its own child, ended with the watchdog by its TERM trap, and the watchdog holds none of this
    # script's output: killing a "( sleep N; ... ) &" subshell left its sleep running with the script's stdout open, and
    # a caller reading through a pipe (| tail) waited the whole N seconds (a Transmission run hung 4 h that way)
    rm -f "$O/hung"
    ( trap 'kill "$s" 2>/dev/null; exit 0' TERM; sleep 60 & s=$!; wait "$s"
      kill "$p" 2>/dev/null && : > "$O/hung" ) </dev/null >/dev/null 2>&1 & w=$!
    rc=0; wait "$p" || rc=$?; kill "$w" 2>/dev/null || true
    [ -f "$O/hung" ] && echo "build.sh: killed after 60 s (hung)"
fi
echo "build.sh: hello exited $rc"; exit "$rc"
