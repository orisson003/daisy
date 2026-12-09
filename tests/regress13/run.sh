#!/bin/bash
# tests/regress13/run.sh [options] <corpus root> <DAISY.app>: the DAISY 1.3 regression run, for a build Mac.
#
# Every input in the corpus goes through the app's own convert.sh, the way DAISY.app runs it, each in a sandbox of
# its own (HOME, DAISY_APPS and DAISY_TMP under the work folder, a clean environment), bounded in time and killed by
# pid when it overruns. A converted program is then run, bounded too, and checked with what its route offers. One line
# per input: PASS, FAIL, STOP-BY-NAME (an input that must stop, stopped, and convert.sh named why), UNKNOWN (a check
# that could not run: never counted as a pass) or SKIP (not for this Mac). A PASS needs positive evidence: a frame
# dump that is not flat, a d3d11 swap chain line, a sidecar evidence line that matched, a plug-in checker that said
# ok; a program that only ran without an error line is UNKNOWN. A suite passes on exit 0 with its own pass line
# ("0 failed", "all passed", "PASS", "SWING OK"). A summary table and an exit status end it:
# 0 all passed, 1 anything failed or a category has no control that stopped by name, 2 nothing failed but something
# is UNKNOWN, 3 bad arguments.
#
# Corpus layout: <corpus root>/<category>/<input>, an input being what a user drops on DAISY (a folder, an installer,
# an archive, a .jar, a .flatpak, a plug-in, an old .app). The category names the checks:
#   win64 win32 windows d3d9 d3d11 d3d12 wpf winforms   Windows programs: the frame dump (W64_SHOT) is read when the
#                       program writes one; d3d11 also wants its "d3d11: swap chain ... view ok" line
#   dotnet              as Windows, plus no "daisy: exception" line in the program's output
#   unity               as Windows, plus Player.log (under the game's DAISY folder) with no Exception, JIT or
#                       "Invalid path" line; no Player.log is UNKNOWN
#   plugin              no program run: each installed bundle goes to tests/plug/plugcheck (VST 2 and CLAP sound),
#                       tests/plug/editcheck (VST 2 editor), Steinberg's validator (VST 3), clap-validator, auval (AU)
#   java linux linux-a64 flatpak mac32, or any other name   the program runs; evidence lines from the sidecar
# Sidecar <input>.regress beside an input, one setting per line:
#   stop <ERE>            this input must stop; convert.sh's FAILED reason must match <ERE>
#   stop-on <arch> <ERE>  the same, only when converting for <arch> (arm64 or x86_64)
#   arch <arch>           only run on a Mac converting for <arch> (else SKIP)
#   timeout <s>           the program's run (default --run-timeout); convert-timeout <s> for its conversion
#   keys <ms>:<vk>,...    W64_TEST_KEYS for the run (keys into the program's own window, w64/user32.m)
#   evidence <ERE>        a line the program's output must hold (repeatable: every one must match)
#   shot 1                the frame dump must exist and not be flat
#   env NAME=VALUE        extra environment for the conversion and the run (repeatable)
# Negative controls: a harness that passes everything must be caught, so every category needs an input that stops by
# name. The run makes one where it can: Windows, Java, Linux and Flatpak folders get a copy (an APFS clone) of their
# smallest folder input with the EICAR test file added (DAISY's malware check must stop it, before anything builds);
# plugin gets a .vst holding only 64-bit code (nothing to convert); mac32 an .app holding only 64-bit code (it has a
# 64-bit version). A category whose inputs are all files needs a sidecar "stop" input of its own. A category with no
# control that stopped by name is a FAIL.
#
# Options:
#   --dry-run              list the plan (inputs, expectations, controls, suites, what each check needs) and stop
#   --work <folder>        where the sandboxes, logs and results go (default .scratch/regress13/<UTC time> here)
#   --only <ERE>           only inputs whose "<category>/<name>" matches
#   --convert-timeout <s>  per conversion (default 3600)        --run-timeout <s>  per program run (default 60)
#   --no-suites            skip the suites   --heavy  also the heavy suites: the Linux glibc proofs of every
#                          architecture, the 32-bit Windows smoke, the Swing app through convert.sh (minutes each)
#   --final                the release run: --heavy, and every app closed for this release (tests/regress13/final.list)
#                          must be in the corpus; one missing is a FAIL, never a silent pass by omission
#   --keep                 keep converted apps and their DAISY folders (default: removed after the checks, logs kept;
#                          the EICAR test file is removed either way)
#   --selftest             run this script on a made-up app and corpus (a stub convert.sh) and check its verdicts,
#                          its timeouts and orphan cleanup, the EICAR clean-up: nothing of the real Mac is touched
# Suites (from this checkout): every kit tool's --selftest with the app's own Python, tests/linux/build.sh,
# tests/java/build.sh, tests/unity/*_test.sh; with --heavy also tests/linux-a64/glibc/proof.sh, tests/linux/dyn32/proof.sh
# (i386), tests/linux-arm32/proof.sh, tests/linux-glift/glibc/proof.sh (riscv64, ppc64le, mips64el, mipsel, dynamic),
# tests/m32smoke/run.sh, tests/java/swingapp.sh and tests/java/gdxgame.sh (the app itself is the DAISY.app given). A suite whose tools are
# missing is UNKNOWN, never PASS. The end is a table of every check, one line each; tests/regress13/table.sh puts the
# results.tsv of several Macs side by side.
# Environment: DAISY_ARCH (passed to convert.sh), REGRESS_VST3_VALIDATOR / REGRESS_CLAP_VALIDATOR (paths, else
# PATH), REGRESS_AU_REAL=1 (auval reads the account's real Components folder, not $HOME: this lets the run copy a
# converted component there for the check and remove it after; one already there under that name is never touched),
# REGRESS_MIN_FREE_GB (default 30: an input or a suite is not started with less free space on the work disk).
# Every bounded command runs in a process group of its own with no terminal input; when it ends or is stopped, what
# it left running in that group (children that outlived it, reparented to launchd) is stopped too, and named in its
# log. An interrupt (Ctrl-C, TERM) stops the running group and removes what the run put outside the work folder.
# Outside the work folder the run reads crash reports in the account's DiagnosticReports, and a sandboxed app gets
# its container under the account's Library/Containers, as any app does.

