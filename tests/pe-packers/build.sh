#!/bin/sh
# tests/pe-packers/build.sh [out]: target.c as a 32-bit and a 64-bit Windows program (target32.exe, target64.exe), with
# LLVM only (clang-cl, lld-link, llvm-dlltool): an import library from kernel32.def, no Windows SDK. Default out:
# prebuilt/ beside this file. DAISY_LLVM: LLVM's folder (default Homebrew's llvm; lld-link from Homebrew's lld).
set -e
here=$(cd "$(dirname "$0")" && pwd); out=${1:-$here/prebuilt}; mkdir -p "$out"
llvm=${DAISY_LLVM:-/opt/homebrew/opt/llvm}; lld=$(command -v lld-link || echo /opt/homebrew/bin/lld-link)
for b in 32 64; do
    if [ $b = 32 ]; then m=i386; t=i686-pc-windows-msvc; e=start@0; else m=i386:x86-64; t=x86_64-pc-windows-msvc; e=start; fi
    def="$here/kernel32.def"
    if [ $b = 32 ]; then   # stdcall: the decorated names (argument bytes), stripped again in the import table (-k)
        def="$out/kernel32-32.def"; sed -e 's/^GetStdHandle$/GetStdHandle@4/' -e 's/^WriteFile$/WriteFile@20/' \
            -e 's/^ExitProcess$/ExitProcess@4/' -e 's/^GetTickCount$/GetTickCount@0/' "$here/kernel32.def" > "$def"
    fi
    "$llvm/bin/llvm-dlltool" -m $m -d "$def" -l "$out/kernel32-$b.lib" $( [ $b = 32 ] && echo -k )
    "$llvm/bin/clang-cl" --target=$t /O1 /GS- /c /Fo"$out/target$b.obj" -- "$here/target.c" >/dev/null
    "$lld" /nologo /subsystem:console /entry:$e /nodefaultlib /dynamicbase /out:"$out/target$b.exe" "$out/target$b.obj" "$out/kernel32-$b.lib"
    rm -f "$out/target$b.obj" "$out/kernel32-$b.lib" "$out/kernel32-32.def"
done
