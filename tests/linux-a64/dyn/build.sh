#!/bin/sh
# tests/linux-a64/dyn into <out> (default: beside this file): the Linux program, its library, the link-only stub of
# the bridged library with its header under usr/include (the package's "/"), and the Mac dylib behind the bridge
set -e
here=$(cd "$(dirname "$0")" && pwd); out=${1:-$here/out}; mkdir -p "$out/usr/include"
cc="clang --target=aarch64-linux-gnu -nostdlib -ffreestanding -fno-stack-protector -O2 -fuse-ld=lld -I$here"
$cc -fPIC -shared -Wl,-soname,libdyn.so "$here/libdyn.c" -o "$out/libdyn.so"
$cc -fPIC -shared -Wl,-soname,libdaisybr.so.1 "$here/daisybr_linux.c" -o "$out/libdaisybr.so.1"
$cc -fPIE -pie -Wl,-dynamic-linker,/lib/ld-none.so "$here/dynprog.c" "$out/libdyn.so" "$out/libdaisybr.so.1" -o "$out/dynprog"
rm "$out/libdaisybr.so.1"
cp "$here/daisybr.h" "$out/usr/include/"
clang -dynamiclib -O1 -I"$here" "$here/daisybr_mac.c" -o "$out/libdaisybr_mac.dylib"