usage() { sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'; }

H=$(cd "$(dirname "$0")/../.." && pwd)
# the system's own tools first: a user folder on PATH may hold its own "env" or "grep" (one such env ran nothing and
# returned 0); compilers and validators from other folders are still found after these
export PATH="/usr/bin:/bin:/usr/sbin:/sbin:$PATH"
# ld.lld for the Linux suites (their test programs' link): on PATH, else DAISY_LLVM's, else a toolchain under
# ~/toolchains (llvm-mingw ships one), else Homebrew's. Only ld.lld itself goes on the suites' PATH (a toolchain's own
# clang must never stand in for the Mac's); none found leaves the suites that link UNKNOWN and --final refuses to start
LLD=$(command -v ld.lld 2>/dev/null)
if [ -z "$LLD" ]; then
    for c in ${DAISY_LLVM:+"$DAISY_LLVM/bin/ld.lld"} "$HOME"/toolchains/*/bin/ld.lld /opt/homebrew/opt/lld/bin/ld.lld \
             /opt/homebrew/opt/llvm/bin/ld.lld /usr/local/opt/lld/bin/ld.lld /usr/local/opt/llvm/bin/ld.lld; do
        [ -x "$c" ] && "$c" --version >/dev/null 2>&1 && { LLD="$c"; break; }
    done
fi
DRY=""; WORK=""; ONLY=""; CT=3600; RT=60; SUITES=1; HEAVY=""; KEEP=""; FINAL=""
while [ $# -gt 0 ]; do
    case "$1" in
    --selftest) exec /bin/bash "$H/tests/regress13/selftest.sh" "$0";;
    --dry-run) DRY=1;;
    --work) WORK="$2"; shift;;
    --only) ONLY="$2"; shift;;
    --convert-timeout) CT="$2"; shift;;
    --run-timeout) RT="$2"; shift;;
    --no-suites) SUITES="";;
    --heavy) HEAVY=1;;
    --final) HEAVY=1; FINAL=1;;
    --keep) KEEP=1;;
    -h|--help) usage; exit 0;;
    --) shift; break;;
    -*) echo "run.sh: unknown option $1" >&2; exit 3;;
    *) break;;
    esac
    shift
done
[ $# -eq 2 ] || { usage >&2; exit 3; }
CORPUS=$(cd "$1" 2>/dev/null && pwd) || { echo "run.sh: no corpus folder at $1" >&2; exit 3; }
APP="${2%/}"; case "$APP" in /*) ;; *) APP="$PWD/$APP";; esac
CONV="$APP/Contents/Resources/convert.sh"
HOSTARCH=x86_64; [ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ] && HOSTARCH=arm64
ARCH="${DAISY_ARCH:-$HOSTARCH}"
APY="$APP/Contents/Resources/py/$HOSTARCH/bin/python3"
KIT="$APP/Contents/Resources/kit"
if [ -z "$DRY" ]; then
    [ -f "$CONV" ] || { echo "run.sh: no convert.sh in $APP (not a DAISY.app?)" >&2; exit 3; }
    [ -x "$APY" ] || { echo "run.sh: no Python for $HOSTARCH in $APP" >&2; exit 3; }
fi
REAL_HOME=$(dscl . -read "/Users/$(id -un)" NFSHomeDirectory 2>/dev/null | awk '{print $2}'); [ -n "$REAL_HOME" ] || REAL_HOME="$HOME"
[ -n "$WORK" ] || WORK="$H/.scratch/regress13/$(date -u +%Y%m%d-%H%M%S)"
case "$WORK" in /*) ;; *) WORK="$PWD/$WORK";; esac
# /tmp is wiped at restart and sits on the system disk; converted games are large
case "$WORK/" in /tmp/*|/private/tmp/*) echo "run.sh: the work folder must not be under /tmp" >&2; exit 3;; esac
PATH0="/usr/bin:/bin:/usr/sbin:/sbin"
RES="$WORK/results.tsv"
WINCATS=" win64 win32 windows d3d9 d3d11 d3d12 wpf winforms dotnet unity "
EICARCATS="$WINCATS java linux linux-a64 flatpak "

# ---- bounded runs: <secs> <log> <command...>; sets BRC (exit status), BT (1 when killed), BS (seconds), BO (the
# processes it left running, stopped) ----
# The command runs as a job of its own (set -m: its own process group) with no terminal input (a job that read the
# terminal would stop, and a converted program reading stdin would hang). Its tree is gathered by parent before the
# first signal, and its process group is signalled too: a child that outlived its parent was reparented to launchd and
# no longer descends from it, but it keeps the group (a program that made its own session with setsid is not reached).
descendants() { local c; for c in $(pgrep -P "$1" 2>/dev/null); do echo "$c"; descendants "$c"; done; }
killtree() {   # killtree <pid> (the leader of its group)
    local all="$1 $(descendants "$1" | tr '\n' ' ')" p k=0
    kill -TERM -- "-$1" 2>/dev/null; for p in $all; do kill -TERM "$p" 2>/dev/null; done
    while [ $k -lt 3 ] && { kill -0 -- "-$1" 2>/dev/null || kill -0 "$1" 2>/dev/null; }; do sleep 1; k=$((k + 1)); done
    kill -KILL -- "-$1" 2>/dev/null; for p in $all; do kill -KILL "$p" 2>/dev/null; done
}
CUR=""   # the running bounded command's group, for the interrupt trap
bounded() {
    local secs="$1" log="$2"; shift 2
    exec 3>&2 2>/dev/null   # the shell's own "Terminated" and job notices stay out of the table
    set -m; "$@" < /dev/null > "$log" 2>&1 & local p=$!; set +m
    CUR="$p"; local t=0; BT=0; BO=0
    while kill -0 "$p" 2>/dev/null; do
        if [ "$t" -ge "$secs" ]; then BT=1; killtree "$p"; break; fi
        sleep 1; t=$((t + 1))
    done
    wait "$p"; BRC=$?; BS=$t
    # what the command left running in its group (it ended, or was stopped): stopped now, and named in its log
    if kill -0 -- "-$p" 2>/dev/null; then
        BO=$(ps -axo pgid=,pid= | awk -v g="$p" '$1 == g' | wc -l | tr -d ' ')
        echo "regress: ${BO} process(es) it left running were stopped: $(ps -axo pgid=,command= | awk -v g="$p" '$1 == g {$1 = ""; print}' | cut -c1-80 | tr '\n' ';')" >> "$log"
        killtree "$p"
    fi
    CUR=""
    exec 2>&3 3>&-
}

side() {   # side <file> <key>: the first value of <key>, or nothing
    [ -f "$1" ] && grep -E "^$2[[:space:]]" "$1" | head -1 | sed -E "s/^$2[[:space:]]+//"
}
incat() { case "$2" in *" $1 "*) return 0;; esac; return 1; }
say() {   # say <status> <category/name> <seconds> <reason>
    printf '%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "$4" >> "$RES"
    printf '%-12s %-40s %5ss  %s\n' "$1" "$2" "$3" "$4"
}
sizek() { du -sk "$1" 2>/dev/null | awk '{print $1}'; }

# ---- the plan: one tab-separated row per input ----
# category, path, expect (pass|stop), stop ERE, convert timeout, run timeout, sidecar, origin (corpus|control), only-arch;
# "-" for an empty field (tab is whitespace to read, so an empty field would merge with the next)
[ -n "$TMPDIR" ] || mkdir -p "$H/.scratch"
PLAN=$(mktemp "${TMPDIR:-$H/.scratch}/regress13-plan.XXXXXX") || exit 3
AUSET=""   # components this run copied into the account's real Components folder (removed by the trap too)
cleanup() {
    [ -n "$CUR" ] && killtree "$CUR" 2>/dev/null
    [ -n "$AUSET" ] && [ -f "$AUSET" ] && while IFS= read -r d; do [ -n "$d" ] && rm -rf "$d"; done < "$AUSET"
    [ -d "$WORK" ] && find "$WORK" \( -name regress-eicar.pak -o -name regress-eicar.dll \) -delete 2>/dev/null
    rm -f "$PLAN"; rm -rf "$PLAN.sc"
}
trap cleanup EXIT
trap 'echo "run.sh: interrupted" >&2; exit 130' INT TERM
SIDELIST="$H/tests/regress13/sidecars.list"
sidelist() {   # sidelist <category> <input name>: the setting lines sidecars.list gives it (category ERE ; name ERE ; line)
    local c n line
    while IFS=';' read -r c n line; do
        case "$c" in ''|\#*) continue;; esac
        c=$(echo "$c" | tr -d ' '); n=$(echo "$n" | sed 's/^ *//;s/ *$//'); line=$(echo "$line" | sed 's/^ *//')
        printf '%s\n' "$1" | grep -Eqx -- "$c" && printf '%s\n' "$2" | grep -Eq -- "$n" && printf '%s\n' "$line"
    done < "$SIDELIST"; return 0; }
