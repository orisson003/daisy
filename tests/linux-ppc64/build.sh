#!/bin/sh
# the powerpc64le-linux-gnu probe (ppprobe.c), fixed-address and position-independent, into the folder given (default: prebuilt/ beside
# this file, which the selftest uses when this Mac has no compiler for the target). Needs a clang with the target and
# ld.lld (DAISY_LLVM: its folder; default Homebrew's llvm).
set -e
here=$(cd "$(dirname "$0")" && pwd); out=${1:-$here/prebuilt}; mkdir -p "$out"
llvm=${DAISY_LLVM:-/opt/homebrew/opt/llvm}
cc="$llvm/bin/clang --target=powerpc64le-linux-gnu -mcpu=power8 -maltivec -mvsx -nostdlib -ffreestanding -fno-stack-protector -O2 -fuse-ld=lld"
$cc -static -fno-pic "$here/ppprobe.c" -o "$out/ppprobe"
$cc -static-pie -fpie -Wl,--no-dynamic-linker "$here/ppprobe.c" -o "$out/ppprobe-pie"
