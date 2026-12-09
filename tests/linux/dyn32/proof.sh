#!/bin/sh
# tests/linux/dyn32/proof.sh <work folder> [prebuilt dyn32]: the i386 glibc proof (docs/LINUX.md 8b). prog.c is linked
# against Debian's i386 libc.so.6/libm.so.6 (the userland kit elf2mac pins; fetched into the work folder when absent),
# lifted with ld.so and libc by elf2mac, run, and its output compared with want.txt (Linux's) and exit status 42.
# A prebuilt dyn32 (linked on another Mac) skips the compile, so a Mac without ld.lld can run the proof.
set -e
W="${1:?work folder}"; D="$(cd "$(dirname "$0")/../../.." && pwd)"; PY="${DAISY_PY:-python3}"
HA=x86_64; [ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ] && HA=arm64
mkdir -p "$W/pkg/usr/bin"; W="$(cd "$W" && pwd)"
bash "$D/tools/preflight.sh" "$D" "$W" capstone $( [ -z "${2:-}" ] && echo lld ) || exit 1   # an absolute, fresh work folder (logs stay in it), bash, disk, capstone; lld unless a prebuilt dyn32 is given
export DAISY_LINUX_KIT32="${DAISY_LINUX_KIT32:-$W/kit32}" DAISY_LIFT_CACHE="${DAISY_LIFT_CACHE:-$W/liftcache}"
"$PY" -I -B -c "import sys; sys.path.insert(0, '$D/tools'); import elf2mac as E; print(E.userland_kit(pkgs=E.USERLAND32))"
K="$DAISY_LINUX_KIT32/usr/lib/i386-linux-gnu"
if [ -n "$2" ]; then cp "$2" "$W/pkg/usr/bin/dyn32"
else
    clang -target i386-unknown-linux-gnu -O1 -fno-pic -fno-stack-protector -nostdlib -c "$D/tests/linux/dyn32/prog.c" -o "$W/prog.o"
    ld.lld -no-pie --dynamic-linker /lib/ld-linux.so.2 -o "$W/pkg/usr/bin/dyn32" "$W/prog.o" "$K/libc.so.6" "$K/libm.so.6" "$K/ld-linux.so.2"
fi
t0=$(date +%s)
"$PY" -I -B "$D/tools/elf2mac.py" build "$W/pkg/usr/bin/dyn32" "$W/mac" --name dyn32 --root "$W/pkg" --kit "$DAISY_LINUX_KIT32" --arch "$HA" > "$W/build.txt" 2>&1 \
    || { tail -20 "$W/build.txt"; echo "FAIL dyn32 build"; exit 1; }
grep -E "linked|not lifted|PROBLEM|instructions" "$W/build.txt" | head -20; echo "build $(( $(date +%s) - t0 )) s"
set +e; "$W/mac/dyn32" first-arg > "$W/out.txt" 2> "$W/err.txt"; st=$?; set -e
cat "$W/out.txt"; cat "$W/err.txt"; echo "exit $st"
if [ "$st" = 42 ] && cmp -s "$W/out.txt" "$D/tests/linux/dyn32/want.txt"; then echo "PASS dyn32 (libc, libm, pthreads: output matches Linux's)"
else diff "$D/tests/linux/dyn32/want.txt" "$W/out.txt"; echo "FAIL dyn32"; exit 1; fi
