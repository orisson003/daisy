#!/bin/bash
# tests/regress13/table.sh <work folder or results.tsv>...: the results of several regression runs (one per Mac:
# tests/regress13/run.sh --final on Apple silicon and on Intel) side by side, one line per check, one column per run,
# headed by the run's host line (its run-info.txt). A check missing from a run shows "-". Exit 0 when no run has a
# FAIL or an UNKNOWN, 1 when one has a FAIL, 2 when only UNKNOWNs are left, 3 on bad arguments.
[ $# -ge 1 ] || { sed -n '2,5p' "$0"; exit 3; }
files=(); heads=()
for a in "$@"; do
    f="$a"; [ -d "$a" ] && f="$a/results.tsv"
    [ -s "$f" ] || { echo "table.sh: no results at $f" >&2; exit 3; }
    h=$(sed -n 's/^host //p' "$(dirname "$f")/run-info.txt" 2>/dev/null | head -1)
    files+=("$f"); heads+=("${h:-$(basename "$(dirname "$f")")}")
done
for i in "${!files[@]}"; do echo "run $((i + 1)): ${heads[$i]}  (${files[$i]})"; done
awk -F'\t' -v n="${#files[@]}" '
    FNR == 1 { k++ }
    { if (!(($2) in seen)) { seen[$2] = 1; order[++m] = $2 } r[$2, k] = $1 }
    END {
        printf "%-50s", "CHECK"; for (j = 1; j <= n; j++) printf " %-13s", "run " j; printf "\n"
        bad = 0
        for (i = 1; i <= m; i++) {
            c = order[i]; printf "%-50s", c
            for (j = 1; j <= n; j++) { v = ((c, j) in r) ? r[c, j] : "-"; printf " %-13s", v
                if (v == "FAIL") bad = 1; else if (v == "UNKNOWN" && bad == 0) bad = 2 }
            printf "\n"
        }
        exit bad
    }' "${files[@]}" | { read -r hdr; echo "$hdr"; sort; }
rc=${PIPESTATUS[0]}
case $rc in 0) echo "table: every check passed (or stopped by name, or was skipped for that Mac) on every run";;
            1) echo "table: FAIL on at least one run";; *) echo "table: no FAIL, but UNKNOWN left (not a pass)";; esac
exit $rc
