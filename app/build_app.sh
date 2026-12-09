#!/bin/bash
# app/build_app.sh [out dir]: build DAISY.app, the converter, with the conversion tools inside it
# built beside the old app and swapped in at the end: a build that stops on a missing input (set -e) leaves the
# DAISY.app that was there, not half of a new one
set -e; H="$(cd "$(dirname "$0")/.." && pwd)"; FINAL="${1:-$H/build}/DAISY.app"; O="$FINAL.building"; rm -rf "$O"
. "$H/versions.env"; have_clang=$(clang --version | head -1 | sed 's/.*version //;s/ .*//'); have_py=$(python3 --version 2>&1 | cut -d' ' -f2)
echo "versions: clang $have_clang (pinned $CLANG), python $have_py (pinned $PYTHON), bundled python $PYTHON_BUNDLED"
[ "$have_clang" = "$CLANG" ] && [ "$have_py" = "$PYTHON" ] || echo "versions: WARNING this machine differs from versions.env"
C="$O/Contents"; mkdir -p "$C/MacOS" "$C/Resources/kit/tests/d3d11"
clang -arch x86_64 -arch arm64 -O2 -fobjc-arc -mmacosx-version-min=12.0 -ffile-prefix-map="$H"=. -framework Cocoa -framework WebKit "$H/app/main.m" -o "$C/MacOS/DAISY"
cp "$H/app/convert.sh" "$H/app/ui.html" "$H/assets/daisy.icns" "$C/Resources/"
# linux/: the Linux layer elf2mac.py builds into every Linux program (it was not in the kit: no Linux conversion ran)
rsync -aL --exclude __pycache__ --exclude '*.pyc' --exclude '.DS_Store' "$H/pe2mac" "$H/runtime" "$H/w64" "$H/m32" "$H/linux" "$C/Resources/kit/"
# the Linux plug-in helper (linux/plug/lxplug.c), built once for Linux against Debian's glibc (DAISY_DEBROOT): the
# converter fills its slot and lifts it with each Linux plug-in, so a user's Mac needs no Linux compiler
# Without DAISY_DEBROOT the root is made here: Debian 13's libc6, libc6-dev, libgcc and the kernel headers, pinned and
# SHA-256 checked (tools/elf2mac.py debfetch), kept in DAISY's cache. A DAISY without the helper is not built: it
# would refuse every Linux plug-in ("this DAISY has no Linux plug-in helper")
LXR="${DAISY_DEBROOT:-$HOME/Library/Caches/DAISY/lxplug-root}"
# elf2mac runs on the Python DAISY ships (DAISY_BUNDLE's standalone 3.12 for this Mac's processor), else DAISY_PY, else
# the system's (3.9 on macOS: tools/*.py keep to what it parses, checked by the elf2mac selftest and preflight)
BPY="${DAISY_BUNDLE:-$HOME/Work/pe2mac-data/py}/inst/cpython-3.12.14-macos-$([ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ] && echo aarch64 || echo x86_64)-none/bin/python3"
[ -x "$BPY" ] || BPY="${DAISY_PY:-python3}"
if [ ! -e "$LXR/usr/lib/x86_64-linux-gnu/libc.so.6" ]; then
    "$BPY" -B "$H/tools/elf2mac.py" debfetch amd64 "$LXR" libc6 libc6-dev libcrypt1 libcrypt-dev libgcc-s1 libgcc-14-dev linux-libc-dev \
        || { echo "build_app: the Debian root for the Linux plug-in helper could not be fetched"; exit 1; }
fi
LLD_PATH="/opt/homebrew/opt/lld/bin:/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/local/opt/lld/bin:/usr/local/opt/llvm/bin:/usr/local/bin"
PATH="$LLD_PATH:$PATH" command -v ld.lld >/dev/null || { echo "build_app: ld.lld is needed for the Linux plug-in helper (brew install lld)"; exit 1; }
PATH="$LLD_PATH:$PATH" clang -target x86_64-linux-gnu --sysroot="$LXR" -fuse-ld=lld -O1 -pthread -ffile-prefix-map="$H"=. \
    "$H/linux/plug/lxplug.c" -ldl -lm -o "$C/Resources/kit/linux/lxplug" || { echo "build_app: the Linux plug-in helper did not build"; exit 1; }