for cdir in "$CORPUS"/*/; do
    cat=$(basename "$cdir"); case "$cat" in .*|_*) continue;; esac
    best=""; bestk=""
    for p in "$cdir"*; do
        [ -e "$p" ] || continue
        b=$(basename "$p"); case "$b" in *.regress|.*) continue;; esac
        [ -n "$ONLY" ] && ! printf '%s\n' "$cat/$b" | grep -Eq -- "$ONLY" && continue
        sc="$p.regress"; exp=pass; re=""
        # settings this checkout knows for an input (tests/regress13/sidecars.list), added to the corpus's own sidecar:
        # an app's evidence line travels with the code that prints it, not with each Mac's copy of the corpus
        if [ -f "$SIDELIST" ]; then dl=$(sidelist "$cat" "$b"); if [ -n "$dl" ]; then mkdir -p "$PLAN.sc"; nsc="$PLAN.sc/$cat.$(printf '%s' "$b" | tr -c 'A-Za-z0-9._-' _).regress"; { [ -f "$sc" ] && cat "$sc"; printf '%s\n' "$dl"; } > "$nsc"; sc="$nsc"; fi; fi
        s=$(side "$sc" stop); [ -n "$s" ] && { exp=stop; re="$s"; }
        s=$(side "$sc" stop-on); if [ -n "$s" ] && [ "${s%% *}" = "$ARCH" ]; then exp=stop; re="${s#* }"; fi
        ct=$(side "$sc" convert-timeout); rt=$(side "$sc" timeout)
        oa=$(side "$sc" arch)
        printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\tcorpus\t%s\n' "$cat" "$p" "$exp" "${re:--}" "${ct:-$CT}" "${rt:-$RT}" "$sc" "${oa:--}" >> "$PLAN"
        # the EICAR control is cut from the smallest folder input that must convert
        if [ "$exp" = pass ] && [ -d "$p" ] && incat "$cat" "$EICARCATS"; then
            k=$(sizek "$p"); if [ -z "$bestk" ] || [ "${k:-0}" -lt "$bestk" ]; then best="$p"; bestk="${k:-0}"; fi
        fi
    done
    awk -F'\t' -v c="$cat" '$1 == c' "$PLAN" | grep -q . || continue
    if [ "$cat" = plugin ]; then
        printf '%s\t%s\t%s\t%s\t%s\t%s\t-\tcontrol\t-\n' "$cat" "GEN:vst64" stop "none of these plug-ins could be converted" "$CT" "$RT" >> "$PLAN"
    elif [ "$cat" = mac32 ]; then
        printf '%s\t%s\t%s\t%s\t%s\t%s\t-\tcontrol\t-\n' "$cat" "GEN:app64" stop "already has a 64-bit version" "$CT" "$RT" >> "$PLAN"
    elif [ -n "$best" ]; then
        printf '%s\t%s\t%s\t%s\t%s\t%s\t-\tcontrol\t-\n' "$cat" "GEN:eicar:$best" stop "known malware" "$CT" "$RT" >> "$PLAN"
    # categories whose inputs are all files (an installer, a package) get a control made here, so no file needs shipping:
    # a Windows program carrying a protector's section (DAISY names it and stops), a Debian package with no program
    elif incat "$cat" "$WINCATS"; then
        printf '%s\t%s\t%s\t%s\t%s\t%s\t-\tcontrol\t-\n' "$cat" "GEN:protected" stop "protected with VMProtect" "$CT" "$RT" >> "$PLAN"
    elif printf '%s\n' "$cat" | grep -Eqx 'deb|rpm|linux|linux-a64|linux-[a-z0-9]+|flatpak|appimage'; then
        printf '%s\t%s\t%s\t%s\t%s\t%s\t-\tcontrol\t-\n' "$cat" "GEN:debnoprog" stop "no Linux program found" "$CT" "$RT" >> "$PLAN"
    fi
done
[ -s "$PLAN" ] || { echo "run.sh: no inputs in $CORPUS (layout: <corpus>/<category>/<input>)" >&2; exit 3; }

# ---- what each suite needs, and whether this Mac has it ----
suite_list() {   # name <tab> status (run|UNKNOWN: why|SKIP: why)
    local t
    if [ -d "$KIT/tools" ]; then
        for t in "$KIT"/tools/*.py; do grep -q -- "--selftest" "$t" 2>/dev/null && printf 'selftest-%s\trun\n' "$(basename "$t" .py)"; done
    else printf 'kit-selftests\tUNKNOWN: no kit/tools in the app\n'; fi
    if [ -n "$LLD" ] || [ -n "$DAISY_PREBUILT" ]; then printf 'linux\trun\n'
    else printf 'linux\tUNKNOWN: no ld.lld on this Mac (DAISY_PREBUILT=1 with programs built elsewhere)\n'; fi
    # a javac that answers (macOS's /usr/bin/javac is a stub that fails without a JDK), or the kit's (tests/java/build.sh finds it)
    if [ -x "$JAVA_HOME/bin/javac" ] || { command -v javac >/dev/null 2>&1 && javac -version >/dev/null 2>&1; } || find "$HOME/Library/Caches/DAISY/java" -maxdepth 6 -path '*/bin/javac' -type f 2>/dev/null | grep -q .; then printf 'java\trun\n'
    else printf 'java\tUNKNOWN: no JDK (javac) on PATH or JAVA_HOME, and no kit javac\n'; fi
    printf 'unity-cert\trun\nunity-sockpair\trun\n'
    if [ "$HOSTARCH" = x86_64 ]; then printf 'unity-ftnptr\trun\nunity-tls_bridge\trun\n'
    else printf 'unity-ftnptr\tSKIP: builds x86_64 only (the Intel Mac runs it)\nunity-tls_bridge\tSKIP: builds x86_64 only (the Intel Mac runs it)\n'; fi
    if [ -n "$HEAVY" ]; then
        printf 'a64-glibc-proof\trun\n'
        if [ -n "$LLD" ]; then printf 'i386-glibc-proof\trun (ld.lld %s)\n' "$LLD"
        else printf 'i386-glibc-proof\tUNKNOWN: no ld.lld on this Mac to link the i386 test program\n'; fi
        printf 'arm32-glibc-proof\trun\n'
        for m in riscv64 ppc64le mips64el mipsel; do printf 'glift-%s-glibc-proof\trun\n' "$m"; done
        local lw="${LLVM_WIN:-/opt/homebrew/opt/llvm/bin}"
        if [ -x "$lw/clang" ] && [ -x "$lw/llvm-dlltool" ] && command -v "${LLD_LINK:-lld-link}" >/dev/null 2>&1; then printf 'm32smoke\trun\n'
        else printf 'm32smoke\tUNKNOWN: no Windows-target clang/llvm-dlltool in %s or no %s (LLVM_WIN, LLD_LINK)\n' "$lw" "${LLD_LINK:-lld-link}"; fi
        if ! launchctl print "gui/$(id -u)" >/dev/null 2>&1; then printf 'swingapp\tUNKNOWN: nobody is logged in at this Mac'"'"'s screen (a window cannot open)\ngdxgame\tUNKNOWN: nobody is logged in at this Mac'"'"'s screen\n'
        elif command -v javac >/dev/null 2>&1 || [ -x "$JAVA_HOME/bin/javac" ] || find "$HOME/Library/Caches/DAISY/java" -path '*/bin/javac' 2>/dev/null | grep -q .; then printf 'swingapp\trun\ngdxgame\trun\n'
        else printf 'swingapp\tUNKNOWN: no javac (JDK, or the kit java2mac fetches)\ngdxgame\tUNKNOWN: no javac (JDK, or the kit java2mac fetches)\n'; fi
    fi
}

