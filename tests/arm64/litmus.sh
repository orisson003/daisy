#!/bin/bash
# Memory order litmus tests (litmus.c) through the arm64 lifter under each DAISY_A64_ORDER policy, and through the
# x86-64 path under Rosetta (TSO in hardware: the reference). Run on an Apple silicon Mac.
#   litmus.sh <dir with litmus32.exe and litmus64.exe (build.sh <out>/litmus)> [work dir]
# RUNS=n runs each build n times (default 3); LIMIT=s is each run's time limit (default 120).
# Expected:
#   x86_64 (Rosetta), arm64 tso      every forbidden count 0 (litmus: PASS), MPSTACK 0
#   arm64 nostack                    litmus: PASS; MPSTACK may be nonzero (the policy's documented gap)
#   arm64 none                       the negative control: MP, MP16 or LOCK should fail; if all pass, the harness did
#                                    not show that it can see a reordering here, and the passes above prove less
#   every build                      SB witness nonzero (the threads overlap); 0 makes that build's result UNKNOWN
# Each policy is built in a folder of its own: the 32-bit build keeps a lifted object that is newer than its sources
# and does not record the policy it was lifted with.
set -u
cd "$(dirname "$0")"; T=$(pwd); R=$(cd ../.. && pwd)
EXES=${1:?usage: litmus.sh <litmus exe dir> [work dir]}; W=${2:-$T/work-litmus}; mkdir -p "$W"
PY=${PYTHON:-python3}; RUNS=${RUNS:-3}; LIMIT=${LIMIT:-120}
export DAISY_SYS=${DAISY_SYS:-$W/sys64} DAISY_DATA=${DAISY_DATA:-$W/data64}; mkdir -p "$DAISY_SYS" "$DAISY_DATA"
bad=0
verdict() {   # verdict <label> <policy> <output file> <exit code>
    local label=$1 pol=$2 f=$3 rc=$4 sb pass stack
    sb=$(awk '/^witness SB/ {print $3}' "$f"); stack=$(awk '/^info +MPSTACK/ {print $3}' "$f")
    pass=$(grep -c '^litmus: PASS' "$f")
    if [ -z "$sb" ]; then echo "FAIL    $label: no result (exit $rc)"; tail -3 "$f"; bad=1; return; fi
    [ "$sb" = 0 ] && { echo "UNKNOWN $label: the SB witness is 0, the threads never overlapped"; bad=1; return; }
    case $pol in
    tso|x86)  if [ "$pass" = 1 ] && [ "$stack" = 0 ]; then echo "ok      $label: nothing forbidden (SB witness $sb)"
              else echo "FAIL    $label"; grep -E '^FAIL|MPSTACK' "$f"; bad=1; fi;;
    nostack)  if [ "$pass" = 1 ]; then echo "ok      $label: nothing forbidden outside the stack (MPSTACK $stack, SB witness $sb)"
              else echo "FAIL    $label"; grep '^FAIL' "$f"; bad=1; fi;;
    none)     if [ "$pass" = 1 ]; then echo "note    $label: the negative control saw no reordering (MPSTACK $stack, SB witness $sb)"
              else echo "ok      $label: the negative control fires: $(grep '^FAIL' "$f" | awk '{print $2 "=" $3}' | tr '\n' ' ')"; fi;;
    esac
}
run() {   # run <label> <policy> <dir> <binary>
    local k rc
    for k in $(seq 1 "$RUNS"); do
        (cd "$3" && perl -e "alarm $LIMIT; exec @ARGV" "./$4" > "out$k.txt" 2> "err$k.txt"); rc=$?
        verdict "$1 run $k" "$2" "$3/out$k.txt" $rc
    done
}
for pol in x86 tso nostack none; do
    a=arm64; [ $pol = x86 ] && a=x86_64
    # 32-bit: tools/build.py
    o="$W/l32_$pol"; g="$W/g32"; rm -rf "$o"; mkdir -p "$o/data" "$g"; cp "$EXES/litmus32.exe" "$g/"; cp "$EXES/litmus32.exe" "$o/data/"
    if DAISY_A64_ORDER=${pol/x86/tso} $PY -I "$R/tools/build.py" "$g" "$o" litmus32.exe --arch $a > "$o.log" 2>&1; then
        run "litmus32 $a $pol" $pol "$o" litmus32
    else echo "FAIL    litmus32 $a $pol: the build failed ($o.log)"; bad=1; fi
    # 64-bit: tools/daisy64.py
    o="$W/l64_$pol"; g="$W/g64"; rm -rf "$o"; mkdir -p "$g"; cp "$EXES/litmus64.exe" "$g/"
    if DAISY_OUT="$o" DAISY_A64_ORDER=${pol/x86/tso} $PY -I "$R/tools/daisy64.py" "$g" litmus64.exe litmus64 --arch $a > "$o.log" 2>&1; then
        run "litmus64 $a $pol" $pol "$o" bin
    else echo "FAIL    litmus64 $a $pol: the build failed ($o.log)"; bad=1; fi
done
[ $bad = 0 ] && echo "PASS litmus" || echo "FAIL litmus"
exit $bad
