#!/bin/bash
# net/build.sh <out dir>: build DAISY.Compat.dll and netfix (universal, NativeAOT) with the .NET 8 SDK.
# DAISY.app's kit carries the two (app/build_app.sh reads them from $DAISY_NET/bin).
set -e; H="$(cd "$(dirname "$0")" && pwd)"; O="${1:?out dir}"; mkdir -p "$O"; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1
dotnet build "$H/compat" -c Release -o "$T/compat" -v q -nologo
for r in osx-x64 osx-arm64; do dotnet publish "$H/fix" -c Release -r $r -o "$T/fix-$r" -v q -nologo; done
cp "$T/compat/DAISY.Compat.dll" "$O/"; lipo -create -output "$O/netfix" "$T/fix-osx-x64/netfix" "$T/fix-osx-arm64/netfix"
lipo -info "$O/netfix"
