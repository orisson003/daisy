#!/bin/bash
# tests/regress13/selftest.sh <run.sh>: run.sh on a made-up DAISY.app (a stub convert.sh) and corpus, and its verdicts
# checked. Nothing of the real Mac is touched: the stub writes only under the work folder, plug-ins and auval are not
# part of it. Run with /bin/bash (macOS's 3.2), as the build Macs do. Light: about a minute, a few small files.
#   a program with an evidence line                 PASS
#   a program that runs and says nothing            UNKNOWN (no positive evidence; it was a PASS before)
#   a conversion that hangs, with a child           FAIL (killed), its child stopped too
#   a conversion that leaves a child running        PASS, the child stopped (it used to outlive the run)
#   a program that dies by a signal (TERM)          FAIL
#   a program that runs until stopped, with a child UNKNOWN, both stopped
#   the EICAR control                               STOP-BY-NAME, and no EICAR file left anywhere under the work folder,
#                                                   though --keep is given and the stub copied it into the sandbox
#   the exit status                                 1 (something failed)
#   a run interrupted by TERM                       exit 130, the conversion it was running and its child stopped
# the self-test writes a few small files: the free-space guard for real conversions (30 GB) must not turn its
# verdicts into UNKNOWN on a Mac with less free than that (an Apple-silicon Mac at 28 GB did)
export REGRESS_MIN_FREE_GB="${REGRESS_SELFTEST_MIN_FREE_GB:-1}"
RUN="${1:?run.sh}"
H=$(cd "$(dirname "$RUN")/../.." && pwd); mkdir -p "$H/.scratch"
T=$(mktemp -d "$H/.scratch/regress13-selftest.XXXXXX") || exit 3   # not /tmp: run.sh refuses a work folder there
fails=0
arm() { if [ "$2" = 0 ]; then echo "ok    $1"; else echo "FAIL  $1   [$3]"; fails=$((fails + 1)); fi; }
alive() { ps -axo command= | grep -cE '^/bin/sleep 99(1[1-5])$'; }
sweep() { local p; for p in $(ps -axo pid=,command= | awk '$2 == "/bin/sleep" && $3 ~ /^99(1[1-5])$/ {print $1}'); do kill -KILL "$p" 2>/dev/null; done; }
trap 'sweep; rm -rf "$T"' EXIT

HOSTARCH=x86_64; [ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ] && HOSTARCH=arm64
APP="$T/DAISY.app"; R="$APP/Contents/Resources"
mkdir -p "$R/py/$HOSTARCH/bin" "$R/kit/tools"
ln -s /usr/bin/python3 "$R/py/$HOSTARCH/bin/python3"
cat > "$R/convert.sh" <<'EOF'
#!/bin/bash
in="$1"; n=$(basename "$in")
if [ -e "$in/regress-eicar.dll" ]; then
    mkdir -p "$DAISY_TMP/copy" && cp -R "$in" "$DAISY_TMP/copy/"      # as an unpacking step would
    echo "FAILED: $n holds known malware (the EICAR test file)"; exit 1
fi
case "$n" in
    hang) (exec /bin/sleep 9911 &); exec /bin/sleep 9912;;
    orphan) (exec /bin/sleep 9913 &);;
esac
app="$DAISY_APPS/$n.app"; mkdir -p "$app/Contents/MacOS"
printf '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict><key>CFBundleExecutable</key><string>%s</string></dict></plist>\n' "$n" > "$app/Contents/Info.plist"
case "$n" in
    good|orphan) printf '#!/bin/sh\necho "hello from %s"\nexit 0\n' "$n";;
    quiet) printf '#!/bin/sh\nexit 0\n';;
    crash) printf '#!/bin/sh\nkill -TERM $$\n';;   # a signal, but no crash report on the real Mac
    gui) printf '#!/bin/sh\n(exec /bin/sleep 9914 &)\nexec /bin/sleep 9915\n';;