# ---- the release run: every app closed for this release must be in the corpus (--final) ----
FINAL_LIST="$H/tests/regress13/final.list"
final_check() {   # final_check <say|plan>: one line per required app, found in the plan or not
    local cre cnt nre what have
    [ -f "$FINAL_LIST" ] || { [ "$1" = say ] && say FAIL "final/(list)" 0 "no $FINAL_LIST"; [ "$1" = plan ] && echo "PLAN  FINAL        no $FINAL_LIST: a real run FAILS"; return; }
    while IFS=';' read -r cre cnt nre what; do
        case "$cre" in ''|\#*) continue;; esac
        cre=$(echo "$cre" | tr -d ' '); cnt=$(echo "$cnt" | tr -d ' '); nre=$(echo "$nre" | sed 's/^ *//;s/ *$//'); what=$(echo "$what" | sed 's/^ *//;s/ *$//')
        have=$(awk -F'\t' -v c="^($cre)\$" '$8 == "corpus" && $3 == "pass" && $1 ~ c {print $2}' "$PLAN" | while read -r q; do basename "$q"; done | grep -cE "$nre")
        if [ "$1" = plan ]; then printf 'PLAN  required     %-40s %s of %s in the corpus (%s)\n' "final/$what" "$have" "$cnt" "$cre ~ /$nre/"
        elif [ "$have" -ge "$cnt" ]; then say PASS "final/$what" 0 "$have in the corpus ($cre); each one's own result is its line"
        else say FAIL "final/$what" 0 "$have of $cnt in the corpus ($cre ~ /$nre/): add it, or the release run passes without it"; fi
    done < "$FINAL_LIST"
}

checks_for() {
    case "$1" in
    plugin) echo "plugcheck vst2/clap, editcheck vst2, validator vst3, clap-validator, auval (REGRESS_AU_REAL=1)";;
    unity) echo "run, crash reports, daisy: exception, Player.log Exception/JIT/Invalid path, frame dump";;
    dotnet) echo "run, crash reports, daisy: exception, frame dump";;
    d3d11) echo "run, crash reports, d3d11 swap chain line, frame dump";;
    *) if incat "$1" "$WINCATS"; then echo "run, crash reports, frame dump"; else echo "run, crash reports"; fi;;
    esac
}

if [ -n "$DRY" ]; then
    echo "DAISY 1.3 regression plan: corpus $CORPUS, app $APP, converting for $ARCH on $HOSTARCH"
    [ -f "$CONV" ] || echo "NOTE no convert.sh in that app yet: a real run stops at once"
    echo "work folder: $WORK"
    while IFS=$'\t' read -r cat p exp re ct rt sc origin oa; do
    [ "$re" = - ] && re=""; [ "$sc" = - ] && sc=""; [ "$oa" = - ] && oa=""
        n=${p#"$CORPUS"/}
        extra=""; [ -n "$sc" ] && [ -f "$sc" ] && extra=" sidecar:$(grep -cE '^[a-z]' "$sc") settings"
        [ -n "$oa" ] && [ "$oa" != "$ARCH" ] && { printf 'PLAN  SKIP         %-40s only for %s\n' "$n" "$oa"; continue; }
        if [ "$exp" = stop ]; then
            case "$p" in GEN:eicar:*) n="$cat/(EICAR in a copy of ${p#GEN:eicar:"$CORPUS"/})";; GEN:*) n="$cat/(${p#GEN:})";; esac
            printf 'PLAN  must STOP    %-40s reason ~ /%s/ (convert <= %ss)\n' "$n" "$re" "$ct"
        else
            pos=""
            if [ "$cat" != plugin ] && ! incat "$cat" "$WINCATS" && ! { [ -n "$sc" ] && grep -qE '^evidence[[:space:]]' "$sc"; }; then
                pos=" (no positive check: UNKNOWN unless its sidecar gives an evidence line)"; fi
            printf 'PLAN  must PASS    %-40s convert <= %ss, run <= %ss; %s%s%s\n' "$n" "$ct" "$rt" "$(checks_for "$cat")" "$extra" "$pos"
        fi
    done < "$PLAN"
    for cat in $(cut -f1 "$PLAN" | sort -u); do
        awk -F'\t' -v c="$cat" '$1 == c && $3 == "stop"' "$PLAN" | grep -q . \
          || echo "PLAN  NO CONTROL   $cat: no input here must stop (its folder inputs are all files, or none): a real run FAILS this category"
    done
    if [ -n "$SUITES" ]; then suite_list | while IFS=$'\t' read -r n st; do printf 'PLAN  suite        %-40s %s\n' "$n" "$st"; done; fi
    [ -n "$FINAL" ] && final_check plan
    exit 0
fi

# the release run checks the machine before anything starts (tools/preflight.sh): a fresh absolute work dir with
# room, every test script parsing, javac, someone at the screen (Swing, the game, auval), capstone in the app's Python
# (the glibc proofs lift with it), and the DAISY.app matching this checkout; a NO stops here, nothing run
if [ -n "$FINAL" ]; then
    jc=$(command -v javac 2>/dev/null); [ -n "$jc" ] || jc=$(find "$HOME/Library/Caches/DAISY/java" -path '*/bin/javac' 2>/dev/null | head -1)
    PATH="${JAVA_HOME:+$JAVA_HOME/bin:}${jc:+$(dirname "$jc"):}$PATH" DAISY_PY="$APY" DAISY_LLVM="${LLD:+$(dirname "$(dirname "$LLD")")}" \
        /bin/bash "$H/tools/preflight.sh" "$H" "$WORK" javac gui capstone lld "app=$APP" || { echo "run.sh: the machine is not ready (above): nothing was run"; exit 3; }
fi
mkdir -p "$WORK/items" "$WORK/controls" "$WORK/kit" "$WORK/bin" "$WORK/suites" || exit 3
if [ -n "$LLD" ] && ! command -v ld.lld >/dev/null 2>&1; then
    mkdir -p "$WORK/lld-bin" && ln -sf "$LLD" "$WORK/lld-bin/ld.lld" && export PATH="$WORK/lld-bin:$PATH"
