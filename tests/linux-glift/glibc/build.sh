#!/bin/sh
# tests/linux-glift/glibc/build.sh <riscv64|ppc64le|mips64el|mipsel> <sysroot> <out>: gprog (dynamic), libgplug.so and gprog-static
# for that machine against the sysroot given (Debian 13's libc6-dev, libgcc-14-dev, linux-libc-dev and the userland
# kit unpacked: tools/elf2mac.py glift_sysroot), into <out>/usr/bin and <out>/usr/lib. Needs a clang with the
# machine's target and ld.lld (DAISY_LLVM: its folder; default Homebrew's llvm).
set -e
here=$(cd "$(dirname "$0")" && pwd); mach=$1; root=$2; out=$3; mkdir -p "$out/usr/bin" "$out/usr/lib"
llvm=${DAISY_LLVM:-/opt/homebrew/opt/llvm}
case "$mach" in
    riscv64) tgt="--target=riscv64-linux-gnu -march=rv64gc";;
    ppc64le) tgt="--target=powerpc64le-linux-gnu -mcpu=power8";;
    mips64el) tgt="--target=mips64el-linux-gnuabi64 -march=mips64r2 -mabi=64 -Wl,-z,execstack";;   # glibc 2.36 crti.o has no GNU-stack note
    mipsel) tgt="--target=mipsel-linux-gnu -march=mips32r2 -mabi=32 -mfpxx -Wl,-z,execstack";;   # o32, Debian 12's mipsel
    *) echo "build.sh: riscv64, ppc64le, mips64el or mipsel" >&2; exit 2;;
esac
cc="$llvm/bin/clang $tgt --sysroot=$root -fuse-ld=lld -O2"
$cc -fPIC -shared -Wl,-soname,libgplug.so "$here/gplug.c" -o "$out/usr/lib/libgplug.so"
$cc -pthread "$here/gprog.c" -lm -ldl -o "$out/usr/bin/gprog"
$cc -static -DGLIFT_STATIC -pthread "$here/gprog.c" "$here/gplug.c" -lm -o "$out/usr/bin/gprog-static"
