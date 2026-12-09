#!/bin/bash
# Build the 32-bit Windows console tests (an x86 toolchain that targets Windows: clang + lld-link + llvm-dlltool).
#   build.sh <outdir>   -> <outdir>/con32_sse.exe, con32_x87.exe, con64.exe
set -e
cd "$(dirname "$0")"; O=${1:-out}; mkdir -p "$O" "$O/bench"
W=${LLVM_WIN:-/opt/homebrew/opt/llvm/bin}
printf 'LIBRARY msvcrt.dll\nEXPORTS\nprintf\nsprintf\nqsort\nmalloc\nfree\nstrlen\nstrcmp\nmemset\nmemcpy\n' > "$O/msvcrt.def"
printf 'LIBRARY kernel32.dll\nEXPORTS\nExitProcess@4\nGetTickCount@0\n' > "$O/kernel32.def"
"$W/llvm-dlltool" -m i386 -d "$O/msvcrt.def" -l "$O/msvcrt.lib"
"$W/llvm-dlltool" -m i386 -k -d "$O/kernel32.def" -l "$O/kernel32.lib"
for v in sse x87; do
  f=""; [ $v = x87 ] && f="-mno-sse -mno-sse2"
  "$W/clang" -target i686-pc-windows-msvc -O2 -fno-stack-protector -fno-builtin $f -c con32.c -o "$O/con32_$v.obj"
  "${LLD_LINK:-lld-link}" /nodefaultlib /subsystem:console /entry:mainCRTStartup /fixed:no /out:"$O/con32_$v.exe" "$O/con32_$v.obj" "$O/msvcrt.lib" "$O/kernel32.lib"
done
# the same program as a 64-bit Windows program (the arm64 lifter's 64-bit mode)
printf 'LIBRARY kernel32.dll\nEXPORTS\nExitProcess\nGetTickCount\n' > "$O/kernel64.def"
"$W/llvm-dlltool" -m i386:x86-64 -d "$O/msvcrt.def" -l "$O/msvcrt64.lib"
"$W/llvm-dlltool" -m i386:x86-64 -d "$O/kernel64.def" -l "$O/kernel64.lib"
"$W/clang" -target x86_64-pc-windows-msvc -O2 -fno-stack-protector -fno-builtin -c con32.c -o "$O/con64.obj"
"${LLD_LINK:-lld-link}" /nodefaultlib /subsystem:console /entry:mainCRTStartup /out:"$O/con64.exe" "$O/con64.obj" "$O/msvcrt64.lib" "$O/kernel64.lib"
# the 64-bit runtime test: exceptions, longjmp, a thread, fibers, callbacks and floating point through natives
printf 'LIBRARY msvcrt.dll\nEXPORTS\nprintf\nsprintf\npow\natan2\nfloor\nqsort\n_setjmp\nlongjmp\n__C_specific_handler\n' > "$O/msvcrt_seh.def"
printf 'LIBRARY kernel32.dll\nEXPORTS\nRaiseException\nCreateThread\nWaitForSingleObject\nCloseHandle\nConvertThreadToFiber\nCreateFiber\nSwitchToFiber\nDeleteFiber\nExitProcess\n' > "$O/kernel_seh.def"
"$W/llvm-dlltool" -m i386:x86-64 -d "$O/msvcrt_seh.def" -l "$O/msvcrt_seh.lib"
"$W/llvm-dlltool" -m i386:x86-64 -d "$O/kernel_seh.def" -l "$O/kernel_seh.lib"
"$W/clang" -target x86_64-pc-windows-msvc -O2 -fno-stack-protector -fno-builtin -c seh64.c -o "$O/seh64.obj"
"${LLD_LINK:-lld-link}" /nodefaultlib /subsystem:console /entry:mainCRTStartup /out:"$O/seh64.exe" "$O/seh64.obj" "$O/msvcrt_seh.lib" "$O/kernel_seh.lib"
"$W/clang" -target x86_64-pc-windows-msvc -O2 -fno-stack-protector -fno-builtin -c fault64.c -o "$O/fault64.obj"
"${LLD_LINK:-lld-link}" /nodefaultlib /subsystem:console /entry:mainCRTStartup /out:"$O/fault64.exe" "$O/fault64.obj" "$O/msvcrt_seh.lib" "$O/kernel_seh.lib"
# the windowed test, 32-bit and 64-bit from one source: a window, GDI and Direct3D 9
imp() {   # imp <32|64> <dll> <name@argbytes>... : an import library; 64-bit names have no @n
    local w=$1 d=$2; shift 2; local f="$O/${d%.dll}_$w.def"; printf 'LIBRARY %s\nEXPORTS\n' "$d" > "$f"
    for x in "$@"; do if [ $w = 32 ]; then echo "$x"; else echo "${x%@*}"; fi; done >> "$f"
    if [ $w = 32 ]; then "$W/llvm-dlltool" -m i386 -k -d "$f" -l "${f%.def}.lib"; else "$W/llvm-dlltool" -m i386:x86-64 -d "$f" -l "${f%.def}.lib"; fi
}
for w in 32 64; do
    imp $w user32.dll RegisterClassA@4 CreateWindowExA@48 ShowWindow@8 UpdateWindow@4 DefWindowProcA@16 PeekMessageA@20 \
        TranslateMessage@4 DispatchMessageA@4 DestroyWindow@4 PostQuitMessage@4 BeginPaint@8 EndPaint@8 FillRect@12 GetClientRect@8
    imp $w gdi32.dll CreateCompatibleDC@4 CreateDIBSection@24 SelectObject@8 CreateSolidBrush@4 CreatePen@12 DeleteObject@4 DeleteDC@4 \
        Rectangle@20 MoveToEx@16 LineTo@12 SetPixel@16 GetPixel@12 GdiFlush@0 BitBlt@36 StretchBlt@44
    imp $w d3d9.dll Direct3DCreate9@4
    imp $w kernel32.dll ExitProcess@4 Sleep@4 GetModuleHandleA@4
    t=i686-pc-windows-msvc; [ $w = 64 ] && t=x86_64-pc-windows-msvc
    m=msvcrt.lib; [ $w = 64 ] && m=msvcrt64.lib
    "$W/clang" -target $t -O2 -fno-stack-protector -fno-builtin -c win.c -o "$O/win$w.obj"
    "${LLD_LINK:-lld-link}" /nodefaultlib /subsystem:windows /entry:mainCRTStartup /out:"$O/win$w.exe" "$O/win$w.obj" "$O/$m" \
        "$O/user32_$w.lib" "$O/gdi32_$w.lib" "$O/d3d9_$w.lib" "$O/kernel32_$w.lib"
