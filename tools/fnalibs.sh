#!/bin/bash
# tools/fnalibs.sh <kit dir> [cache dir]
# The game kit daisynet.py uses for XNA 4.0, FNA and MonoGame programs, built from source for Intel and Apple silicon
# (universal Mach-O), into <kit dir>/fnalibs (daisynet --kit <kit dir> finds it there; --fnalibs or DAISY_FNALIBS to
# point elsewhere):
#   fna/FNA.dll, fna/FNA.NetStub.dll          XNA 4.0's API (FNA, MS-PL) and Xbox Live stubs (FNA.NetStub, MS-PL)
#   osx/libSDL2-2.0.0.dylib libFNA3D.0.dylib libFAudio.0.dylib libtheorafile.dylib
#                                             FNA's native half; the names are the ones FNA.dll.config maps to on macOS
#   monogame/<version>/MonoGame.Framework.dll MonoGame's DesktopGL build (MS-PL), from its NuGet package
#   monogame/<version>/osx/*.dylib            SDL2 and OpenAL Soft built here, under the names that package uses
#   VERSIONS.txt, LICENSES/                   what was built from which tag or commit, and every licence
# Sources are cloned at pinned tags into the cache (default ~/.cache/daisy-fnalibs) and reused. Needs git, cmake,
# clang (Xcode or its command line tools), curl and the .NET 8 SDK (dotnet). Nothing is installed outside <kit dir>.
# Environment: FNA_TAG, SDL2_TAG, OPENAL_TAG, NETSTUB_REF, MONOGAME_VERSIONS, JOBS, MACOSX_DEPLOYMENT_TARGET.
set -euo pipefail
KIT="${1:?usage: fnalibs.sh <kit dir> [cache dir]}"; CACHE="${2:-$HOME/.cache/daisy-fnalibs}"
# FNA tags are monthly releases (YY.MM); FNA3D, FAudio and Theorafile come from FNA's own submodules at that tag, so the
# native half always matches the FNA.dll it serves. FNA up to 24.x runs on SDL2 by default (SDL3 is the later line).
FNA_TAG="${FNA_TAG:-24.12}"
SDL2_TAG="${SDL2_TAG:-release-2.30.10}"
OPENAL_TAG="${OPENAL_TAG:-1.23.1}"
# FNA.NetStub has no release tags: a commit pins it. "master" builds, but VERSIONS.txt then records the commit it got
# and the build says it was not pinned.
NETSTUB_REF="${NETSTUB_REF:-master}"
MONOGAME_VERSIONS="${MONOGAME_VERSIONS:-3.8.0.1641 3.8.1.303 3.8.2.1105}"
JOBS="${JOBS:-4}"   # a build Mac has 32 GB; four compilers at once stay well inside it
MIN="${MACOSX_DEPLOYMENT_TARGET:-11.0}"   # 11.0: the first macOS on Apple silicon
ARCHS="x86_64;arm64"

for t in git cmake clang curl dotnet lipo install_name_tool codesign otool unzip shasum; do
    command -v "$t" >/dev/null || { echo "fnalibs: $t not found" >&2; exit 1; }
done
mkdir -p "$CACHE" "$KIT"; CACHE="$(cd "$CACHE" && pwd)"; KIT="$(cd "$KIT" && pwd)"
STAGE="$KIT/fnalibs.new"; rm -rf "$STAGE"; mkdir -p "$STAGE/fna" "$STAGE/osx" "$STAGE/monogame" "$STAGE/LICENSES"
PREFIX="$CACHE/prefix"; rm -rf "$PREFIX"; mkdir -p "$PREFIX"
# the build machine's paths never reach a shipped binary (assert strings, debug info): the cache is renamed /fnalibs
export CFLAGS="-ffile-prefix-map=$CACHE=/fnalibs -fdebug-prefix-map=$CACHE=/fnalibs" CXXFLAGS="-ffile-prefix-map=$CACHE=/fnalibs -fdebug-prefix-map=$CACHE=/fnalibs"
export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1
CM=(-DCMAKE_BUILD_TYPE=Release "-DCMAKE_OSX_ARCHITECTURES=$ARCHS" "-DCMAKE_OSX_DEPLOYMENT_TARGET=$MIN"
    "-DCMAKE_INSTALL_PREFIX=$PREFIX" "-DCMAKE_PREFIX_PATH=$PREFIX" -DCMAKE_INSTALL_NAME_DIR=@rpath)

