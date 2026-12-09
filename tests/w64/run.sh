#!/bin/bash
# 64-bit base test: build on a development Mac, run on a build Mac (daisy-host), plus a control build with the gs rewrite switched off.
cd "$(dirname "$0")/../.."; B=build/w64; mkdir -p $B; PY=".venv/bin/python -I"; W=/opt/homebrew/opt/llvm/bin
$W/clang -target x86_64-pc-windows-msvc -O1 -fno-stack-protector -c tests/w64/probe.c -o $B/probe.obj || exit 1
printf 'LIBRARY zlib1.dll\nEXPORTS\nzlibVersion\n' > $B/zlib1.def; $W/llvm-dlltool -m i386:x86-64 -d $B/zlib1.def -l $B/zlib1.lib || exit 1
lld-link /dll /nodefaultlib /entry:DllMain /include:_tls_used /export:gs_regs /delayload:zlib1.dll /out:$B/probe.dll $B/probe.obj $B/zlib1.lib || exit 1
Z=~/Work/pe2mac-data/z64/mingw64/bin/zlib1.dll
$PY pe2mac/pe64.py inspect $Z $B/probe.dll || exit 1
mk() { $PY pe2mac/pe64.py build $Z zlib1 $B/zlib1$1 --base 0x200000000 $2 && $PY pe2mac/pe64.py build $B/probe.dll probe $B/probe$1 --base 0x210000000 $2 &&
  clang -target x86_64-apple-macos13 -O1 -g -Wno-unused -o $B/t$1 tests/w64/test.c w64/*.c w64/*.s $B/zlib1$1.s $B/probe$1.s -lz -Wl,-no_pie -Wl,-w -Wl,-no_compact_unwind $(cat $B/zlib1$1.flags $B/probe$1.flags); }
mk "" || exit 1; mk _nogs --no-gs || exit 1
ssh daisy-host 'mkdir -p pe2mac-run/w64'; rsync -a $B/t $B/t_nogs daisy-host:pe2mac-run/w64/ || exit 1
echo "== real"; ssh daisy-host 'cd pe2mac-run/w64; W64_MISSING=1 ./t 2>&1 | grep -v "w64: missing"; echo "rc ${pipestatus[1]}"'
echo "== control: gs rewrite off"; ssh daisy-host 'cd pe2mac-run/w64; ./t_nogs 2>&1 | tail -4 | cut -c1-110; echo "rc ${pipestatus[1]}"'
