#!/bin/bash
# tests/net/culture/run.sh [work dir]: netfix's CultureInfo redirect reaches a LIBRARY of the program's (Greenshot's
# lookup is in Greenshot.Base.dll, not the exe), and the redirected lookup answers as Windows does: every well-formed
# tag gets a culture (one with no data of its own carries the tag in its name and native name, which tells Greenshot
# to read the language file's own name) and nothing is thrown for it. Needs the .NET SDK (dotnet) and net/bin built.
set -u
H=$(cd "$(dirname "$0")/../../.." && pwd); T="$H/tests/net/culture"
W=${1:-$(mktemp -d "${TMPDIR:-/private/var/tmp}/culture.XXXXXX")}; mkdir -p "$W"; W=$(cd "$W" && pwd -P)
bash "$H/tools/preflight.sh" "$H" "$W" dotnet || exit 2   # the machine ready before a long run (tools/preflight.sh)
NB=${DAISY_NET_BIN:-$H/net/bin}
export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1
command -v dotnet >/dev/null || { echo "SKIP: no dotnet"; exit 0; }
[ -x "$NB/netfix" ] && [ -f "$NB/DAISY.Compat.dll" ] || { echo "FAIL: no netfix/DAISY.Compat.dll in $NB (net/build.sh)"; exit 1; }
cp -R "$T/lib" "$T/app" "$W/"
dotnet build "$W/app" -c Release -o "$W/out" -v q -nologo > "$W/build.log" 2>&1 || { echo "FAIL: the fixture did not build"; tail -5 "$W/build.log"; exit 1; }
RT=$(dirname "$(dotnet --list-runtimes | awk '/Microsoft.NETCore.App 8\./ {v=$2; d=$3} END {gsub(/[\[\]]/, "", d); print d "/" v "/x"}')")
{ ls "$RT"/*.dll | grep -v -i 'native\|mscordaccore\|clrjit'; echo "$NB/DAISY.Compat.dll"; } > "$W/refs.txt"
"$NB/netfix" "$W/refs.txt" "$W/fixed" "$W/out/GsLike.dll" "$W/out/GsLike.Base.dll" > "$W/netfix.log" 2>&1 || { echo "FAIL: netfix"; tail -5 "$W/netfix.log"; exit 1; }
cp "$W/out/GsLike.runtimeconfig.json" "$NB/DAISY.Compat.dll" "$W/fixed/"; [ -f "$W/fixed/GsLike.dll" ] || cp "$W/out/GsLike.dll" "$W/fixed/"
(cd "$W/fixed" && DAISY_TRACE_EXCEPTIONS=1 dotnet GsLike.dll > "$W/run.out" 2> "$W/run.err")
F=0
chk() { if grep -qF -- "$2" "$3"; then echo "ok   $1"; else echo "FAIL $1 (want: $2)"; F=$((F + 1)); fi; }
chk "the redirect reached the library" "netfix: GsLike.Base: redirected CultureInfo.GetCultureInfoByIetfLanguageTag x1" "$W/netfix.log"
chk "a 9-letter private-use tag carries its name (Greenshot reads the file's)" "de-x-franconia -> de-x-franconia | Deutsch (de-x-franconia) | details" "$W/run.out"
chk "a tag with no data of its own gets a culture" "zz-QQ -> zz-QQ | Invariant Language (Invariant Country) (zz-QQ) | details" "$W/run.out"
chk "a known tag is that culture" "de-DE -> de-DE | Deutsch (Deutschland)" "$W/run.out"
chk "negative control: a malformed tag still throws, as on Windows" "not a tag -> caught CultureNotFoundException" "$W/run.out"
n=$(grep -c 'daisy: exception' "$W/run.err")
[ "$n" = 1 ] && echo "ok   only the malformed tag threw (1 exception traced)" || { echo "FAIL $n exceptions traced (want 1)"; F=$((F + 1)); }
grep -q 'at System.CultureInfoCompat.GetCultureInfoByIetfLanguageTag' "$W/run.err" && echo "ok   the trace names the redirect's frame" || { echo "FAIL the trace does not name CultureInfoCompat"; F=$((F + 1)); }
echo "culture: $F failed (work: $W)"; exit "$F"
