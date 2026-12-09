#!/bin/bash
# netfix's runtime directives for settings binders (Greenshot's IniValue): a library with settings-attributed List,
# Dictionary, Color, a struct with a [TypeConverter], and an enum list, plus one non-settings List<int> that must NOT be
# asked for. Builds the library and netfix (dotnet), runs netfix, checks the directives.
set -u; H="$(cd "$(dirname "$0")/../../.." && pwd)"; T="${TMPDIR:?}/daisy-settings-rd"; rm -rf "$T"; mkdir -p "$T"
export PATH="$HOME/.dotnet:$PATH" DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1
dotnet build "$(dirname "$0")" -c Release -o "$T/lib" -v q -nologo >/dev/null || { echo "FAIL library build"; exit 1; }
dotnet build "$H/net/fix" -c Release -o "$T/nf" -v q -nologo >/dev/null || { echo "FAIL netfix build"; exit 1; }
R=$(ls -d "$HOME"/.dotnet/shared/Microsoft.NETCore.App/8.* | tail -1); ls "$R"/*.dll > "$T/refs.txt"; mkdir -p "$T/fixed"
NETFIX_RDXML="$T/rd.xml" NETFIX_PROGRAM=SetLib dotnet "$T/nf/netfix.dll" "$T/refs.txt" "$T/fixed" "$T/lib/SetLib.dll" >/dev/null 2>&1
f=0; chk() { if grep -qF -- "$2" "$T/rd.xml"; then r=1; else r=0; fi; if [ "$r" = "$1" ]; then echo "ok   $3"; else echo "FAIL $3"; f=$((f+1)); fi; }
chk 1 'List`1[[System.String,System.Private.CoreLib]]" Dynamic="Required All"' "a settings List<string> is asked for whole"
chk 1 'List`1+Enumerator[[System.String,System.Private.CoreLib]]' "... with its enumerator"
chk 1 'Dictionary`2+KeyCollection+Enumerator[[System.String,System.Private.CoreLib],[System.String,System.Private.CoreLib]]' "a settings Dictionary<string,string> with its keys' enumerator (IniValue.Write)"
chk 1 '<Type Name="System.Drawing.Color" Dynamic="Required All" />' "a settings Color, in System.Drawing.Primitives"
chk 1 '<Type Name="SetLib.PtConverter" Dynamic="Required All" />' "a settings struct's [TypeConverter] type"
chk 0 'List`1[[System.Int32,System.Private.CoreLib]]' "negative: a List<int> with no settings attribute is not asked for"
echo "$f failed"; exit $((f != 0))
