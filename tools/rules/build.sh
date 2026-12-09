#!/bin/sh
# tools/rules/build.sh <reversinglabs-yara-rules checkout> <yr> <out.yarc>: the compiled rules malscan.py uses.
# ReversingLabs' rules (MIT) without the "potentially unwanted" set, plus DAISY's EICAR test rule (the scan's positive
# control), compiled by the same yr the kit ships (a compiled file is read only by its own yr version).
set -e
RL="${1:?rules checkout}"; YR="${2:?yr}"; OUT="${3:?out}"; H="$(cd "$(dirname "$0")" && pwd)"
find "$RL/yara" -name '*.yara' ! -path '*/pua/*' | sort > "$OUT.list"
"$YR" compile -w -o "$OUT" "$H/daisy_test.yara" $(cat "$OUT.list")
echo "rules: $(wc -l < "$OUT.list") ReversingLabs files ($(git -C "$RL" rev-parse --short HEAD)) + daisy_test.yara, $("$YR" --version)"
rm -f "$OUT.list"