fi
: > "$RES"
{ echo "corpus $CORPUS"; echo "app $APP ($( [ -f "$APP/Contents/Info.plist" ] && /usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$APP/Contents/Info.plist" 2>/dev/null))"
  echo "checkout $(git -C "$H" rev-parse --short HEAD 2>/dev/null) ($(git -C "$H" status --porcelain 2>/dev/null | wc -l | tr -d ' ') changed files)"
  echo "host $HOSTARCH, converting for $ARCH, $(sw_vers -productVersion 2>/dev/null)"; date -u; } > "$WORK/run-info.txt"
cat "$WORK/run-info.txt"

# ---- controls made at run time ----
make_control() {   # make_control <GEN:...> <folder> -> prints the input path, or nothing
    local g="$1" d="$2"; mkdir -p "$d"
    case "$g" in
    GEN:vst64)
        mkdir -p "$d/Ctl64.vst/Contents/MacOS" && cp /usr/bin/true "$d/Ctl64.vst/Contents/MacOS/Ctl64" \
          && printf '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict><key>CFBundleExecutable</key><string>Ctl64</string></dict></plist>\n' > "$d/Ctl64.vst/Contents/Info.plist" \
          && echo "$d/Ctl64.vst";;
    GEN:app64)
        mkdir -p "$d/Ctl64.app/Contents/MacOS" && cp /usr/bin/true "$d/Ctl64.app/Contents/MacOS/Ctl64" \
          && printf '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict><key>CFBundleExecutable</key><string>Ctl64</string></dict></plist>\n' > "$d/Ctl64.app/Contents/Info.plist" \
          && echo "$d/Ctl64.app";;
    GEN:protected)   # a minimal 64-bit Windows program whose only section is named .vmp0 (VMProtect's)
        "$APY" -I -c 'import struct, sys, os
d = sys.argv[1]; os.makedirs(d, exist_ok=True)
dos = b"MZ" + b"\0" * 0x3a + struct.pack("<I", 0x40)
coff = struct.pack("<HHIIIHH", 0x8664, 1, 0, 0, 0, 240, 0x22)
opt = struct.pack("<HBBIIIIIQIIHHHHHHIIIIHHQQQQII", 0x20b, 14, 0, 0x200, 0, 0, 0x1000, 0x1000, 0x140000000, 0x1000, 0x200, 6, 0, 0, 0, 6, 0, 0, 0x2000, 0x200, 0, 2, 0x8160, 0x100000, 0x1000, 0x100000, 0x1000, 0, 16) + b"\0" * 128
sec = struct.pack("<8sIIIIIIHHI", b".vmp0", 0x1000, 0x1000, 0x200, 0x200, 0, 0, 0, 0, 0xE0000020)
h = dos + b"PE\0\0" + coff + opt + sec
open(os.path.join(d, "Ctl.exe"), "wb").write(h + b"\0" * (0x200 - len(h)) + b"\xc3" + b"\0" * 0x1ff)' "$d/Ctl Protected" && echo "$d/Ctl Protected";;
    GEN:debnoprog)   # a Debian package (ar: debian-binary, control, data) holding a README and no program
        "$APY" -I -c 'import io, tarfile, sys
def tgz(files):
    b = io.BytesIO()
    with tarfile.open(fileobj=b, mode="w:gz") as t:
        for n, data in files:
            i = tarfile.TarInfo(n); i.size = len(data); i.mode = 0o644; t.addfile(i, io.BytesIO(data))
    return b.getvalue()
def ar(ms):
    o = b"!<arch>\n"
    for n, d in ms: o += ("%-16s%-12d%-6d%-6d%-8s%-10d`\n" % (n, 0, 0, 0, "100644", len(d))).encode() + d + (b"\n" if len(d) % 2 else b"")
    return o
ctl = b"Package: daisy-control\nVersion: 1.0\nArchitecture: amd64\nMaintainer: none\nDescription: a package with no program\n"
open(sys.argv[1], "wb").write(ar([("debian-binary", b"2.0\n"), ("control.tar.gz", tgz([("./control", ctl)])), ("data.tar.gz", tgz([("./usr/share/doc/daisy-control/README", b"no program\n")]))]))' "$d/daisy-control.deb" && echo "$d/daisy-control.deb";;
    GEN:eicar:*)
        local src="${g#GEN:eicar:}" dst="$d/$(basename "${g#GEN:eicar:}")"
        # an APFS clone costs nothing; a real copy only for a small input (the control must not fill the disk)
        cp -cR "$src" "$dst" 2>/dev/null || { [ "$(sizek "$src")" -lt 2097152 ] && cp -R "$src" "$dst"; } || return
        # the EICAR test string, assembled here so this script is not itself a match
        # in a library (MZ, .dll): the malware scan reads programs and libraries, not data files such as .pak
        { printf 'MZ\0\0'; printf '%s%s' 'X5O!P%@AP[4\PZX54(P^)7CC)7}$' 'EICAR-STANDARD-ANTIVIRUS-TEST-FILE!$H+H*'; } > "$dst/regress-eicar.dll" && echo "$dst";;
    esac
}

# ---- the plug-in checkers, built once from this checkout for this Mac ----
build_plugtools() {
    [ -f "$WORK/bin/.tried" ] && return; : > "$WORK/bin/.tried"
    clang -O1 -I "$H/m32/shim" "$H/tests/plug/plugcheck.c" -o "$WORK/bin/plugcheck" > "$WORK/bin/plugcheck.log" 2>&1
    clang -fobjc-arc -O1 "$H/tests/plug/editcheck.m" -framework Cocoa -o "$WORK/bin/editcheck" > "$WORK/bin/editcheck.log" 2>&1
}