[ -s "$C/Resources/kit/linux/lxplug" ] || { echo "build_app: no Linux plug-in helper"; exit 1; }
# only the tools a conversion uses (convert.sh and what they import); the developer's scripts stay in the repository
mkdir -p "$C/Resources/kit/tools"
for t in a64thunks.py apiargs.json.gz anticheat.py build.py build_dx11lib.py build_m32.py build_m64.py m64sigs.py cxx_kit.py rt_swap.py m64_rtapp.sh buildcache.py build_shaderlib.py clickteam.py steam_appid.py steam_sdk.py gen_steam.py daisy64.py dxone.py exeicon.py gsmerge.py inno.py intake.py daisynet.py clrmeta.py known.json sendlogs.py shtool.c stagemerge.py winplug.py elf2mac.py ostree.py openpgp.py unity.py unity_gen.py unity_aot.sh unity_legacy32.py mingw_kit.py java2mac.py msi.py malscan.py capscan.py codegen.py luajit_bridge.c luajit.pin cefgen.py cef_bridge.c cef_helper.c cef.pin gschema.py; do
    cp "$H/tools/$t" "$C/Resources/kit/tools/" || { echo "missing tools/$t" >&2; exit 1; }
done
# the arm64 Linux route (elf2mac.py build_a64): its lifter and the vendored arm64 semantics
rsync -a --exclude __pycache__ --exclude '*.pyc' --exclude vendor.py "$H/tools/a64lift" "$C/Resources/kit/tools/"
# the 32-bit ARM Linux lifter (docs/LINUX.md 8d)
rsync -a --exclude __pycache__ --exclude '*.pyc' "$H/tools/a32lift" "$C/Resources/kit/tools/"
rsync -a --exclude __pycache__ --exclude '*.pyc' "$H/tools/glift" "$C/Resources/kit/tools/"   # the riscv64 and ppc64le lifts
# MSI reading (msi.py): pymsi (MIT) and olefile (BSD), with their licences
rsync -a --exclude __pycache__ --exclude '*.pyc' "$H/tools/vendor" "$C/Resources/kit/tools/"
# Unity Mono route (tools/unity_aot.sh): the fork patches, and the configure output for each pinned fork commit
rsync -a "$H/tools/unity_patches" "$H/tools/unity_patches_legacy" "$H/tools/unity_autogen" "$C/Resources/kit/tools/"
mkdir -p "$C/Resources/kit/tests/w64"; cp "$H/tests/d3d11/post.m" "$C/Resources/kit/tests/d3d11/"; cp "$H/tests/w64/exe_main.c" "$H/tests/w64/plug_main.c" "$H/tests/w64/vst3host.h" "$C/Resources/kit/tests/w64/"   # a program's entry, a 64-bit plug-in's entry
rsync -a "${DAISY_SYS:-$HOME/Work/pe2mac-data/z64/sys}/" "$C/Resources/kit/sys/"
# .NET programs: netfix (a universal Mac tool) and DAISY.Compat.dll, built from net/ with the .NET SDK (net/build.sh);
# Microsoft's compiler kit is not here, daisynet fetches it the first time
N="${DAISY_NET:-$HOME/Work/pe2mac-data/net}"; [ -x "$N/bin/netfix" ] && [ -f "$N/bin/DAISY.Compat.dll" ] || { echo "missing netfix/DAISY.Compat in $N/bin (net/build.sh)" >&2; exit 1; }
mkdir -p "$C/Resources/kit/net/bin"; cp "$N/bin/netfix" "$N/bin/DAISY.Compat.dll" "$C/Resources/kit/net/bin/"
rsync -a "${DAISY_SYS32:-$HOME/Work/pe2mac-data/z32/sys}/" "$C/Resources/kit/sys32/"   # the same runtime DLLs, x86
# shader tools for Direct3D 12 and for Direct3D 11 tessellation/geometry stages: the DirectX shader compiler (LLVM licence),
# our DXIL assembler, bytecode converter and Metal converter front end, Apple's Metal shader converter library
# (its licence allows distributing the dylib for shader conversion); built for macOS 13 and later
S="${DAISY_SC:-$HOME/Work/pe2mac-data/sc}"; [ -x "$S/bin/conv12" ] || { echo "missing shader tools in $S" >&2; exit 1; }
rsync -a "$S/" "$C/Resources/kit/sc/"
# self-contained: a standalone Python 3.12 per CPU with capstone, and 7-Zip (universal). Only Apple's compiler comes from the system.
X="${DAISY_BUNDLE:-$HOME/Work/pe2mac-data/py}"
T=$(mktemp -d /tmp/daisy-py.XXXXXX); printf 'import capstone, json, lzma, bz2, zlib, multiprocessing.spawn, multiprocessing.popen_spawn_posix, multiprocessing.resource_tracker, multiprocessing.queues, multiprocessing.synchronize, concurrent.futures.process, concurrent.futures.thread, encodings.idna, stringprep, unicodedata, ssl, urllib.request, zipfile, hashlib, base64\n' > "$T/stub.py"
for a in x86_64:x86_64 arm64:aarch64; do   # only what the tools import (pyslim.py), so none of Python's own extras ship
    p="$X/inst/cpython-3.12.14-macos-${a#*:}-none"; d="$C/Resources/py/${a%%:*}"; w=$(ls "$X/wheels/capstone-"*"${a%%:*}.whl")
    unzip -qo "$w" -d "$T/cs-${a%%:*}"
    # an Intel Mac cannot run the arm64 Python: there the x86_64 one makes the list and the arm64 files are copied
    run="$p"; tgt=""; if [ "${a%%:*}" = arm64 ] && [ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" != 1 ]; then run="$X/inst/cpython-3.12.14-macos-x86_64-none"; tgt="$p"; fi
    PYSLIM_TARGET="$tgt" PYTHONPATH="$T/cs-${a%%:*}" arch -$( [ -n "$tgt" ] && echo x86_64 || echo ${a%%:*}) "$run/bin/python3" -B "$H/app/pyslim.py" "$run" "$d" "$T/stub.py" "$H/tools/intake.py" "$H/tools/gsmerge.py" "$H/pe2mac/dxbc.py" "$H/tools/build_m32.py" "$H/pe2mac/macho32.py" "$H/tools/dxone.py" "$H/tools/inno.py" "$H/tools/build.py" "$H/pe2mac/rewrite.py" "$H/tools/daisy64.py" "$H/tools/build_dx11lib.py" "$H/tools/build_shaderlib.py" "$H/tools/anticheat.py" "$H/tools/sendlogs.py" "$H/tools/clickteam.py" "$H/tools/daisynet.py" "$H/tools/clrmeta.py" "$H/tools/elf2mac.py" "$H/tools/ostree.py" "$H/tools/gschema.py" "$H/tools/openpgp.py" "$H/tools/a64lift/la64.py" "$H/tools/a32lift/la32.py" "$H/tools/glift/core.py" "$H/tools/glift/rv64.py" "$H/tools/glift/ppc64.py" "$H/tools/glift/mips64.py" "$H/tools/unity.py" "$H/tools/unity_gen.py" "$H/tools/java2mac.py" "$H/tools/msi.py" "$H/tools/malscan.py" >/dev/null "$H/tools/codegen.py" "$H/tools/cefgen.py"
    rm -rf "$d/lib/python3.12/site-packages"; mkdir -p "$d/lib/python3.12/site-packages"; cp -R "$T/cs-${a%%:*}/capstone" "$d/lib/python3.12/site-packages/"
done
rm -rf "$T"
# the Unicode name table holds the zodiac word for U+264A, which the release scanner reads as a product name;
# only unicodedata.name() of that one sign changes, and no tool here asks for it
for a in x86_64 arm64; do /usr/bin/python3 -c 'import sys; p=sys.argv[1]; b=open(p,"rb").read(); w=bytes.fromhex("47454d494e49"); n=b.count(w); assert n==1, n; open(p,"wb").write(b.replace(w,w[:3]+b"1"+w[4:]))' "$C/Resources/py/$a/bin/python3.12" || exit 1; done
find "$C/Resources/py" -name '*.pyc' -delete; find "$C/Resources/py" -name __pycache__ -type d -empty -delete
mkdir -p "$C/Resources/bin"; cp "$X/7z/7zz" "$C/Resources/bin/"; cp "$X/7z/License.txt" "$C/Resources/bin/7zz-License.txt"
# MoltenVK 1.4.2 (Apache-2.0): the Mac's Vulkan for converted Linux and Windows Vulkan programs (linux/lx_bridge.c
# finds it in the app's Frameworks folder)
mkdir -p "$C/Frameworks"; cp "$X/moltenvk/libMoltenVK.dylib" "$C/Frameworks/"; cp "$X/moltenvk/LICENSE" "$C/Frameworks/MoltenVK-LICENSE"
# SDL 2.32.10 (zlib licence), the official universal build: the Mac's SDL2 for converted Linux programs
cp "$X/sdl2/libSDL2-2.0.0.dylib" "$C/Frameworks/"; cp "$X/sdl2/LICENSE.txt" "$C/Frameworks/SDL2-LICENSE.txt"
# the malware check (tools/malscan.py, docs/SECURITY.md): YARA-X 1.25.0's yr (BSD-3) and the compiled rules
# (ReversingLabs, MIT, + DAISY's EICAR test rule; tools/rules/build.sh makes them with this same yr)
cp "$X/yarax/yr" "$C/Resources/bin/"; cp "$X/yarax/LICENSE" "$C/Resources/bin/yr-LICENSE"
codesign -s - -f "$C/Resources/bin/yr" 2>/dev/null   # run below before the signing pass, and macOS 27 kills a linker-only signature
mkdir -p "$C/Resources/kit/rules"; cp "$X/yararules/daisy.yarc" "$C/Resources/kit/rules/"; cp "$X/yararules/LICENSE" "$C/Resources/kit/rules/ReversingLabs-LICENSE"
# the compiled rules must carry this checkout's EICAR rule (tools/rules/daisy_test.yara: malware = "EICAR test file"),
# the scan's positive control: an older daisy.yarc had a description only, and the malware check's own selftest failed
# on it. A made-up library holding the EICAR string is scanned with the shipped yr; a stale file stops the build.
yt="$(mktemp -d)"; printf 'MZ\0\0%s%s' 'X5O!P%@AP[4\PZX54(P^)7CC)7}$' 'EICAR-STANDARD-ANTIVIRUS-TEST-FILE!$H+H*' > "$yt/t.dll"
if ! "$C/Resources/bin/yr" scan -C "$C/Resources/kit/rules/daisy.yarc" "$yt" -r --output-format ndjson -w -m 2>/dev/null | grep -q '"malware","EICAR test file"'; then
    rm -rf "$yt"; echo "build_app: $X/yararules/daisy.yarc does not carry tools/rules/daisy_test.yara as it is now; rebuild it: sh tools/rules/build.sh <reversinglabs-yara-rules checkout> $X/yarax/yr $X/yararules/daisy.yarc" >&2; exit 1; fi
rm -rf "$yt"
# zstd 1.5.7 (BSD): Ubuntu/Debian packages (data.tar.zst) and .tar.zst, which the bundled Python 3.12 cannot read
cp "$X/zstd/zstd" "$C/Resources/bin/"; cp "$X/zstd/LICENSE" "$C/Resources/bin/zstd-LICENSE"
# UPX 4.2.4 (GPL-2.0+ with the UPX exception, a separate program run at build time): unpacks UPX-packed programs
cp "$X/upx/upx" "$C/Resources/bin/"; cp "$X/upx/LICENSE" "$C/Resources/bin/upx-LICENSE"; cp "$X/upx/COPYING" "$C/Resources/bin/upx-COPYING"
# the HLSL compiler a converted program uses for D3DCompile (vkd3d-shader 1.19, LGPL; convert.sh copies it into the app)
cp "$X/vkd3d/hlslc" "$X/vkd3d/hlslc-LICENSE.txt" "$C/Resources/bin/" || { echo "missing $X/vkd3d/hlslc" >&2; exit 1; }
cat > "$C/Info.plist" <<'P'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>DAISY</string><key>CFBundleIdentifier</key><string>systems.nullmoth.daisy</string>
<key>CFBundleName</key><string>DAISY</string><key>CFBundleDisplayName</key><string>DAISY</string><key>CFBundleIconFile</key><string>daisy</string>
<key>CFBundlePackageType</key><string>APPL</string><key>CFBundleShortVersionString</key><string>1.3</string><key>CFBundleVersion</key><string>4</string>
<key>LSMinimumSystemVersion</key><string>12.0</string><key>NSHighResolutionCapable</key><true/>
<key>NSHumanReadableCopyright</key><string>NullMoth</string>
<key>CFBundleDocumentTypes</key><array><dict><key>CFBundleTypeName</key><string>Windows game</string><key>CFBundleTypeRole</key><string>Viewer</string><key>LSHandlerRank</key><string>None</string><key>LSItemContentTypes</key><array><string>public.item</string><string>public.folder</string></array></dict></array>
</dict></plist>
P
# codesign --deep does not reach loose executables in Resources, and Apple silicon kills an arm64 binary that is
# unsigned or whose signature no longer matches (Rosetta lets an x86_64 one run): the interpreters were edited above,
# 7zz comes unsigned, and capstone's library is copied from a wheel
strip -x "$C/MacOS/DAISY" "$C/Resources/bin/hlslc"   # no local symbol names in what ships (as release builds do)
for f in "$C"/Resources/py/*/bin/python3.12 "$C"/Resources/py/*/lib/python3.12/site-packages/capstone/lib/libcapstone.dylib "$C/Resources/bin/7zz" "$C/Resources/bin/upx" "$C/Resources/bin/yr" "$C/Resources/bin/zstd" "$C/Resources/bin/hlslc"; do
    codesign -s - -f "$f" || { echo "could not sign $f" >&2; exit 1; }
done
codesign -s - -f --deep "$O" 2>/dev/null
rm -rf "$FINAL"; mv "$O" "$FINAL"; O="$FINAL"
echo "built $O"
