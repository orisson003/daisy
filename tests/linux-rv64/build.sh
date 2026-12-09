#!/bin/sh
# the riscv64-linux-gnu probe (rvprobe.c), fixed-address and position-independent, into the folder given (default: prebuilt/ beside
# this file, which the selftest uses when this Mac has no compiler for the target). Needs a clang with the target and
# ld.lld (DAISY_LLVM: its folder; default Homebrew's llvm).
set -e
here=$(cd "$(dirname "$0")" && pwd); out=${1:-$here/prebuilt}; mkdir -p "$out"
llvm=${DAISY_LLVM:-/opt/homebrew/opt/llvm}
cc="$llvm/bin/clang --target=riscv64-linux-gnu -march=rv64gc_zba_zbb_zbs_zicond -mno-relax -Wl,--no-relax -nostdlib -ffreestanding -fno-stack-protector -O2 -fuse-ld=lld"
$cc -static -fno-pic "$here/rvprobe.c" -o "$out/rvprobe"
$cc -static-pie -fpie -Wl,--no-dynamic-linker "$here/rvprobe.c" -o "$out/rvprobe-pie"
