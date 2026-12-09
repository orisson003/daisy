#!/bin/sh
# the mips64el probe (mpprobe.c): position-independent code linked at a fixed address (the program moves with its GOT;
# a static-pie with no C library has nothing to apply MIPS's REL relocations and local GOT, which glibc's own start-up
# does - tests/linux-glift/glibc proves that one), into the folder given (default: prebuilt/
# beside this file, which the selftest uses when this Mac has no compiler for the target). Needs a clang with the
# mips target and ld.lld (DAISY_LLVM: its folder; default Homebrew's llvm).
set -e
here=$(cd "$(dirname "$0")" && pwd); out=${1:-$here/prebuilt}; mkdir -p "$out"
llvm=${DAISY_LLVM:-/opt/homebrew/opt/llvm}
cc="$llvm/bin/clang --target=mips64el-linux-gnuabi64 -march=mips64r2 -mabi=64 -nostdlib -ffreestanding -fno-stack-protector -O2 -fuse-ld=lld"
$cc -static -fpic -no-pie "$here/mpprobe.c" -o "$out/mpprobe"