check_plugins() {   # check_plugins <item folder> -> sets F (failures), U (unknowns), N (notes)
    local IT="$1" PD="$1/home/Library/Audio/Plug-Ins" b k got=0 tool t s m dest
    build_plugtools
    while IFS= read -r b; do
        [ -n "$b" ] || continue; got=$((got + 1)); k=$(basename "$b")
        case "$b" in
        *.vst|*.clap)
            local fmt=vst2; case "$b" in *.clap) fmt=clap;; esac
            if [ "$ARCH" != "$HOSTARCH" ] && [ "$ARCH" != universal ]; then U="$U; $k sound: plug-ins for $ARCH are checked on that Mac"
            elif [ -x "$WORK/bin/plugcheck" ]; then
                bounded 120 "$IT/plugcheck-$k.log" "$WORK/bin/plugcheck" "$fmt" "$b"
                if [ "$BRC" = 0 ] && [ "$BT" = 0 ]; then N="$N; $k sound ok"; P=$((P + 1)); else F="$F; $k sound: $(tail -1 "$IT/plugcheck-$k.log" | cut -c1-100)"; fi
            else U="$U; $k sound: plugcheck did not build"; fi
            if [ "$fmt" = vst2 ] && { [ "$ARCH" = "$HOSTARCH" ] || [ "$ARCH" = universal ]; }; then
                if [ -x "$WORK/bin/editcheck" ]; then
                    bounded 120 "$IT/editcheck-$k.log" "$WORK/bin/editcheck" "$b" "$IT/editor-$k.png"
                    if [ "$BRC" = 0 ] && [ "$BT" = 0 ]; then N="$N; $k editor ok"; P=$((P + 1))
                    elif [ "$BRC" = 3 ] && [ "$BT" = 0 ] && grep -q '^NONE edit:' "$IT/editcheck-$k.log"; then N="$N; $k has no editor of its own (nothing to draw)"   # a plug-in with no GUI: its sound check still decides
                    else F="$F; $k editor: $(tail -1 "$IT/editcheck-$k.log" | cut -c1-100)"; fi
                else U="$U; $k editor: editcheck did not build"; fi
            fi
            if [ "$fmt" = clap ]; then
                tool="${REGRESS_CLAP_VALIDATOR:-$(command -v clap-validator)}"
                if [ -x "$tool" ]; then bounded 300 "$IT/clapval-$k.log" "$tool" validate "$b"
                    if [ "$BRC" = 0 ] && [ "$BT" = 0 ]; then N="$N; $k clap-validator ok"; P=$((P + 1)); else F="$F; $k clap-validator rc $BRC"; fi
                else U="$U; $k: no clap-validator"; fi
            fi;;
        *.vst3)
            tool="${REGRESS_VST3_VALIDATOR:-$(command -v validator)}"
            if [ -x "$tool" ]; then bounded 300 "$IT/validator-$k.log" "$tool" "$b"
                if [ "$BRC" = 0 ] && [ "$BT" = 0 ]; then N="$N; $k validator ok"; P=$((P + 1)); else F="$F; $k validator rc $BRC: $(grep -iE 'passed|failed' "$IT/validator-$k.log" | tail -1 | cut -c1-80)"; fi
            else U="$U; $k: no VST 3 validator (REGRESS_VST3_VALIDATOR)"; fi;;
        *.component)
            t=$(/usr/libexec/PlistBuddy -c 'Print :AudioComponents:0:type' "$b/Contents/Info.plist" 2>/dev/null)
            s=$(/usr/libexec/PlistBuddy -c 'Print :AudioComponents:0:subtype' "$b/Contents/Info.plist" 2>/dev/null)
            m=$(/usr/libexec/PlistBuddy -c 'Print :AudioComponents:0:manufacturer' "$b/Contents/Info.plist" 2>/dev/null)
            dest="$REAL_HOME/Library/Audio/Plug-Ins/Components/$k"
            if [ -z "$t" ] || [ -z "$s" ] || [ -z "$m" ]; then F="$F; $k: no AudioComponents entry (macOS will not list it)"
            elif [ "$REGRESS_AU_REAL" != 1 ]; then U="$U; $k auval: needs REGRESS_AU_REAL=1 (auval reads the account's own Components folder)"
            elif [ -e "$dest" ] || [ -L "$dest" ]; then U="$U; $k auval: a component of that name is already installed (left alone)"
            elif auval -a 2>/dev/null | awk -v t="$t" -v s="$s" -v m="$m" '$1 == t && $2 == s && $3 == m {f = 1} END {exit !f}'; then
                # auval -v picks a component by its codes: with one already registered under these, it could validate
                # that one and pass for the converted one
                U="$U; $k auval: a component with the codes $t $s $m is already registered (left alone)"
            else
                AUSET="$WORK/au-installed"; echo "$dest" >> "$AUSET"   # the trap removes it if the run is stopped here
                mkdir -p "$(dirname "$dest")" && cp -R "$b" "$dest" && killall -9 AudioComponentRegistrar >/dev/null 2>&1
                bounded 300 "$IT/auval-$k.log" auval -v "$t" "$s" "$m"
                rm -rf "$dest"; killall -9 AudioComponentRegistrar >/dev/null 2>&1
                grep -vxF "$dest" "$AUSET" > "$AUSET.n"; mv "$AUSET.n" "$AUSET"
                if [ "$BRC" = 0 ] && [ "$BT" = 0 ] && grep -q "AU VALIDATION SUCCEEDED" "$IT/auval-$k.log"; then N="$N; $k auval ok"; P=$((P + 1))
                else F="$F; $k auval: $(grep -E 'FAIL|ERROR' "$IT/auval-$k.log" | head -1 | cut -c1-80)"; fi
            fi;;
        esac
    done < <(find "$PD" -maxdepth 2 \( -name '*.vst' -o -name '*.vst3' -o -name '*.clap' -o -name '*.component' \) -newer "$IT/start" 2>/dev/null)
    [ "$got" -gt 0 ] || F="$F; no plug-in bundle installed under the sandbox's Plug-Ins"
}

