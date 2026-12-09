#!/bin/sh
# the arm64 Linux probe, fixed-address and position-independent, into the folder given (default: beside this file)
set -e
here=$(cd "$(dirname "$0")" && pwd); out=${1:-$here}
cc="clang --target=aarch64-linux-gnu -nostdlib -ffreestanding -fno-stack-protector -O2 -fuse-ld=lld"
$cc -static -fno-pic -no-pie "$here/a64probe.c" -o "$out/a64probe"
$cc -static-pie -fpie -Wl,--no-dynamic-linker "$here/a64probe.c" -o "$out/a64probe-pie"
$cc -static -fno-pic -no-pie "$here/sigprobe.c" -o "$out/sigprobe"