esac > "$app/Contents/MacOS/$n"
chmod +x "$app/Contents/MacOS/$n"
echo "DONE $app"
EOF
C="$T/corpus/linux"; mkdir -p "$C"
for n in good quiet hang orphan crash gui; do mkdir -p "$C/$n"; echo "data" > "$C/$n/file.txt"; done
printf 'evidence ^hello from good\n' > "$C/good.regress"
printf 'evidence ^hello from orphan\n' > "$C/orphan.regress"
printf 'convert-timeout 3\n' > "$C/hang.regress"
printf 'timeout 2\n' > "$C/gui.regress"

W="$T/work"
/bin/bash "$RUN" --dry-run --work "$W" "$T/corpus" "$APP" > "$T/plan.txt" 2>&1; rc=$?
arm 'the dry run plans every input and the EICAR control, and says which have no positive check' \
    $([ $rc = 0 ] && grep -q 'must STOP.*EICAR' "$T/plan.txt" && grep -q 'quiet.*no positive check' "$T/plan.txt" && ! grep -q 'good.*no positive check' "$T/plan.txt"; echo $?) "rc $rc: $(tail -3 "$T/plan.txt")"
/bin/bash "$RUN" --no-suites --keep --work "$W" --run-timeout 5 "$T/corpus" "$APP" > "$T/out.txt" 2>&1; rc=$?
st() { awk -F'\t' -v n="linux/$1" '$2 == n {print $1}' "$W/results.tsv"; }
arm 'a program with a matching evidence line is a PASS' $([ "$(st good)" = PASS ]; echo $?) "$(st good)"
arm 'a program that runs and says nothing is UNKNOWN (no positive evidence), not a PASS' $([ "$(st quiet)" = UNKNOWN ]; echo $?) "$(st quiet)"
arm 'a conversion that does not finish is a FAIL (killed)' $([ "$(st hang)" = FAIL ] && grep -q 'linux/hang.*killed' "$W/results.tsv"; echo $?) "$(st hang)"
arm 'a conversion that left a child running still passes on its evidence; the child is stopped and named in its log' \
    $([ "$(st orphan)" = PASS ] && grep -q 'left running were stopped' "$W/items/linux_orphan/convert.log"; echo $?) "$(st orphan)"
arm 'a program that dies by a signal is a FAIL' $([ "$(st crash)" = FAIL ] && grep -q 'linux/crash.*signal' "$W/results.tsv"; echo $?) "$(st crash)"
arm 'a program that runs until stopped, with nothing to show, is UNKNOWN' $([ "$(st gui)" = UNKNOWN ]; echo $?) "$(st gui)"
arm 'the EICAR control stops by name' $([ "$(st '(EICAR control)')" = STOP-BY-NAME ]; echo $?) "$(st '(EICAR control)')"
n=$(find "$W" -name regress-eicar.dll | wc -l | tr -d ' ')
arm 'no EICAR file is left under the work folder (with --keep, and after the stub copied it into the sandbox)' $([ "$n" = 0 ]; echo $?) "$n left"
arm 'no process the conversions or programs started is left running (hang, orphan, gui and their children)' $([ "$(alive)" = 0 ]; echo $?) "$(alive) alive"
arm 'the exit status is 1 (something failed)' $([ $rc = 1 ]; echo $?) "rc $rc"
# an interrupted run: TERM while a conversion (and its child) runs
C2="$T/corpus2/linux"; mkdir -p "$C2/hang"; echo data > "$C2/hang/file.txt"; printf 'convert-timeout 120\n' > "$C2/hang.regress"
/bin/bash "$RUN" --no-suites --work "$T/work2" "$T/corpus2" "$APP" > "$T/out2.txt" 2>&1 & rp=$!
k=0; while [ $k -lt 30 ] && [ "$(alive)" -lt 2 ]; do sleep 1; k=$((k + 1)); done
up=$(alive); kill -TERM "$rp"; wait "$rp"; rc2=$?; sleep 1
arm 'an interrupted run (TERM) stops the conversion it was running and its child, and exits 130' \
    $([ "$up" -ge 2 ] && [ "$(alive)" = 0 ] && [ $rc2 = 130 ]; echo $?) "running before: $up, after: $(alive), rc $rc2"
echo "regress13 selftest: $([ $fails = 0 ] && echo 'all passed' || echo "FAILED $fails")"
[ $fails = 0 ]
