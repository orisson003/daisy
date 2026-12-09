#!/bin/sh
# tests/linux/brx into <out>: the x86-64 Linux program, the link-only stub of the bridged library with its header under
# usr/include (the package's "/"), and the Mac dylib behind the bridge for the arch given (default this Mac's)
set -e
here=$(cd "$(dirname "$0")" && pwd); out=${1:-$here/out}; arch=${2:-$(uname -m)}; mkdir -p "$out/usr/include"
cc="clang --target=x86_64-linux-gnu -nostdlib -ffreestanding -fno-stack-protector -O2 -fuse-ld=lld -I$here"
$cc -fPIC -shared -Wl,-soname,libbx.so.1 "$here/bx_linux.c" -o "$out/libbx.so.1"
$cc -fPIE -pie -Wl,-dynamic-linker,/lib/ld-none.so "$here/prog.c" "$out/libbx.so.1" -o "$out/prog"
rm "$out/libbx.so.1"
cp "$here/bx.h" "$out/usr/include/"
clang -arch "$arch" -dynamiclib -O1 -I"$here" "$here/bx_mac.c" -o "$out/libbx_mac_$arch.dylib"