check_program() {   # check_program <item folder> <category> <app> <sidecar> -> F, U, N
    local IT="$1" cat="$2" app="$3" sc="$4" exe bin root shot ev keys n
    exe=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$app/Contents/Info.plist" 2>/dev/null)
    bin="$app/Contents/MacOS/$exe"; [ -x "$bin" ] || { F="$F; no program in $app"; return; }
    root=$(cat "$app/Contents/Resources/daisy-root" 2>/dev/null)
    shot=""; incat "$cat" "$WINCATS" && [ -d "$root" ] && { shot="$root/.regress-frame.bgra"; rm -f "$shot" "$shot.size"; }
    keys=$(side "$sc" keys)
    local -a E=(HOME="$IT/home" PATH="$PATH0" USER="$(id -un)" LOGNAME="$(id -un)" LANG=en_US.UTF-8 TMPDIR="$IT/tmp/")
    [ -n "$shot" ] && E+=(W64_SHOT="$shot")
    [ -n "$keys" ] && E+=(W64_TEST_KEYS="$keys")
    [ -f "$sc" ] && while IFS= read -r n; do E+=("$n"); done < <(grep -E '^env[[:space:]]' "$sc" | sed -E 's/^env[[:space:]]+//')
    local rt; rt=$(side "$sc" timeout); rt="${rt:-$RT}"
    # in this shell, not a subshell: the interrupt trap must see the running group (CUR); the folder is set by sh
    bounded "$rt" "$IT/run.log" /usr/bin/env -i "${E[@]}" /bin/sh -c 'cd "$0" && exec "$@"' "$IT/tmp" "$bin"
    echo "$BRC $BT $BS $BO" > "$IT/run.rc"
    [ "${BO:-0}" -gt 0 ] && N="$N; left ${BO} process(es) running (stopped)"
    if [ "$BT" = 1 ]; then N="$N; ran ${rt}s and was stopped"
    elif [ "$BRC" = 0 ]; then N="$N; exited 0 after ${BS}s"
    elif [ "$BRC" -gt 128 ]; then F="$F; died by signal $((BRC - 128)) after ${BS}s"
    else F="$F; exited $BRC after ${BS}s: $(tail -1 "$IT/run.log" | cut -c1-80)"; fi
    n=$(find "$REAL_HOME/Library/Logs/DiagnosticReports" -maxdepth 1 -newer "$IT/start" -name "$exe*" 2>/dev/null | head -1)
    [ -n "$n" ] && { cp "$n" "$IT/" 2>/dev/null; F="$F; crash report $(basename "$n")"; }
    while IFS= read -r ev; do
        [ -n "$ev" ] || continue
        if grep -Eq -- "$ev" "$IT/run.log"; then N="$N; evidence /$ev/"; P=$((P + 1)); else F="$F; no output line matches /$ev/"; fi
    done < <([ -f "$sc" ] && grep -E '^evidence[[:space:]]' "$sc" | sed -E 's/^evidence[[:space:]]+//')
    n=$(grep -m1 'daisy: exception' "$IT/run.log"); [ -n "$n" ] && F="$F; $(echo "$n" | cut -c1-120)"
    if grep -q 'd3d11: swap chain .*view MISSING' "$IT/run.log"; then F="$F; d3d11 swap chain has no view"
    elif grep -q 'd3d11: swap chain' "$IT/run.log"; then N="$N; $(grep -m1 -o 'd3d11: swap chain [0-9]*x[0-9]*' "$IT/run.log")"; P=$((P + 1))
    elif [ "$cat" = d3d11 ]; then F="$F; no d3d11 swap chain line"; fi
    if [ "$cat" = unity ]; then
        n=$(find "$root" -name Player.log -newer "$IT/start" 2>/dev/null | head -1)
        if [ -z "$n" ]; then U="$U; no Player.log written under $root"
        else cp "$n" "$IT/Player.log"; ev=$(grep -m1 -E 'Exception|JIT|Invalid path' "$n")
            [ -n "$ev" ] && F="$F; Player.log: $(echo "$ev" | cut -c1-120)" || N="$N; Player.log clean"; fi
    fi
    if [ -n "$shot" ] && [ -s "$shot" ]; then
        cp "$shot" "$IT/frame.bgra"; [ -f "$shot.size" ] && cp "$shot.size" "$IT/frame.bgra.size"
        n=$("$APY" -I -B -c 'import sys
b = open(sys.argv[1], "rb").read(64 << 20)
print(len({b[i:i + 3] for i in range(0, len(b) - 3, 4 * 7)}))' "$shot" 2>/dev/null)
        if [ "${n:-0}" -ge 8 ]; then N="$N; frame $n colours"; P=$((P + 1)); else F="$F; frame flat (${n:-?} colours)"; fi
    elif [ "$(side "$sc" shot)" = 1 ]; then F="$F; no frame dump written"
    elif [ -n "$shot" ]; then N="$N; no frame dump (console program, or no frame drawn)"; fi
}

clean_item() {   # the big parts go; logs, frames and checker output stay. The EICAR file goes in every case (--keep
                 # too): it must not stay on disk, wherever convert.sh copied the input inside the sandbox
    find "$1" \( -name regress-eicar.pak -o -name regress-eicar.dll \) -delete 2>/dev/null
    [ -n "$KEEP" ] && return
    local p; for p in "$1/apps" "$1/tmp" "$1/home/Library/Application Support/DAISY/Games" "$1/home/Library/Audio" "$1/input"; do
        case "$p" in "$WORK"/items/*|"$WORK"/controls/*) rm -rf "$p";; esac
    done
}

# ---- the inputs ----
while IFS=$'\t' read -r cat p exp re ct rt sc origin oa; do
    [ "$re" = - ] && re=""; [ "$sc" = - ] && sc=""; [ "$oa" = - ] && oa=""
    case "$p" in GEN:eicar:*) name="$cat/(EICAR control)";; GEN:*) name="$cat/(${p#GEN:} control)";; *) name="$cat/$(basename "$p")";; esac
    [ -n "$oa" ] && [ "$oa" != "$ARCH" ] && { say SKIP "$name" 0 "only for $oa"; continue; }
    id=$(printf '%s' "$name" | tr -c 'A-Za-z0-9._-' '_'); IT="$WORK/items/$id"
    mkdir -p "$IT/home/Library/Application Support/DAISY" "$IT/apps" "$IT/tmp"
    # one copy of DAISY's kit serves every sandbox (convert.sh syncs it into $HOME's DAISY folder each run)
    [ -e "$IT/home/Library/Application Support/DAISY/kit" ] || ln -s "$WORK/kit" "$IT/home/Library/Application Support/DAISY/kit"
    freeg=$(df -k "$WORK" | awk 'NR == 2 {print int($4 / 1048576)}')
    [ "${freeg:-0}" -ge "${REGRESS_MIN_FREE_GB:-30}" ] || { say UNKNOWN "$name" 0 "not started: ${freeg} GB free on the work disk"; continue; }
    input="$p"
    if [ "$origin" = control ]; then
        input=$(make_control "$p" "$IT/input")
        [ -n "$input" ] || { say UNKNOWN "$name" 0 "the control could not be made (copy of ${p#GEN:eicar:})"; continue; }
    fi
    : > "$IT/start"; sleep 1   # crash reports, Player.log and plug-ins are judged newer than this
    # TMPDIR too: DAISY.app gets a per-user one from launchd; without it, tools' temporary copies (an unpacked archive,
    # the EICAR control's copy) would go to /tmp, outside the sandbox
    E=(HOME="$IT/home" PATH="$PATH0" USER="$(id -un)" LOGNAME="$(id -un)" LANG=en_US.UTF-8 DAISY_APPS="$IT/apps" DAISY_TMP="$IT/tmp" TMPDIR="$IT/tmp/")
    [ -n "$DAISY_ARCH" ] && E+=(DAISY_ARCH="$DAISY_ARCH")
    [ -f "$sc" ] && while IFS= read -r n; do E+=("$n"); done < <(grep -E '^env[[:space:]]' "$sc" | sed -E 's/^env[[:space:]]+//')
    bounded "$ct" "$IT/convert.log" /usr/bin/env -i "${E[@]}" /bin/bash "$CONV" "$input"
    cs=$BS; last=$(grep -E '^(DONE |FAILED: )' "$IT/convert.log" | tail -1)
    [ "${BO:-0}" -gt 0 ] && echo "note: $name: the conversion left ${BO} process(es) running (stopped; $IT/convert.log)"
    if [ "$BT" = 1 ]; then say FAIL "$name" "$cs" "conversion did not finish in ${ct}s (killed)"; clean_item "$IT"; continue; fi
    if [ "$exp" = stop ]; then
        case "$last" in
        "FAILED: "*) if printf '%s\n' "${last#FAILED: }" | grep -Eq -- "$re"; then say STOP-BY-NAME "$name" "$cs" "${last#FAILED: }"
                     else say FAIL "$name" "$cs" "stopped, but not for /$re/: ${last#FAILED: }"; fi;;
        "DONE "*) say FAIL "$name" "$cs" "a control converted (it must stop by name): ${last#DONE }";;
        *) say FAIL "$name" "$cs" "convert.sh ended $BRC with no DONE or FAILED line";;
        esac
        clean_item "$IT"; continue
    fi
    case "$last" in
    "FAILED: "*) say FAIL "$name" "$cs" "stopped: ${last#FAILED: }"; clean_item "$IT"; continue;;
    "DONE "*) ;;
    *) say FAIL "$name" "$cs" "convert.sh ended $BRC with no DONE or FAILED line"; clean_item "$IT"; continue;;
    esac
    F=""; U=""; N=""; P=0
    if [ "$cat" = plugin ]; then check_plugins "$IT"
    else
        app="${last#DONE }"
        if [ -d "$app" ]; then check_program "$IT" "$cat" "$app" "$sc"; else F="; DONE names $app, which is not there"; fi
    fi
    if [ -n "$F" ]; then say FAIL "$name" "$cs" "${F#; }${U:+ | unknown: ${U#; }}"
    elif [ -n "$U" ]; then say UNKNOWN "$name" "$cs" "${U#; }${N:+ | ${N#; }}"
    elif [ "$P" -eq 0 ]; then say UNKNOWN "$name" "$cs" "no positive evidence (no frame, no evidence line matched, no checker ok): ${N#; }"
    else say PASS "$name" "$cs" "${N#; }"; fi
    clean_item "$IT"
done < "$PLAN"

# ---- the suites, from this checkout ----
run_suite() {   # run_suite <name> <secs> <command...>, in its own folder
    local n="$1" secs="$2" S="$WORK/suites/$1"; shift 2
    mkdir -p "$S/tmp"
    bounded "$secs" "$S/out.log" /usr/bin/env TMPDIR="$S/tmp/" DAISY_PY="$APY" /bin/sh -c 'cd "$0" && exec "$@"' "$S" "$@"   # in this shell (the trap)
    echo "$BRC $BT $BS" > "$S/rc"
    if [ "$BT" = 1 ]; then say FAIL "suite/$n" "$BS" "did not finish in ${secs}s (killed)"
    elif [ "$BRC" != 0 ]; then say FAIL "suite/$n" "$BS" "exit $BRC: $({ grep -E 'FAIL|BAD|rror' "$S/out.log" || tail -1 "$S/out.log"; } | head -1 | cut -c1-100)$([ -s "$S/out.log" ] || echo '(no output at all)')"
    elif grep -qE '^ *FAIL' "$S/out.log"; then say FAIL "suite/$n" "$BS" "exit 0 with a FAIL line: $(grep -m1 -E '^ *FAIL' "$S/out.log" | cut -c1-100)"
    elif grep -q '^UNKNOWN' "$S/out.log"; then say UNKNOWN "suite/$n" "$BS" "$(grep -m1 '^UNKNOWN' "$S/out.log" | cut -c1-100)"
    elif ! grep -qE "$SUITE_PASS" "$S/out.log"; then say UNKNOWN "suite/$n" "$BS" "exit 0 but no pass line: $(tail -1 "$S/out.log" | cut -c1-80)"
    else say PASS "suite/$n" "$BS" "$(grep -E "$SUITE_PASS" "$S/out.log" | tail -1 | cut -c1-100)"; fi
}
# a suite's own pass line: a summary with 0 failed, "all passed", a PASS line, the Java test's SWING OK
SUITE_PASS='(^|[^0-9])0 (of [0-9]+ )?failed|all passed|(^|[^A-Za-z-])PASS([^A-Za-z]|$)|^SWING OK'
if [ -n "$SUITES" ]; then
    while IFS=$'\t' read -r n st; do
        case "$st" in UNKNOWN*) say UNKNOWN "suite/$n" 0 "${st#UNKNOWN: }"; continue;; SKIP*) say SKIP "suite/$n" 0 "${st#SKIP: }"; continue;; esac
        freeg=$(df -k "$WORK" | awk 'NR == 2 {print int($4 / 1048576)}')
        [ "${freeg:-0}" -ge "${REGRESS_MIN_FREE_GB:-30}" ] || { say UNKNOWN "suite/$n" 0 "not started: ${freeg} GB free on the work disk"; continue; }
        case "$n" in
        selftest-*) run_suite "$n" 900 "$APY" -I -B "$KIT/tools/${n#selftest-}.py" --selftest;;
        linux) run_suite linux 1800 /bin/sh "$H/tests/linux/build.sh" "$WORK/suites/linux/w";;
        java) run_suite java 1800 /bin/sh "$H/tests/java/build.sh" "$WORK/suites/java/w";;
        unity-*) run_suite "$n" 600 /bin/bash "$H/tests/unity/${n#unity-}_test.sh";;
        a64-glibc-proof) run_suite "$n" 7200 /bin/bash "$H/tests/linux-a64/glibc/proof.sh" "$WORK/suites/$n/w" "$ARCH";;
        i386-glibc-proof) run_suite "$n" 7200 /bin/sh "$H/tests/linux/dyn32/proof.sh" "$WORK/suites/$n/w";;
        arm32-glibc-proof) run_suite "$n" 7200 /bin/bash "$H/tests/linux-arm32/proof.sh" "$WORK/suites/$n/w" "$ARCH" all;;
        glift-*-glibc-proof) m=${n#glift-}; m=${m%-glibc-proof}
            run_suite "$n" 7200 /bin/bash "$H/tests/linux-glift/glibc/proof.sh" "$m" dynamic "$WORK/suites/$n/w" "$ARCH";;
        m32smoke) run_suite "$n" 3600 /bin/bash "$H/tests/m32smoke/run.sh" --windowed "$WORK/suites/$n/w";;
        swingapp) run_suite "$n" 3600 /bin/bash "$H/tests/java/swingapp.sh" "$APP" "$WORK/suites/$n/w";;
        gdxgame) run_suite "$n" 3600 /bin/bash "$H/tests/java/gdxgame.sh" "$APP" "$WORK/suites/$n/w";;
        esac
    done < <(suite_list)
fi

[ -n "$FINAL" ] && final_check say

# ---- every category needs a control that stopped by name ----
for cat in $(cut -f1 "$PLAN" | sort -u); do
    awk -F'\t' -v c="$cat/" 'index($2, c) == 1 && $1 == "STOP-BY-NAME"' "$RES" | grep -q . \
      || say FAIL "$cat/(controls)" 0 "no input in this category stopped by name: a harness that passes everything would pass here"
done

# ---- summary: every check, one line each, then the counts per category ----
echo; echo "DAISY regression on $HOSTARCH ($(sw_vers -productVersion 2>/dev/null)), converting for $ARCH, checkout $(git -C "$H" rev-parse --short HEAD 2>/dev/null)"
printf '%-13s %-48s %s\n' RESULT CHECK WHY
awk -F'\t' '{ printf "%-13s %-48s %s\n", $1, $2, substr($4, 1, 110) }' "$RES" | sort -k2
echo
printf '%-12s %5s %5s %13s %8s %5s\n' category PASS FAIL STOP-BY-NAME UNKNOWN SKIP
awk -F'\t' '{ split($2, a, "/"); c = a[1]; cats[c] = 1; n[c, $1]++ }
    END { for (c in cats) printf "%-12s %5d %5d %13d %8d %5d\n", c, n[c, "PASS"], n[c, "FAIL"], n[c, "STOP-BY-NAME"], n[c, "UNKNOWN"], n[c, "SKIP"] }' "$RES" | sort
nf=$(grep -c '^FAIL' "$RES"); nu=$(grep -c '^UNKNOWN' "$RES")
[ "$nf" -gt 0 ] && { echo; echo "FAILED:"; grep '^FAIL' "$RES" | cut -f2,4 | sed 's/^/  /'; }
[ "$nu" -gt 0 ] && { echo; echo "UNKNOWN:"; grep '^UNKNOWN' "$RES" | cut -f2,4 | sed 's/^/  /'; }
echo; echo "results: $RES (per-input logs in $WORK/items)"
[ "$nf" -gt 0 ] && exit 1
[ "$nu" -gt 0 ] && exit 2
exit 0
