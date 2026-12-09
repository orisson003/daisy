#!/bin/sh
# tests/linux-arm32/proof.sh [work folder] [arm64|x86_64] [static|glibc|all]: the 32-bit ARM proofs, one command, from
# the worktree (docs/LINUX.md 8d).
#   static  the probe (a32probe.c, no C library) as Thumb-2 and as A32, from prebuilt/ (DAISY_ARM_REBUILD=1 rebuilds them
#           with build.sh: clang's armv7 target and ld.lld), lifted, run, compared with a32probe.expect, exit 42. Small.
#   glibc   dyn/prog.c (printf, malloc, libm, four pthreads with TLS and a mutex) linked against Debian's armhf libc and
#           libm (dyn/prebuilt/dynarm; DAISY_ARM_REBUILD=1 relinks it against the kit), placed with ld.so, libc and libm
#           from the pinned armhf userland kit (tools/elf2mac.py USERLAND_ARMHF, fetched once, SHA-256 checked), every unit
#           lifted (about 380,000 instructions: libc alone is 307,596 in 99,888 blocks) and compiled, run, compared
#           with dyn/want.txt (what Linux prints), exit 42. It takes minutes and about a gigabyte of memory.
# DAISY_PY: the Python with capstone (3.9 or newer; default python3). Stops first when the machine is short of memory
# (swap over 85% used, or under 10% free). x86_64 on Apple silicon runs under Rosetta (the Intel slice's check only).
set -e
here=$(cd "$(dirname "$0")" && pwd); top=$(cd "$here/../.." && pwd)
work=${1:-$top/build/arm32-proof}; arch=${2:-$(uname -m)}; what=${3:-all}; PY=${DAISY_PY:-python3}
mkdir -p "$work"; work=$(cd "$work" && pwd)
bash "$top/tools/preflight.sh" "$top" "$work" capstone $( [ "${DAISY_ARM_REBUILD:-0}" = 1 ] && echo lld ) || exit 1   # an absolute, fresh work folder (logs stay in it), bash, disk, capstone; lld only to rebuild
sw=$(sysctl -n vm.swapusage | awk '{gsub("M","",$3); gsub("M","",$6); if ($3 > 0) printf "%d", 100 * $6 / $3; else print 0}')
fr=$(memory_pressure | awk -F': ' '/free percentage/ {gsub("%","",$2); print $2}')
echo "proof: swap ${sw}% used, ${fr}% free; python $("$PY" -c 'import sys; print(sys.version.split()[0])'); arch $arch; $what"
if [ "${sw:-0}" -gt 85 ] || [ "${fr:-100}" -lt 10 ]; then echo "proof: STOP - the machine is short of memory"; exit 2; fi
cd "$top"
export DAISY_LIFT_CACHE="${DAISY_LIFT_CACHE:-$work/cache}" DAISY_LINUX_KIT_ARM="${DAISY_LINUX_KIT_ARM:-$work/kit}"
runner() { if [ "$arch" = x86_64 ] && [ "$(uname -m)" = arm64 ]; then echo "arch -x86_64"; fi; }
fail=0
if [ "$what" = static ] || [ "$what" = all ]; then
    pre="$here/prebuilt"
    if [ "${DAISY_ARM_REBUILD:-0}" = 1 ]; then pre="$work/probe"; mkdir -p "$pre"; sh "$here/build.sh" "$pre"; fi
    for v in thumb arm; do
        nice -n 10 "$PY" -B tools/elf2mac.py build "$pre/a32probe-$v" "$work/static-$v" --name a32probe --arch "$arch" \
            > "$work/static-$v.log" 2>&1 || { tail -20 "$work/static-$v.log"; echo "proof: FAIL (build a32probe-$v)"; fail=1; continue; }
        grep -E "instructions|PROBLEM" "$work/static-$v.log" | head -4
        set +e; $(runner) "$work/static-$v/a32probe" > "$work/static-$v.out" 2> "$work/static-$v.err"; rc=$?; set -e
        if [ $rc = 42 ] && cmp -s "$here/a32probe.expect" "$work/static-$v.out"; then echo "proof: PASS a32probe-$v ($arch, exit 42)"
        else echo "proof: FAIL a32probe-$v ($arch, exit $rc)"; diff "$here/a32probe.expect" "$work/static-$v.out"; tail -5 "$work/static-$v.err"; fail=1; fi
    done
fi
if [ "$what" = glibc ] || [ "$what" = all ]; then
    kit=$(nice -n 10 "$PY" -B -c "import sys; sys.path.insert(0, 'tools'); import elf2mac; print(elf2mac.arm_kit('$DAISY_LINUX_KIT_ARM'))" | tail -1)
    pkg="$work/pkg"; mkdir -p "$pkg/usr/bin"
    if [ "${DAISY_ARM_REBUILD:-0}" = 1 ]; then
        L="$kit/usr/lib/arm-linux-gnueabihf"
        clang --target=armv7a-linux-gnueabihf -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard -mthumb -O1 -fno-pic \
            -fno-stack-protector -nostdlib -c "$here/dyn/prog.c" -o "$work/prog.o"
        ld.lld -no-pie --dynamic-linker /lib/ld-linux-armhf.so.3 -o "$pkg/usr/bin/dynarm" "$work/prog.o" "$L/libc.so.6" "$L/libm.so.6" "$L/ld-linux-armhf.so.3"
    else cp "$here/dyn/prebuilt/dynarm" "$pkg/usr/bin/dynarm"; fi
    t0=$(date +%s)
    nice -n 10 "$PY" -B tools/elf2mac.py build "$pkg/usr/bin/dynarm" "$work/glibc" --name dynarm --arch "$arch" --root "$pkg" --kit "$kit" \
        > "$work/glibc.log" 2>&1 || { tail -30 "$work/glibc.log"; echo "proof: FAIL (glibc build, $work/glibc.log)"; exit 1; }
    grep -E "^linked|instructions|PROBLEM|^built" "$work/glibc.log" | head -12; echo "build $(( $(date +%s) - t0 )) s"
    set +e; (cd "$pkg" && $(runner) "$work/glibc/dynarm" first-arg) > "$work/glibc.out" 2> "$work/glibc.err"; rc=$?; set -e
    if [ $rc = 42 ] && cmp -s "$here/dyn/want.txt" "$work/glibc.out"; then echo "proof: PASS glibc ($arch, exit 42: libc, libm, pthreads match Linux)"
    else echo "proof: FAIL glibc ($arch, exit $rc)"; diff "$here/dyn/want.txt" "$work/glibc.out"; tail -20 "$work/glibc.err"; fail=1; fi
fi
exit $fail