# clone <url> <dir> <tag or commit>: a fresh clone at the ref, or the cached one moved to it; refuses a missing tag
clone() {
    local url="$1" dir="$CACHE/$2" ref="$3"
    if [ ! -d "$dir/.git" ]; then
        git ls-remote --exit-code "$url" "$ref" "refs/tags/$ref" >/dev/null 2>&1 || [[ "$ref" =~ ^[0-9a-f]{40}$ ]] || {
            echo "fnalibs: $url has no $ref; its latest tags:" >&2; git ls-remote --tags "$url" | tail -5 >&2; exit 1; }
        git clone --quiet "$url" "$dir"
    fi
    git -C "$dir" fetch --quiet --tags origin
    git -C "$dir" checkout --quiet "$ref" 2>/dev/null || git -C "$dir" checkout --quiet "origin/$ref"
    git -C "$dir" submodule --quiet update --init --recursive
    echo "$2 $(git -C "$dir" describe --tags --always 2>/dev/null) $(git -C "$dir" rev-parse HEAD)" >> "$STAGE/VERSIONS.txt"
}

# fix <dylib> <name>: install name @rpath/<name>, SDL2 reached through @rpath, own folder on the search path; strip
# local symbols; re-sign (changing load commands voids the signature, and Apple silicon runs only signed code); then
# check both chips are there and no build path is left
fix() {
    local f="$1" name="$2" dep
    install_name_tool -id "@rpath/$name" "$f"
    for dep in $(otool -L "$f" | awk 'NR > 1 {print $1}' | grep -E 'libSDL2-2\.0\.0\.dylib|libopenal' | grep -v '^@rpath/' || true); do
        install_name_tool -change "$dep" "@rpath/$(basename "$dep")" "$f"
    done
    grep -q '@loader_path' <<< "$(otool -l "$f")" || install_name_tool -add_rpath @loader_path "$f"
    strip -x "$f"; codesign -f -s - "$f" 2>/dev/null
    local a; a="$(lipo -archs "$f")"
    [[ " $a " == *" x86_64 "* && " $a " == *" arm64 "* ]] || { echo "fnalibs: $name is not universal ($a)" >&2; exit 1; }
    if grep -q -a -F "$HOME" "$f" || grep -q -a -F "$CACHE" "$f"; then echo "fnalibs: $name holds a build-machine path" >&2; exit 1; fi
    if grep -q . <<< "$(otool -L "$f" | awk 'NR > 1 {print $1}' | grep -vE '^(@rpath/|/usr/lib/|/System/)' || true)"; then
        echo "fnalibs: $name links a library outside the app and the system:" >&2; otool -L "$f" >&2; exit 1; fi
}

# lic <name> <source dir>: the project's licence text into LICENSES/<name>.txt; a project without one stops the build
lic() {
    local f; f="$(ls "$2"/LICENSE* "$2"/LICENCE* "$2"/COPYING* "$2"/licenses/LICENSE* 2>/dev/null | head -1 || true)"
    [ -n "$f" ] || { echo "fnalibs: no licence file in $2" >&2; exit 1; }
    cp "$f" "$STAGE/LICENSES/$1.txt"
}

echo "# DAISY game kit, built $(date -u +%Y-%m-%dT%H:%MZ) for $ARCHS, macOS $MIN and later" > "$STAGE/VERSIONS.txt"

# SDL2 (zlib)
clone https://github.com/libsdl-org/SDL.git SDL2 "$SDL2_TAG"
cmake -S "$CACHE/SDL2" -B "$CACHE/build/SDL2" "${CM[@]}" -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST=OFF >/dev/null
cmake --build "$CACHE/build/SDL2" -j "$JOBS" >/dev/null; cmake --install "$CACHE/build/SDL2" >/dev/null
cp -L "$PREFIX/lib/libSDL2-2.0.0.dylib" "$STAGE/osx/libSDL2-2.0.0.dylib"; fix "$STAGE/osx/libSDL2-2.0.0.dylib" libSDL2-2.0.0.dylib
lic SDL2 "$CACHE/SDL2"

# FNA (MS-PL) with FNA3D, FAudio, Theorafile (zlib) as its submodules
clone https://github.com/FNA-XNA/FNA.git FNA "$FNA_TAG"
F="$CACHE/FNA"
[ -f "$F/src/FNAPlatform/SDL2_FNAPlatform.cs" ] || { echo "fnalibs: FNA $FNA_TAG has no SDL2 platform; this kit builds SDL2 (set FNA_TAG to a 24.x release)" >&2; exit 1; }
grep -n 'FNA_PLATFORM_BACKEND\|SDL3_FNAPlatform\|SDL2_FNAPlatform' "$F/src/FNAPlatform/FNAPlatform.cs" | head -8 | sed 's/^/fnalibs: FNA platform choice: /'

