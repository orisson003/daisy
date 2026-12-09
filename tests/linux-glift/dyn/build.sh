#!/bin/sh
# tests/linux-glift/dyn <riscv64|ppc64le> <out>: the Linux program, its library, the link-only stub of the bridged
# library (tests/linux-a64/dyn's) with its header under usr/include (the package's "/"). Needs a clang with the
# target and ld.lld (DAISY_LLVM: its folder; default Homebrew's llvm); prebuilt/<machine> holds the same for a Mac
# without them. The Mac dylib behind the bridge is built by the selftest for each slice.
set -e
here=$(cd "$(dirname "$0")" && pwd); a64=$here/../../linux-a64/dyn; mach=$1; out=$2; mkdir -p "$out/usr/include"
llvm=${DAISY_LLVM:-/opt/homebrew/opt/llvm}
case "$mach" in
    riscv64) tgt="--target=riscv64-linux-gnu -march=rv64gc -mno-relax -Wl,--no-relax";;
    ppc64le) tgt="--target=powerpc64le-linux-gnu -mcpu=power8";;
    *) echo "build.sh: riscv64 or ppc64le" >&2; exit 2;;
esac
cc="$llvm/bin/clang $tgt -nostdlib -ffreestanding -fno-stack-protector -O2 -fuse-ld=lld -I$a64"
$cc -fPIC -shared -Wl,-soname,libdyn.so "$here/libdyn.c" -o "$out/libdyn.so"
$cc -fPIC -shared -Wl,-soname,libdaisybr.so.1 "$a64/daisybr_linux.c" -o "$out/libdaisybr.so.1"
$cc -fPIE -pie -Wl,-dynamic-linker,/lib/ld-none.so -Wl,--allow-shlib-undefined "$here/dynprog.c" "$out/libdyn.so" "$out/libdaisybr.so.1" -o "$out/dynprog"
rm "$out/libdaisybr.so.1"
cp "$a64/daisybr.h" "$out/usr/include/"
# the Wayland program: linked against a link-only libwayland-client, which the package then does not carry
printf 'struct wl_interface { const char *name; int version; int n[4]; void *p[2]; };\nconst struct wl_interface wl_registry_interface = {"wl_registry", 1};\nvoid *wl_display_connect(const char *n) { (void)n; return (void *)1; }\n' > "$out/wl.c"
$cc -fPIC -shared -Wl,-soname,libwayland-client.so.0 "$out/wl.c" -o "$out/libwayland-client.so.0"
$cc -fPIE -pie -Wl,-dynamic-linker,/lib/ld-none.so "$here/wlprog.c" "$out/libwayland-client.so.0" -o "$out/wlprog"
rm "$out/libwayland-client.so.0" "$out/wl.c"
