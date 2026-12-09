#!/bin/bash
# preflight.sh <checkout> <work dir> [needs...]: refuse a long run before it starts if the machine is not ready.
# Every cause below cost a whole run on one day: the wrong python (no capstone), no ld.lld, a script run by zsh (lists
# not split), a lost execute bit, a relative work dir lost after cd, a stale result read as new, logs deleted with a
# temp dir, an old DAISY.app, a full disk. Prints one line per check; exits 1 on the first problem, so nothing runs.
# needs: capstone, lld, dotnet, javac, mingw, gui (a console user for window tests), app=<DAISY.app>
set -u
H="${1:?checkout}"; W="${2:?work dir}"; shift 2
bad() { echo "preflight: NO  $*"; exit 1; }
ok()  { echo "preflight: ok  $*"; }
[ -n "${BASH_VERSION:-}" ] || bad "not bash (zsh does not split lists): run with bash"
case "$W" in /*) ;; *) bad "work dir must be absolute: $W";; esac
case "$W" in /tmp/*|/private/tmp/*) bad "work dir under /tmp is wiped on restart: $W";; esac
[ -d "$H/tools" ] && [ -f "$H/app/convert.sh" ] || bad "not a DAISY checkout: $H"
ok "checkout $H ($(cd "$H" && (git rev-parse --short HEAD 2>/dev/null || cat .daisy-head 2>/dev/null || echo 'no git: synced copy')))"
for s in "$H"/tests/*/*.sh "$H"/tests/*/*/*.sh; do [ -f "$s" ] && bash -n "$s" 2>/dev/null || { [ -f "$s" ] && bad "syntax error in $s"; }; done
ok "every test script parses"
# the tools run on the system Python too (build_app.sh, a build Mac without DAISY's own): macOS's is 3.9, which
# refuses a 3.12-only f-string (a nested quote of the same kind, a backslash in an expression)
if [ -x /usr/bin/python3 ]; then
    bad=$(/usr/bin/python3 -c 'import sys
for p in sys.argv[1:]:
    try: compile(open(p).read(), p, "exec")
    except SyntaxError as e: print(f"{p}:{e.lineno}: {e.msg}")' "$H"/tools/*.py "$H"/pe2mac/*.py 2>&1 | head -5)
    [ -z "$bad" ] || bad "tools that the system Python ($(/usr/bin/python3 -V 2>&1)) cannot parse: $bad"
    ok "tools/*.py and pe2mac/*.py parse on $(/usr/bin/python3 -V 2>&1)"
fi
free=$(df -g "$(dirname "$W")" 2>/dev/null | awk 'NR==2{print $4}'); [ -n "$free" ] && [ "$free" -ge 8 ] || bad "under 8 GB free where $W lives (${free:-?} GB)"
ok "${free} GB free"
mkdir -p "$W/logs" || bad "cannot create $W"
# a result from an earlier run must never be read as this run's: the work dir starts empty of results
found=$(find "$W" -maxdepth 3 \( -name 'run.out' -o -name 'run.err' -o -name 'run.diff' -o -name '*.verdict' \) 2>/dev/null | head -1)
[ -z "$found" ] || bad "old results in $W ($found): give a fresh work dir or remove them first"
ok "work dir $W is fresh, logs go to $W/logs (kept)"
PY="${DAISY_PY:-python3}"
for n in "$@"; do case "$n" in
  capstone) "$PY" -c 'import capstone' 2>/dev/null || bad "capstone missing for $PY (set DAISY_PY)"; ok "capstone in $("$PY" -c 'import sys;print(sys.executable)')";;
  lld) L="${DAISY_LLVM:+$DAISY_LLVM/bin/ld.lld}"; [ -n "$L" ] && [ -x "$L" ] || L=$(command -v ld.lld) || true
       [ -n "$L" ] && "$L" --version >/dev/null 2>&1 || bad "ld.lld not found (set DAISY_LLVM)"; ok "ld.lld $L";;
  dotnet) command -v dotnet >/dev/null || [ -x "$HOME/.dotnet/dotnet" ] || bad "dotnet missing"; ok "dotnet";;
  javac) command -v javac >/dev/null || find "$HOME/Library/Caches/DAISY/java" -maxdepth 6 -path '*/bin/javac' -type f 2>/dev/null | grep -q . || bad "no javac"; ok "javac";;
  mingw) [ -x "${DAISY_MINGW_BIN:-/nonexistent}/i686-w64-mingw32-gcc" ] || command -v i686-w64-mingw32-gcc >/dev/null || bad "no i686 mingw (set DAISY_MINGW_BIN)"; ok "mingw";;
  gui) [ "$(stat -f %Su /dev/console)" = "$(id -un)" ] || bad "no console session for $(id -un): window tests would be skipped"; ok "console user $(id -un)";;
  audio) /usr/bin/afplay -v 0 -t 0.2 /System/Library/Sounds/Tink.aiff & ap=$!; ai=0; while kill -0 $ap 2>/dev/null && [ $ai -lt 10 ]; do sleep 1; ai=$((ai + 1)); done
         # Apple's own player waiting forever means this Mac's audio service is stuck: every program opening audio would hang
         if kill -0 $ap 2>/dev/null; then kill $ap 2>/dev/null; bad "audio hangs here (afplay did not finish in 10 s): restart coreaudiod"; else ok "audio"; fi;;
  app=*) A="${n#app=}"; [ -x "$A/Contents/Resources/convert.sh" ] || [ -f "$A/Contents/Resources/convert.sh" ] || bad "no DAISY.app at $A"
         cmp -s "$A/Contents/Resources/convert.sh" "$H/app/convert.sh" || bad "DAISY.app at $A is older than the checkout (convert.sh differs): rebuild it"
         ok "DAISY.app matches the checkout";;
  *) bad "unknown need: $n";;
esac; done
echo "preflight: READY"
