#!/bin/bash
# tests/m32smoke/run.sh: a quick smoke of the 32-bit Windows route (tools/build.py and runtime/), for a build Mac,
# before the full regression (tests/regress13/run.sh). Every 32-bit test program in the repository is built from its
# source here, converted by tools/build.py for each Mac slice this host can run, run with a time limit, and its output
# checked. With --base <rev>, the same programs are also converted by that revision's tools (a git worktree), so a
# failure is told apart as REGRESSION (the base passed) or PRE-EXISTING (the base failed too).
#
#   run.sh [--dry-run] [--exes-only] [--base <rev>] [--windowed] [work dir]
#     --dry-run    print the plan (programs, slices, commands, checks) and do nothing
#     --exes-only  build the Windows .exe files only (seconds; no conversion, no run)
#     --base REV   also convert with REV's tools (e.g. the commit before the runtime change) and compare
#     --windowed   also the windowed program (win32): a Mac with a display, it opens a window and uses the GPU
#   env: LIMIT (seconds per run, default 30), PYTHON (default python3), LLVM_WIN (clang/llvm-dlltool for Windows
#        targets, default /opt/homebrew/opt/llvm/bin), LLD_LINK (default lld-link)
#
# The programs, and what each exercises:
#   con32_sse  tests/arm64/con32.c with SSE2 floating point: integer and floating point kernels, strings, malloc,
#              sprintf, qsort calling back into the program (a callback from a native). Checked: the same text on both
#              slices, and equal to a native build of the same source (the third, independent answer)
#   con32_x87  the same source with x87 only (-mno-sse): the x87 stack and its control word. Same checks
#   thr32      tests/m32smoke/thr32.c, with a stub mono-2.0-bdwgc.dll beside it (that name turns on the runtime's real
#              thread stop for a collector): CreateThread and its start callback; SuspendThread / GetThreadContext /
#              ResumeThread against a thread in a tight loop (arm64: a safepoint at the back-edge) and against one
#              crossing in and out of natives (the pe2_dispatch guest flag, the stop handshake, 200 cycles);
#              SuspendThread on an ended thread (ERROR_ACCESS_DENIED); qsort's callback; SEH: RaiseException caught by
#              a vectored handler and by a frame handler on the fs:[0] chain. Checked: every line "ok", "thr32: 0 failed",
#              exit 0, on each slice
#   mmx32      tests/m32smoke/mmx32.c: MMX (paddb, paddsb, punpcklbw, pmaddwd, emms) against values worked by hand.
#              Checked: every line "ok", exit 0, on each slice (arm64: the shared 32-bit lifter's MMX, whose every form
#              tests/arm64/mmxdiff.py also checks against the processor)
#   win32      tests/arm64/win.c, only with --windowed: a window and its procedure (callbacks from the window layer),
#              GDI into a memory bitmap read back, Direct3D 9 (clear, a triangle, the render target read back).
#              Checked: the same text on both slices
# Not covered here: DirectSound (its test, tests/dsound, is a 64-bit program), Direct3D 9 headless.
#
# Slices: x86_64 always (natively on an Intel Mac, under Rosetta on Apple silicon); arm64 on Apple silicon only.
# Exit: 0 all passed (GAP lines allowed), 1 anything failed, 3 bad arguments or no toolchain.
set -u
HERE=$(pwd); cd "$(dirname "$0")"; T=$(pwd); R=$(cd ../.. && pwd)
DRY=0; EXONLY=0; BASE=""; WINDOWED=0; W=""
while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run) DRY=1;; --exes-only) EXONLY=1;; --windowed) WINDOWED=1;;
        --base) BASE=${2:?--base needs a revision}; shift;;
        -*) echo "run.sh: unknown option $1"; exit 3;;
        *) W=$1;;
    esac; shift
