#!/bin/bash
# exceptions (Microsoft's own runtime) and whole .exe programs; C is compiled on daisy-host, the development Mac only prepares modules
cd "$(dirname "$0")/../.."; B=build/w64b; rm -rf $B; mkdir -p $B; PY=".venv/bin/python -I"; W=/opt/homebrew/opt/llvm/bin; D=~/Work/pe2mac-data/z64
printf 'LIBRARY vcruntime140.dll\nEXPORTS\n_CxxThrowException\n__CxxFrameHandler3\n__C_specific_handler\n' > $B/vc.def; printf 'LIBRARY kernel32.dll\nEXPORTS\nRaiseException\n' > $B/k.def
printf '.section .data\n.globl "??_7type_info@@6B@"\n"??_7type_info@@6B@":\n.quad 0,0\n' > $B/ti.s
$W/llvm-lib /machine:x64 /def:$B/vc.def /out:$B/vc.lib >/dev/null; $W/llvm-lib /machine:x64 /def:$B/k.def /out:$B/k.lib >/dev/null
$W/clang -target x86_64-pc-windows-msvc -c $B/ti.s -o $B/ti.obj && $W/clang++ -target x86_64-pc-windows-msvc -O1 -fno-stack-protector -fexceptions -fcxx-exceptions -fno-rtti-data -c tests/w64/eh.cpp -o $B/eh.obj 2>$B/cc.log || { $W/clang++ -target x86_64-pc-windows-msvc -O1 -fno-stack-protector -fexceptions -fcxx-exceptions -c tests/w64/eh.cpp -o $B/eh.obj || exit 1; }
lld-link /dll /nodefaultlib /entry:DllMain /out:$B/eh.dll $B/eh.obj $B/ti.obj $B/vc.lib $B/k.lib || exit 1
b() { $PY pe2mac/pe64.py build $1 $2 $B/$2 --base $3 || exit 1; }
b $D/py/vcruntime140.dll vcrt 0x200000000; b $B/eh.dll eh 0x210000000
b $D/mingw64/bin/libzstd.dll lzstd 0x220000000; b $D/mingw64/bin/zstd.exe zstd 0x140000000
b $D/mingw64/bin/lua55.dll llua 0x230000000; b $D/mingw64/bin/lua.exe lua 0x140000000
sed -i '' "s|$B/||" $B/*.s
R=pe2mac-run/w64b; ssh daisy-host "rm -rf $R; mkdir -p $R/tests/w64 $R/w64"; rsync -a $B/*.s $B/*.bin $B/*.flags daisy-host:$R/ && rsync -aL w64/ daisy-host:$R/w64/ && rsync -a tests/w64/*.c tests/w64/*.lua daisy-host:$R/tests/w64/ || exit 1
cat > $B/remote.sh <<REMOTE
cd $R; rm -f ti.s; CC='clang -O1 -g -Wno-everything -Wl,-no_pie -Wl,-w -Wl,-no_compact_unwind'
app() { printf '#include "w64/w64.h"\n' > \$1_m.c; for m in \$2; do echo "extern const w64_mod \${m}_mod;" >> \$1_m.c; done; printf 'const w64_mod *const app_mods[] = {' >> \$1_m.c; for m in \$2; do printf "&\${m}_mod," >> \$1_m.c; done; echo '0};' >> \$1_m.c; }
app zstd_ 'lzstd zstd'; app lua_ 'llua lua'
\$CC -o t_eh tests/w64/eh_test.c w64/*.c w64/*.s vcrt.s eh.s \$(cat vcrt.flags eh.flags) && \$CC -o zstd tests/w64/exe_main.c zstd__m.c w64/*.c w64/*.s lzstd.s zstd.s \$(cat lzstd.flags zstd.flags) && \$CC -o lua tests/w64/exe_main.c lua__m.c w64/*.c w64/*.s llua.s lua.s \$(cat llua.flags lua.flags) && echo built
echo '== exceptions'; ./t_eh 2>&1 | grep -v 'w64: [a-z0-9]*.dll at'; echo '== uncaught'; ./t_eh x 2>&1 | tail -1
echo '== zstd.exe'; head -c 9000000 /usr/share/dict/words > in.txt; cat in.txt in.txt > in; ./zstd -q -f -T1 -9 in -o in.zst 2>err1; echo rc \$?; ls -l in in.zst | awk '{print \$5}'; tail -1 err1; ./zstd -q -d -f in.zst -o out 2>err2; echo rc \$?; cmp in out && echo same; ./zstd -q -f -T4 in -o in4.zst 2>err3; echo threads rc \$?
echo '== lua.exe'; ./lua tests/w64/t.lua 2>&1 | tail -12
REMOTE
ssh daisy-host bash -s < $B/remote.sh
rsync -a daisy-host:$R/in.zst daisy-host:$R/in4.zst $B/ && for f in in.zst in4.zst; do (zstd -dc $B/$f 2>/dev/null || $PY -c 'print("no host zstd")') | shasum | cut -c1-12; done; ssh daisy-host "shasum $R/in" | cut -c1-12
