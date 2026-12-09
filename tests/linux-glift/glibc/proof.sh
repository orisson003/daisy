#!/bin/sh
# tests/linux-glift/glibc/proof.sh <riscv64|ppc64le|mips64el|mipsel> [static|dynamic] [work folder] [arm64|x86_64]: the glibc proof of
# the riscv64 or ppc64le route, one command, from the worktree (the arm64 one is tests/linux-a64/glibc/proof.sh).
#   static   prebuilt/<machine>/gprog-static: glibc linked into the program, one unit (riscv64 about 110,000
#            instructions, ppc64le about 180,000: minutes, under a gigabyte)
#   dynamic  prebuilt/<machine>/gprog and libgplug.so with Debian's ld.so, libc and libm from the pinned userland kit
#            (tools/elf2mac.py USERLAND_RV64 / USERLAND_PPC64, fetched once and SHA-256 checked), ld.so relocating at
#            run time as on Linux (several hundred thousand instructions: longer, about a gigabyte)
# Runs the result and compares its output with gprog-<machine>.expect (exit status 5). Prints PASS, or FAIL with the
# diff. DAISY_PY: the Python to run the tools with (3.9 or newer; default python3); DAISY_REBUILD=1 rebuilds the
# programs first (build.sh, which needs a clang with the target). One compile job, niced; stops first when the
# machine is short of memory (swap over 85% used, or under 10% free).
set -e
here=$(cd "$(dirname "$0")" && pwd); top=$(cd "$here/../../.." && pwd)
mach=${1:?riscv64, ppc64le, mips64el or mipsel}; kind=${2:-static}
case "$mach" in riscv64|ppc64le|mips64el|mipsel) ;; *) echo "proof: riscv64, ppc64le, mips64el or mipsel" >&2; exit 2;; esac
case "$kind" in static|dynamic) ;; *) echo "proof: static or dynamic" >&2; exit 2;; esac
work=${3:-$top/build/glift-$mach-$kind-proof}; arch=${4:-$(uname -m)}; PY=${DAISY_PY:-python3}
mkdir -p "$work"; work=$(cd "$work" && pwd)
bash "$top/tools/preflight.sh" "$top" "$work" || exit 1   # an absolute, fresh work folder (logs stay in it), bash, disk
sw=$(sysctl -n vm.swapusage | awk '{gsub("M","",$3); gsub("M","",$6); if ($3 > 0) printf "%d", 100 * $6 / $3; else print 0}')
fr=$(memory_pressure | awk -F': ' '/free percentage/ {gsub("%","",$2); print $2}')
echo "proof: $mach $kind; swap ${sw}% used, ${fr}% free; python $("$PY" -c 'import sys; print(sys.version.split()[0])'); arch $arch"
# which lifter this run uses: the interpreter's path and the front end's sources (a proof of an old tree reads as a new one otherwise)
echo "proof: $("$PY" -c 'import sys; print(sys.executable)'); lifter $(cat "$top"/tools/glift/*.py "$top"/tools/elf2mac.py | shasum | cut -c1-12)"
if [ "${sw:-0}" -gt 85 ] || [ "${fr:-100}" -lt 10 ]; then echo "proof: STOP - the machine is short of memory"; exit 2; fi
cd "$top"
export DAISY_JOBS=${DAISY_JOBS:-1} DAISY_LIFT_CACHE="$work/cache"
pkg="$work/pkg"; mkdir -p "$pkg/usr/bin" "$pkg/usr/lib"
if [ "${DAISY_REBUILD:-0}" = 1 ]; then
    root=$(nice -n 10 "$PY" -B -c "import sys; sys.path.insert(0, 'tools'); import elf2mac; print(elf2mac.glift_sysroot('$mach', '$work/sysroot'))" | tail -1)
    nice -n 10 sh "$here/build.sh" "$mach" "$root" "$pkg"
else
    cp "$here/prebuilt/$mach/gprog" "$here/prebuilt/$mach/gprog-static" "$pkg/usr/bin/"; cp "$here/prebuilt/$mach/libgplug.so" "$pkg/usr/lib/"
fi
prog=gprog; extra=""
# a rerun must never report the last run: clear its results first
rm -rf "$work/out" "$work/run.out" "$work/run.err" "$work/run.diff" "$work/build.log"
if [ "$kind" = static ]; then prog=gprog-static
else
    kit=$(nice -n 10 "$PY" -B -c "import sys; sys.path.insert(0, 'tools'); import elf2mac; print(elf2mac.userland_kit('$work/kit', mach='$mach'))" | tail -1)
    # -L too: a link to a folder this kit lacks (usr/lib64) tests false with -e, and ln then stopped every rerun under set -e
    { [ -e "$kit/lib" ] || [ -L "$kit/lib" ]; } || ln -s usr/lib "$kit/lib"; { [ -e "$kit/lib64" ] || [ -L "$kit/lib64" ]; } || ln -s usr/lib64 "$kit/lib64"
    extra="--root $pkg --kit $kit"
fi
nice -n 10 "$PY" -B tools/elf2mac.py build "$pkg/usr/bin/$prog" "$work/out" --name gprog --arch "$arch" $extra \
    > "$work/build.log" 2>&1 || { tail -30 "$work/build.log"; echo "proof: FAIL (build, $work/build.log)"; exit 1; }
grep -E "^linked|instructions|not lifted|PROBLEM|^built" "$work/build.log" | head -20
run="$work/out/gprog"; [ "$arch" = x86_64 ] && [ "$(uname -m)" = arm64 ] && run="arch -x86_64 $run"
set +e
(cd "$pkg" && $run) > "$work/run.out" 2> "$work/run.err"; rc=$?
set -e
if diff "$here/gprog-$mach.expect" "$work/run.out" > "$work/run.diff" && [ $rc = 5 ]; then echo "proof: PASS ($mach $kind, $arch, exit 5)"; exit 0; fi
echo "proof: FAIL ($mach $kind, $arch, exit $rc)"; cat "$work/run.diff"; tail -20 "$work/run.err"; exit 1