done
case "$W" in "") W=$T/work;; /*) ;; *) W=$HERE/$W;; esac   # a relative work dir is the caller's, not this folder's
PY=${PYTHON:-python3}; LIMIT=${LIMIT:-30}
LW=${LLVM_WIN:-/opt/homebrew/opt/llvm/bin}; LL=${LLD_LINK:-lld-link}
CC32=("$LW/clang" -target i686-pc-windows-msvc -O2 -fno-stack-protector -fno-builtin)

# the slices this host can run
SLICES="x86_64"
if [ "$(uname -m)" = arm64 ]; then
    if arch -x86_64 /usr/bin/true 2>/dev/null; then SLICES="x86_64 arm64"; else SLICES="arm64"; fi
fi
PROGS="con32_sse con32_x87 thr32 mmx32"; [ $WINDOWED = 1 ] && PROGS="$PROGS win32"
dlls_of() { case "$1" in thr32) echo "mono-2.0-bdwgc.dll";; esac; }

if [ $DRY = 1 ]; then
    echo "plan (work dir $W):"
    echo "  build:   con32_sse.exe, con32_x87.exe$( [ $WINDOWED = 1 ] && echo ', win32.exe') from tests/arm64 (clang i686-pc-windows-msvc + $LL)"
    echo "           thr32.exe + mono-2.0-bdwgc.dll (stub) and mmx32.exe from tests/m32smoke"
    echo "           the native oracle: clang tests/arm64/con32.c -> $W/oracle.txt"
    for p in $PROGS; do
        for a in $SLICES; do
            echo "  convert: $PY -I $R/tools/build.py $W/g/$p $W/$a/$p $p.exe $(dlls_of $p) --arch $a"
            echo "  run:     $W/$a/$p/$p   (limit ${LIMIT}s, output to out.txt / err.txt)"
            [ -n "$BASE" ] && echo "  base:    the same with $W/base (git worktree at $BASE) -> $W/base_$a/$p"
        done
        case $p in
            con32_*) echo "  check:   $p: the same text on every slice, equal to the native oracle";;
            thr32) echo "  check:   thr32: every line ok, 'thr32: 0 failed', exit 0, on every slice";;
            mmx32) echo "  check:   mmx32: every line ok, 'mmx32: 0 failed', exit 0, on every slice";;
            win32) echo "  check:   win32: exit 0 and the same text on every slice";;
        esac
    done
    echo "  slices:  $SLICES"
    exit 0
fi

for t in "$LW/clang" "$LW/llvm-dlltool"; do [ -x "$t" ] || { echo "run.sh: $t is not here (LLVM_WIN)"; exit 3; }; done
command -v "$LL" >/dev/null || { echo "run.sh: $LL is not here (LLD_LINK)"; exit 3; }
mkdir -p "$W/exe"; E=$W/exe; fail=0

# ---------------------------------------------------------------- the Windows programs
imp() {   # imp <dll> <name[@argbytes]>... : a 32-bit import library
    local d=$1; shift; local f="$E/${d%.dll}.def"; { printf 'LIBRARY %s\nEXPORTS\n' "$d"; printf '%s\n' "$@"; } > "$f"
    "$LW/llvm-dlltool" -m i386 -k -d "$f" -l "${f%.def}.lib"
}
build_exes() {
    imp msvcrt.dll printf sprintf qsort malloc free strlen strcmp memset memcpy || return 1
    imp kernel32.dll ExitProcess@4 GetTickCount@0 CreateThread@24 SuspendThread@4 ResumeThread@4 GetThreadContext@8 GetLastError@0 \
        Sleep@4 WaitForSingleObject@8 CloseHandle@4 RaiseException@16 AddVectoredExceptionHandler@8 GetModuleHandleA@4 || return 1
    for v in sse x87; do
        local f=""; [ $v = x87 ] && f="-mno-sse -mno-sse2"
        "${CC32[@]}" $f -c "$R/tests/arm64/con32.c" -o "$E/con32_$v.obj" || return 1
        "$LL" /nodefaultlib /subsystem:console /entry:mainCRTStartup /fixed:no /out:"$E/con32_$v.exe" "$E/con32_$v.obj" "$E/msvcrt.lib" "$E/kernel32.lib" || return 1
    done
    "${CC32[@]}" -c "$T/stub_mono.c" -o "$E/stub_mono.obj" || return 1
    "$LL" /dll /noentry /nodefaultlib /out:"$E/mono-2.0-bdwgc.dll" /implib:"$E/mono-2.0-bdwgc.lib" "$E/stub_mono.obj" || return 1
    "${CC32[@]}" -c "$T/thr32.c" -o "$E/thr32.obj" || return 1
    "$LL" /nodefaultlib /subsystem:console /entry:mainCRTStartup /fixed:no /out:"$E/thr32.exe" "$E/thr32.obj" "$E/msvcrt.lib" "$E/kernel32.lib" "$E/mono-2.0-bdwgc.lib" || return 1
    "${CC32[@]}" -mmmx -c "$T/mmx32.c" -o "$E/mmx32.obj" || return 1
    "$LL" /nodefaultlib /subsystem:console /entry:mainCRTStartup /fixed:no /out:"$E/mmx32.exe" "$E/mmx32.obj" "$E/msvcrt.lib" "$E/kernel32.lib" || return 1
    if [ $WINDOWED = 1 ]; then
        imp user32.dll RegisterClassA@4 CreateWindowExA@48 ShowWindow@8 UpdateWindow@4 DefWindowProcA@16 PeekMessageA@20 \
            TranslateMessage@4 DispatchMessageA@4 DestroyWindow@4 PostQuitMessage@4 BeginPaint@8 EndPaint@8 FillRect@12 GetClientRect@8 || return 1
        imp gdi32.dll CreateCompatibleDC@4 CreateDIBSection@24 SelectObject@8 CreateSolidBrush@4 CreatePen@12 DeleteObject@4 DeleteDC@4 \
            Rectangle@20 MoveToEx@16 LineTo@12 SetPixel@16 GetPixel@12 GdiFlush@0 BitBlt@36 StretchBlt@44 || return 1
        imp d3d9.dll Direct3DCreate9@4 || return 1
        "${CC32[@]}" -c "$R/tests/arm64/win.c" -o "$E/win32.obj" || return 1
        "$LL" /nodefaultlib /subsystem:windows /entry:mainCRTStartup /out:"$E/win32.exe" "$E/win32.obj" "$E/msvcrt.lib" \
            "$E/user32.lib" "$E/gdi32.lib" "$E/d3d9.lib" "$E/kernel32.lib" || return 1
    fi
}
blog=$(build_exes 2>&1) || { echo "FAIL the Windows test programs did not build:"; echo "$blog" | tail -15; exit 1; }
for p in $PROGS; do [ -f "$E/$p.exe" ] || { echo "FAIL $p.exe was not built"; exit 1; }; done
echo "built $(echo $PROGS | wc -w | tr -d ' ') programs in $E"
[ $EXONLY = 1 ] && exit 0

clang -O1 -w -o "$W/oracle" "$R/tests/arm64/con32.c" && "$W/oracle" > "$W/oracle.txt" || { echo "FAIL the native oracle did not build or run"; exit 1; }

# ---------------------------------------------------------------- convert, run, check
if [ -n "$BASE" ]; then
    rm -rf "$W/base"; git -C "$R" worktree prune
    out=$(git -C "$R" worktree add --detach "$W/base" "$BASE" 2>&1); rc=$?
    [ $rc = 0 ] || { echo "run.sh: could not check out $BASE: $out"; exit 3; }
fi
runp() {   # runp <dir> <binary>: its exit status; a run past LIMIT is killed (perl alarm) and counts as a failure
    (cd "$1" && perl -e "alarm $LIMIT; exec @ARGV" "./$2" > out.txt 2> err.txt); echo $?
}
# verdict <program> <slice> <dir> <rc>: PASS, FAIL: why, or GAP: why
verdict() {
    local p=$1 a=$2 d=$3 rc=$4
    case $p in
        thr32|mmx32)
            if [ "$rc" = 0 ] && ! grep -qv '^ok ' <(grep -v "^$p: " "$d/out.txt") && grep -qx "$p: 0 failed" "$d/out.txt"; then echo PASS
            else echo "FAIL: exit $rc; $(grep -m3 -v '^ok ' "$d/out.txt" | tr '\n' ' ')$(tail -2 "$d/err.txt" | tr '\n' ' ')"; fi;;
        con32_*)
            if [ "$rc" != 0 ]; then echo "FAIL: exit $rc; $(tail -2 "$d/err.txt" | tr '\n' ' ')"
            elif ! diff -q "$W/oracle.txt" "$d/out.txt" > /dev/null; then echo "FAIL: differs from the native build: $(diff "$W/oracle.txt" "$d/out.txt" | head -3 | tr '\n' ' ')"
            else echo PASS; fi;;
        *)  [ "$rc" = 0 ] && echo PASS || echo "FAIL: exit $rc; $(tail -2 "$d/err.txt" | tr '\n' ' ')";;
    esac
}
convert_run() {   # convert_run <tools root> <out root> <program> <slice> -> the verdict
    local root=$1 o="$2/$4/$3" p=$3 a=$4
    rm -rf "$o"; mkdir -p "$o/data"; cp "$W/g/$p/"* "$o/data/"
    if ! $PY -I "$root/tools/build.py" "$W/g/$p" "$o" "$p.exe" $(dlls_of $p) --arch $a > "$o/build.log" 2>&1; then
        echo "FAIL: the build failed ($o/build.log: $(tail -1 "$o/build.log"))"; return
    fi
    verdict "$p" "$a" "$o" "$(runp "$o" "$p")"
}
for p in $PROGS; do
    rm -rf "$W/g/$p"; mkdir -p "$W/g/$p"; cp "$E/$p.exe" "$W/g/$p/"
    for d in $(dlls_of $p); do cp "$E/$d" "$W/g/$p/"; done
    for a in $SLICES; do
        v=$(convert_run "$R" "$W" "$p" "$a")
        b=""; [ -n "$BASE" ] && b=$(convert_run "$W/base" "$W/base_run" "$p" "$a")
        case "$v" in
            PASS) echo "PASS $p ($a)";;
            GAP*) echo "GAP  $p ($a): ${v#GAP: }";;
            *) if [ -n "$BASE" ] && [ "$b" = PASS ]; then echo "REGRESSION $p ($a): ${v#FAIL: } (passed with $BASE)"
               elif [ -n "$BASE" ]; then echo "PRE-EXISTING $p ($a): ${v#FAIL: } (with $BASE: $b)"
               else echo "FAIL $p ($a): ${v#FAIL: }"; fi
               fail=1;;
        esac
    done
    # the slices must agree with each other (a program whose output is not only "ok" lines: con32, win32)
    set -- $SLICES
    if [ $# = 2 ] && [ -f "$W/$1/$p/out.txt" ] && [ -f "$W/$2/$p/out.txt" ] && [ $p != mmx32 ]; then
        if diff -q "$W/$1/$p/out.txt" "$W/$2/$p/out.txt" > /dev/null; then echo "ok   $p: the same text on $1 and $2"
        else echo "FAIL $p: $1 and $2 print different text"; diff "$W/$1/$p/out.txt" "$W/$2/$p/out.txt" | head -6; fail=1; fi
    fi
done
# the negative control: a changed line of a passing output must be caught by the same check
if [ -f "$W/x86_64/con32_sse/out.txt" ]; then
    mkdir -p "$W/control"; sed '1s/$/ changed/' "$W/x86_64/con32_sse/out.txt" > "$W/control/out.txt"; : > "$W/control/err.txt"
    case "$(verdict con32_sse x86_64 "$W/control" 0)" in PASS) echo "FAIL the control: a changed line was not caught"; fail=1;; *) echo "ok   control: a changed line is caught";; esac
fi
[ -n "$BASE" ] && git -C "$R" worktree remove --force "$W/base" > /dev/null 2>&1
[ $fail = 0 ] && echo "PASS: 32-bit smoke ($SLICES)" || echo "FAILED: 32-bit smoke ($SLICES)"
exit $fail
