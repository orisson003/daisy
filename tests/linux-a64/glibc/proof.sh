#!/bin/sh
# tests/linux-a64/glibc/proof.sh [work folder] [arm64|x86_64]: the arm64 glibc proof, one command, from the worktree.
# Fetches the pinned arm64 Debian userland once (tools/elf2mac.py USERLAND_A64, SHA-256 checked: ld.so, libc, libm,
# libgcc_s, libstdc++), takes the prebuilt test program (prebuilt/gprog and prebuilt/libgplug.so, built from gprog.c
# and gplug.c by build.sh; DAISY_A64_REBUILD=1 rebuilds them, which needs clang's aarch64 target and ld.lld), links them
# at build time with Debian's ld.so, libc and libm, lifts every unit (about 400,000 instructions: minutes, about a
# gigabyte), runs the result and compares its output with gprog.expect. Prints PASS, or FAIL with the diff.
# DAISY_PY: the Python to run the tools with (3.9 or newer; default python3). One compile job, niced. Stops first when
# the machine is short of memory (swap over 85% used, or under 10% free).
set -e
here=$(cd "$(dirname "$0")" && pwd); top=$(cd "$here/../../.." && pwd)
work=${1:-$top/build/a64-glibc-proof}; arch=${2:-$(uname -m)}; PY=${DAISY_PY:-python3}
mkdir -p "$work"; work=$(cd "$work" && pwd)
bash "$top/tools/preflight.sh" "$top" "$work" $( [ "${DAISY_A64_REBUILD:-0}" = 1 ] && echo lld ) || exit 1   # an absolute, fresh work folder (logs stay in it), bash, disk; lld only to rebuild
sw=$(sysctl -n vm.swapusage | awk '{gsub("M","",$3); gsub("M","",$6); if ($3 > 0) printf "%d", 100 * $6 / $3; else print 0}')
fr=$(memory_pressure | awk -F': ' '/free percentage/ {gsub("%","",$2); print $2}')
echo "proof: swap ${sw}% used, ${fr}% free; python $("$PY" -c 'import sys; print(sys.version.split()[0])'); arch $arch"
if [ "${sw:-0}" -gt 85 ] || [ "${fr:-100}" -lt 10 ]; then echo "proof: STOP - the machine is short of memory"; exit 2; fi
cd "$top"
export DAISY_JOBS=${DAISY_JOBS:-1} DAISY_LIFT_CACHE="$work/cache"
kit=$(nice -n 10 "$PY" -B -c "import sys; sys.path.insert(0, 'tools'); import elf2mac; print(elf2mac.userland_kit('$work/kit', mach='arm64'))" | tail -1)
[ -e "$kit/lib" ] || ln -s usr/lib "$kit/lib"
pkg="$work/pkg"; mkdir -p "$pkg/usr/bin" "$pkg/usr/lib"
if [ "${DAISY_A64_REBUILD:-0}" = 1 ]; then
    root=$(nice -n 10 "$PY" -B -c "import sys; sys.path.insert(0, 'tools'); import elf2mac; print(elf2mac.a64_sysroot('$work/sysroot'))" | tail -1)
    nice -n 10 sh "$here/build.sh" "$root" "$pkg"
else
    cp "$here/prebuilt/gprog" "$pkg/usr/bin/gprog"; cp "$here/prebuilt/libgplug.so" "$pkg/usr/lib/libgplug.so"
fi
nice -n 10 "$PY" -B tools/elf2mac.py build "$pkg/usr/bin/gprog" "$work/out" --name gprog --arch "$arch" \
    --root "$pkg" --kit "$kit" > "$work/build.log" 2>&1 || { tail -30 "$work/build.log"; echo "proof: FAIL (build, $work/build.log)"; exit 1; }
grep -E "^linked|instructions|PROBLEM|^built" "$work/build.log" | head -20
run="$work/out/gprog"; [ "$arch" = x86_64 ] && [ "$(uname -m)" = arm64 ] && run="arch -x86_64 $run"
set +e
(cd "$pkg" && $run) > "$work/run.out" 2> "$work/run.err"; rc=$?
set -e
if diff "$here/gprog.expect" "$work/run.out" > "$work/run.diff" && [ $rc = 5 ]; then echo "proof: PASS ($arch, exit 5)"; exit 0; fi
echo "proof: FAIL ($arch, exit $rc)"; cat "$work/run.diff"; tail -20 "$work/run.err"; exit 1
