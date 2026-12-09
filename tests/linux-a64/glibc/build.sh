#!/bin/sh
# tests/linux-a64/glibc: gprog and libgplug.so for aarch64 Linux against the sysroot given (Debian 13's libc6-dev,
# libgcc-14-dev, linux-libc-dev and the arm64 userland kit unpacked: tools/elf2mac.py a64_sysroot), into <out>/usr/bin
set -e
here=$(cd "$(dirname "$0")" && pwd); root=$1; out=$2; mkdir -p "$out/usr/bin" "$out/usr/lib"
cc="clang --target=aarch64-linux-gnu --sysroot=$root -fuse-ld=lld -O2"
$cc -fPIC -shared -Wl,-soname,libgplug.so "$here/gplug.c" -o "$out/usr/lib/libgplug.so"
$cc -pthread "$here/gprog.c" -lm -ldl -o "$out/usr/bin/gprog"