done
# timing builds of the same source (tests/arm64/speed.py): BENCH rounds of its kernels
BN=${BENCH:-20000}
"$W/clang" -target i686-pc-windows-msvc -O2 -fno-stack-protector -fno-builtin -DBENCH=$BN -c con32.c -o "$O/bench32.obj"
"${LLD_LINK:-lld-link}" /nodefaultlib /subsystem:console /entry:mainCRTStartup /fixed:no /out:"$O/bench/bench32.exe" "$O/bench32.obj" "$O/msvcrt.lib" "$O/kernel32.lib"
"$W/clang" -target x86_64-pc-windows-msvc -O2 -fno-stack-protector -fno-builtin -DBENCH=$BN -c con32.c -o "$O/bench64.obj"
"${LLD_LINK:-lld-link}" /nodefaultlib /subsystem:console /entry:mainCRTStartup /out:"$O/bench/bench64.exe" "$O/bench64.obj" "$O/msvcrt64.lib" "$O/kernel64.lib"
"$W/clang" -target x86_64-pc-windows-msvc -O2 -fno-stack-protector -fno-builtin -DBENCH=$BN -DBENCH_NOSORT -c con32.c -o "$O/bench64n.obj"
"${LLD_LINK:-lld-link}" /nodefaultlib /subsystem:console /entry:mainCRTStartup /out:"$O/bench/bench64n.exe" "$O/bench64n.obj" "$O/msvcrt64.lib" "$O/kernel64.lib"
# memory order litmus tests (tests/arm64/litmus.sh), in a folder of their own: their counts vary from run to run, so
# diff.sh, which compares the text two paths print, must not pick them up
mkdir -p "$O/litmus"
printf 'LIBRARY kernel32.dll\nEXPORTS\nExitProcess@4\nCreateThread@24\nWaitForSingleObject@8\nCloseHandle@4\n' > "$O/kernel_lit.def"
"$W/llvm-dlltool" -m i386 -k -d "$O/kernel_lit.def" -l "$O/kernel_lit.lib"
"$W/clang" -target i686-pc-windows-msvc -O2 -fno-stack-protector -fno-builtin -c litmus.c -o "$O/litmus32.obj"
"${LLD_LINK:-lld-link}" /nodefaultlib /subsystem:console /entry:mainCRTStartup /fixed:no /out:"$O/litmus/litmus32.exe" "$O/litmus32.obj" "$O/msvcrt.lib" "$O/kernel_lit.lib"
"$W/clang" -target x86_64-pc-windows-msvc -O2 -fno-stack-protector -fno-builtin -c litmus.c -o "$O/litmus64.obj"
"${LLD_LINK:-lld-link}" /nodefaultlib /subsystem:console /entry:mainCRTStartup /out:"$O/litmus/litmus64.exe" "$O/litmus64.obj" "$O/msvcrt_seh.lib" "$O/kernel_seh.lib"
cp "$O/win32.exe" "$O/wingui32.exe"   # diff.sh builds this copy with the full 32-bit window layer (DAISY_GUI32=1)
ls -la "$O"/*.exe