cmake -S "$F/lib/FNA3D" -B "$CACHE/build/FNA3D" "${CM[@]}" -DBUILD_SDL3=OFF -DBUILD_SHARED_LIBS=ON >/dev/null
cmake --build "$CACHE/build/FNA3D" -j "$JOBS" >/dev/null
cp -L "$(ls "$CACHE"/build/FNA3D/libFNA3D.0*.dylib | head -1)" "$STAGE/osx/libFNA3D.0.dylib"; fix "$STAGE/osx/libFNA3D.0.dylib" libFNA3D.0.dylib

cmake -S "$F/lib/FAudio" -B "$CACHE/build/FAudio" "${CM[@]}" -DBUILD_SDL3=OFF -DBUILD_SHARED_LIBS=ON >/dev/null
cmake --build "$CACHE/build/FAudio" -j "$JOBS" >/dev/null
cp -L "$(ls "$CACHE"/build/FAudio/libFAudio.0*.dylib | head -1)" "$STAGE/osx/libFAudio.0.dylib"; fix "$STAGE/osx/libFAudio.0.dylib" libFAudio.0.dylib

# Theorafile ships a Makefile, no CMake: its sources (Theorafile + libogg, libvorbis, libtheora) built universal in one go
T="$F/lib/Theorafile"; rm -f "$T"/libtheorafile*.dylib
make -C "$T" CC="clang -arch x86_64 -arch arm64 -mmacosx-version-min=$MIN $CFLAGS" >/dev/null
ls "$T"/libtheorafile*.dylib >/dev/null 2>&1 || { echo "fnalibs: Theorafile's Makefile made no libtheorafile*.dylib:" >&2; ls "$T" >&2; exit 1; }
cp -L "$(ls "$T"/libtheorafile*.dylib | head -1)" "$STAGE/osx/libtheorafile.dylib"; fix "$STAGE/osx/libtheorafile.dylib" libtheorafile.dylib

