#!/bin/bash
# tools/m64_rtapp.sh <app copy> <work dir>: an Intel Mac app built on a language runtime, made native in place
# (docs/MAC64.md, batch 6). app/convert.sh and tests/mac64 run it on a copy of the app.
#   1. tools/rt_swap.py swap: Electron, a bundled Java runtime, self-contained .NET or a Node helper becomes its arm64
#      build of the same version; the app's scripts, bytecode and assemblies stay;
#   2. each x86-64 library left (the app's .node modules, JNI libraries: loaded by the runtime) is rewritten with
#      tools/build_m64.py --library and put back where it was, its images (<name>.img) and libdaisycxx beside it;
#   3. each x86-64 program left (a jpackage or .NET launcher, a helper) is rewritten as a program, its images in the
#      Resources beside it (<name>.m64.img). A main program that cannot be rewritten fails the app; a helper warns.
# Progress lines go to stdout (STAGE ...), details to stderr. PY names the Python to use.
set -u
APP=${1:?app copy}; W=${2:?work dir}; PY=${PY:-python3}
T=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$W"
# the Python that lifts needs capstone. DAISY.app's own has it in its isolated (-I) path; a Mac's python3 with
# capstone installed for the user (pip3 install --user) has it only outside -I, where every lift would fail
if "$PY" -I -c 'import capstone' 2>/dev/null; then BPY=("$PY" -I -B)
elif "$PY" -c 'import capstone' 2>/dev/null; then BPY=("$PY" -B); echo "m64_rtapp: capstone is in $PY's user site only: builds run without -I" >&2
else echo "m64_rtapp: $PY has no capstone (pip3 install capstone, or set PY to DAISY.app's python): nothing can be rewritten" >&2; exit 1; fi
"$PY" -I -B "$T/rt_swap.py" swap "$APP" > "$W/rt.json" || { echo "m64_rtapp: the runtime could not be replaced" >&2; exit 1; }
# rt.json read once whole before anything uses it (rt_swap.py's swap() answer: swapped, libraries, programs, args):
# a broken one made every list below empty (a process substitution's failure is not seen) and the app came out
# with its Intel launcher and exit 0
"$PY" -I -c 'import json,sys; d=json.load(open(sys.argv[1])); assert isinstance(d.get("args", {}), dict); [list(d[k]) for k in ("swapped", "libraries", "programs")]' "$W/rt.json" \
    || { echo "m64_rtapp: rt_swap.py's answer ($W/rt.json) is not what it should be" >&2; exit 1; }
list() { "$PY" -I -c 'import json,sys; [print(x) for x in json.load(open(sys.argv[1]))[sys.argv[2]]]' "$W/rt.json" "$1"; }
list swapped | sed 's/^/STAGE /'
main=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$APP/Contents/Info.plist" 2>/dev/null)
k=0; bad=0
while IFS= read -r f; do
    [ -n "$f" ] || continue
    k=$((k + 1)); bn=$(basename "$f"); echo "STAGE Rewriting $bn for Apple silicon"
    if MACOSX_DEPLOYMENT_TARGET=11.0 "${BPY[@]}" "$T/build_m64.py" "$f" "$W/l$k" --library >&2; then
        cp "$W/l$k/$bn" "$f" || bad=1
        for g in "$W/l$k/$bn".img "$W/l$k/$bn".[0-9]*.img "$W/l$k/libdaisycxx.dylib"; do [ -f "$g" ] && cp "$g" "$(dirname "$f")/"; done
    else echo "WARNING: $bn (a native library of the app's) could not be rewritten" >&2; echo "WARNING: $bn could not be rewritten"; fi
    rm -rf "$W/l$k"
done < <(list libraries)
while IFS= read -r f; do
    [ -n "$f" ] || continue
    k=$((k + 1)); hn=$(basename "$f"); echo "STAGE Rewriting $hn for Apple silicon"
    # what rt_swap.py says this program's rewrite needs ("args"): a packed Node's V8 kept off its JIT, a Xamarin.Mac
    # launcher's Mono sent on to the arm64 one and its functions offered to Mono by name
    xa=(); while IFS= read -r e; do [ -n "$e" ] && xa+=("$e"); done < <("$PY" -I -c 'import json,sys; [print(x) for x in json.load(open(sys.argv[1]))["args"].get(sys.argv[2], [])]' "$W/rt.json" "$f")
    if MACOSX_DEPLOYMENT_TARGET=11.0 "${BPY[@]}" "$T/build_m64.py" "$f" "$W/p$k" ${xa[@]+"${xa[@]}"} >&2; then
        hr="$(dirname "$f")/../Resources"; mkdir -p "$hr" && cp "$W/p$k/program" "$f" && cp "$W/p$k/program.img" "$hr/$hn.m64.img" || bad=1
        for g in "$W/p$k"/program.[0-9]*.img; do [ -f "$g" ] && cp "$g" "$hr/$hn.m64.${g##*/program.}"; done
        if [ -f "$W/p$k/libdaisycxx.dylib" ]; then mkdir -p "$(dirname "$f")/../Frameworks"; cp "$W/p$k/libdaisycxx.dylib" "$(dirname "$f")/../Frameworks/"; fi
    elif [ "$hn" = "$main" ] && [ "$(dirname "$f")" = "$APP/Contents/MacOS" ]; then
        echo "m64_rtapp: the app's main program $hn could not be rewritten" >&2; exit 1
    else echo "WARNING: $hn (a helper program in the app) could not be rewritten: the app runs without it"; fi
    rm -rf "$W/p$k"
done < <(list programs)
[ $bad = 0 ] || { echo "m64_rtapp: a rewritten file could not be put in place" >&2; exit 1; }
# the app's own program must run on Apple silicon now (the swapped runtime's, or the rewrite's)
# (a launcher script is no Mach-O: lipo answers nothing for it, and it is not judged)
if [ -n "$main" ] && [ -f "$APP/Contents/MacOS/$main" ] && ma=$(lipo -archs "$APP/Contents/MacOS/$main" 2>/dev/null) && ! grep -qw arm64 <<<"$ma"; then
    echo "m64_rtapp: the app's main program $main is still not an Apple silicon program" >&2; exit 1
fi
exit 0
