#!/bin/sh
# the mipsel (o32) probe (mlprobe.c), fixed-address, into the folder given (default: prebuilt/ beside this file, which
# the selftest uses when this Mac has no compiler for the target). Needs a clang with the mips target and ld.lld
# (DAISY_LLVM: its folder; default Homebrew's llvm).
# -G0: no $gp-relative small data (this program has no start-up code to set $gp)
set -e
here=$(cd "$(dirname "$0")" && pwd); out=${1:-$here/prebuilt}; mkdir -p "$out"
llvm=${DAISY_LLVM:-/opt/homebrew/opt/llvm}
cc="$llvm/bin/clang --target=mipsel-linux-gnu -march=mips32r2 -mabi=32 -mfpxx -nostdlib -ffreestanding -fno-stack-protector -O2 -fuse-ld=lld"
$cc -static -fno-pic -mno-abicalls -G0 "$here/mlprobe.c" -o "$out/mlprobe"