# FNA.dll: FNA's SDK-style project (FNA.Core.csproj, the .NET build); the C# bindings of the native half are compiled in
[ -f "$F/FNA.Core.csproj" ] || { echo "fnalibs: FNA $FNA_TAG has no FNA.Core.csproj" >&2; ls "$F"/*.csproj >&2; exit 1; }
dotnet build "$F/FNA.Core.csproj" -c Release -o "$CACHE/build/FNA.dll" -v q -nologo \
    "-p:PathMap=$F=/fna" -p:Deterministic=true -p:DebugType=none
cp "$CACHE/build/FNA.dll/FNA.dll" "$STAGE/fna/FNA.dll"
lic FNA "$F"; lic FNA3D "$F/lib/FNA3D"; lic FAudio "$F/lib/FAudio"; lic Theorafile "$T"
[ -d "$F/lib/FNA3D/MojoShader" ] && lic MojoShader "$F/lib/FNA3D/MojoShader"
for d in ogg vorbis theora; do [ -d "$T/lib/$d" ] && lic "lib$d" "$T/lib/$d"; done

# FNA.NetStub (MS-PL): XNA's GamerServices and Net as stubs; its project references ../FNA/FNA.Core.csproj
clone https://github.com/FNA-XNA/FNA.NetStub.git FNA.NetStub "$NETSTUB_REF"
[[ "$NETSTUB_REF" =~ ^[0-9a-f]{40}$ ]] || echo "fnalibs: FNA.NetStub was built from $NETSTUB_REF, not a pinned commit (VERSIONS.txt names the one used)"
NS="$(ls "$CACHE"/FNA.NetStub/*.Core.csproj | head -1)"
dotnet build "$NS" -c Release -o "$CACHE/build/NetStub" -v q -nologo "-p:PathMap=$CACHE=/fnalibs" -p:Deterministic=true -p:DebugType=none
cp "$CACHE/build/NetStub/FNA.NetStub.dll" "$STAGE/fna/FNA.NetStub.dll"
lic FNA.NetStub "$CACHE/FNA.NetStub"
for f in "$STAGE"/fna/*.dll; do
    if grep -q -a -F "$HOME" "$f"; then echo "fnalibs: $(basename "$f") holds a build-machine path" >&2; exit 1; fi
done

# OpenAL Soft (LGPL-2.0-or-later, loaded at run time, never linked in) for MonoGame
clone https://github.com/kcat/openal-soft.git openal-soft "$OPENAL_TAG"
cmake -S "$CACHE/openal-soft" -B "$CACHE/build/openal" "${CM[@]}" -DALSOFT_UTILS=OFF -DALSOFT_EXAMPLES=OFF -DALSOFT_TESTS=OFF \
      -DALSOFT_INSTALL_CONFIG=OFF -DALSOFT_INSTALL_HRTF_DATA=OFF -DALSOFT_INSTALL_AMBDEC_PRESETS=OFF >/dev/null
cmake --build "$CACHE/build/openal" -j "$JOBS" >/dev/null
OAL="$(ls "$CACHE"/build/openal/libopenal.1.*.dylib | head -1)"
lic OpenAL-Soft "$CACHE/openal-soft"

# MonoGame DesktopGL: the managed assembly from MonoGame's own NuGet package (the same build a DesktopGL game ships);
# its native libraries are ours (universal, from source) under the names the package gives them, which are the names
# MonoGame asks for. A package's SHA-512 is recorded the first time and checked every time after (monogame.sha512).
PINS="$KIT/fnalibs-monogame.sha512"; touch "$PINS"
for v in $MONOGAME_VERSIONS; do
    id=monogame.framework.desktopgl; z="$CACHE/$id.$v.nupkg"
    if [ ! -f "$z" ]; then
        curl -fsSL --max-time 300 -o "$z.part" "https://api.nuget.org/v3-flatcontainer/$id/$v/$id.$v.nupkg" \
            || { echo "fnalibs: could not download MonoGame DesktopGL $v" >&2; exit 1; }
        mv "$z.part" "$z"
    fi
    h="$(shasum -a 512 "$z" | cut -d' ' -f1)"; pin="$(awk -v k="$v" '$1 == k {print $2}' "$PINS")"
    if [ -z "$pin" ]; then echo "$v $h" >> "$PINS"; echo "fnalibs: MonoGame $v: SHA-512 recorded (first fetch): $h"
    elif [ "$pin" != "$h" ]; then echo "fnalibs: MonoGame $v does not match its recorded SHA-512" >&2; exit 1; fi
    x="$CACHE/mg-$v"; rm -rf "$x"; mkdir -p "$x"; unzip -q "$z" -d "$x"
    dll="$(ls "$x"/lib/net*/MonoGame.Framework.dll 2>/dev/null | sort | tail -1)"
    [ -n "$dll" ] || { echo "fnalibs: MonoGame $v package has no lib/net*/MonoGame.Framework.dll" >&2; exit 1; }
    o="$STAGE/monogame/$v"; mkdir -p "$o/osx"; cp "$dll" "$o/MonoGame.Framework.dll"
    names="$(ls "$x"/runtimes/osx/native/ 2>/dev/null || true)"
    [ -n "$names" ] || names="libSDL2-2.0.0.dylib libopenal.1.dylib"   # older packages kept natives elsewhere
    for n in $names; do
        case "$n" in
            *SDL2*) cp "$STAGE/osx/libSDL2-2.0.0.dylib" "$o/osx/$n" ;;
            *openal*|*soft_oal*) cp -L "$OAL" "$o/osx/$n" ;;
            *) echo "fnalibs: MonoGame $v ships $n, which this kit does not build" >&2; exit 1 ;;
        esac
        fix "$o/osx/$n" "$n"
    done
    echo "MonoGame.Framework.DesktopGL $v nupkg-sha512 $h natives: $names" >> "$STAGE/VERSIONS.txt"
    ls "$x"/LICENSE* >/dev/null 2>&1 && lic MonoGame "$x"
done

{ echo "FNA, FNA.NetStub, MonoGame: MS-PL. SDL2, FNA3D, FAudio, Theorafile, MojoShader: zlib."
  echo "libogg, libvorbis, libtheora: BSD-3-Clause. OpenAL Soft: LGPL-2.0-or-later (a separate library loaded at run"
  echo "time; its source is the tag above at https://github.com/kcat/openal-soft)."; } > "$STAGE/LICENSES/SUMMARY.txt"

rm -rf "$KIT/fnalibs.old"; [ -d "$KIT/fnalibs" ] && mv "$KIT/fnalibs" "$KIT/fnalibs.old"
mv "$STAGE" "$KIT/fnalibs"; rm -rf "$KIT/fnalibs.old"
echo "fnalibs: done -> $KIT/fnalibs"; cat "$KIT/fnalibs/VERSIONS.txt"; lipo -info "$KIT"/fnalibs/osx/*.dylib
