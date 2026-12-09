#!/bin/sh
# tests/linux-arm32/build.sh [out folder]: the 32-bit ARM probe as Thumb-2 and as A32 (armv7 with VFPv3-D16, the
# hard-float ABI, static, no C library: clang + ld.lld, nothing from a Linux system), and a32probe.expect from the same
# source compiled for this Mac (-DHOST). Light: three small compiles.
set -e
here=$(cd "$(dirname "$0")" && pwd); out=${1:-$here}
arm="clang --target=armv7a-linux-gnueabihf -march=armv7ve -mfpu=vfpv3-d16 -mfloat-abi=hard -mtp=cp15 -nostdlib -ffreestanding
     -fno-stack-protector -fomit-frame-pointer -fno-strict-aliasing -fno-math-errno -ffp-contract=off -O2 -fuse-ld=lld -static -fno-pic -no-pie"
$arm -mthumb "$here/a32probe.c" -o "$out/a32probe-thumb"
$arm -marm "$here/a32probe.c" -o "$out/a32probe-arm"
clang -O2 -DHOST -fno-strict-aliasing -fno-math-errno -ffp-contract=off "$here/a32probe.c" -o "$out/a32probe-host"
set +e; "$out/a32probe-host" > "$out/a32probe.expect"; st=$?; set -e
[ "$st" = 42 ] || { echo "the host build exited $st, not 42"; exit 1; }
rm -f "$out/a32probe-host"
echo "built $out/a32probe-thumb $out/a32probe-arm $out/a32probe.expect"
