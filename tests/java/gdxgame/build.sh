#!/bin/bash
# tests/java/gdxgame/build.sh <out folder> <JDK bin folder>: GdxProbe (a small libGDX 1.12.1 game, LWJGL 3.3.3) as a
# Windows/Linux-only game is distributed: <out>/GdxProbe/GdxProbe.jar (Main-Class, Class-Path lib/...), lib/ with
# libGDX, its sound decoders and LWJGL with LWJGL's Windows and Linux natives only (no Mac build: DAISY must bring
# LWJGL's), and GdxProbe.bat. The jars (jars.txt, Maven Central) are fetched once into ~/Library/Caches/DAISY/test-jars
# and each checked against jars.sha256 before use; a jar that does not match is removed and the build stops.
set -u
here=$(cd "$(dirname "$0")" && pwd); O="${1:?out folder}"; J="${2:?JDK bin folder}"
C="$HOME/Library/Caches/DAISY/test-jars"; M=https://repo1.maven.org/maven2
mkdir -p "$C" "$O" || exit 1
while read -r p; do
    [ -n "$p" ] || continue; f="$C/$(basename "$p")"; want=$(awk -v n="$(basename "$p")" '$2 == n {print $1}' "$here/jars.sha256")
    [ -n "$want" ] || { echo "gdxgame: no pinned hash for $(basename "$p")"; exit 1; }
    if [ ! -f "$f" ]; then curl -sfL --max-time 300 -o "$f.part" "$M/$p" && mv "$f.part" "$f" || { rm -f "$f.part"; echo "gdxgame: could not fetch $M/$p"; exit 1; }; fi
    got=$(shasum -a 256 "$f" | awk '{print $1}')
    [ "$got" = "$want" ] || { rm -f "$f"; echo "gdxgame: $(basename "$p") does not match its pinned hash (removed)"; exit 1; }
done < "$here/jars.txt"
G="$O/GdxProbe"; rm -rf "$G" "$O/cls"; mkdir -p "$G/lib" "$O/cls"
cp $(sed 's|.*/|'"$C"'/|' "$here/jars.txt") "$G/lib/" || exit 1
cp_=$(ls "$G"/lib/*.jar | tr '\n' ':')
"$J/javac" -nowarn -cp "$cp_" -d "$O/cls" "$here/GdxProbe.java" || { echo "gdxgame: GdxProbe.java did not compile"; exit 1; }
{ printf 'Manifest-Version: 1.0\nMain-Class: GdxProbe\nClass-Path:'
  (cd "$G" && ls lib/*.jar) | while read -r l; do printf '  %s\n' "$l"; done; } > "$O/manifest.txt"
"$J/jar" cfm "$G/GdxProbe.jar" "$O/manifest.txt" -C "$O/cls" . || exit 1
printf '@echo off\r\nstart javaw -jar "%%~dp0GdxProbe.jar"\r\n' > "$G/GdxProbe.bat"
echo "gdxgame: built $G ($(ls "$G/lib" | wc -l | tr -d ' ') jars in lib, no Mac natives)"
