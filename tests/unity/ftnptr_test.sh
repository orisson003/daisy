#!/bin/bash
# Marshal's function-pointer hooks (tools/unity_gen.py thunks for a one-delegate census) on x86_64.
cd "$(dirname "$0")/../.." || exit 1
B="${TMPDIR:?}/daisy-ftnptr"; mkdir -p "$B"
python3 -I -c 'import sys; sys.path.insert(0, "tools"); import unity_gen
t, rep = unity_gen.thunks_c([], [], delegates=[("Game.Native/Callback", "i(ii)"), ("Game.Other", "v(@[v()])")])
assert rep["delegate_types"] == 1 and rep["delegate_types_undecidable"] == ["Game.Other"], rep
open(sys.argv[1], "w").write(t)' "$B/mono_thunks.c" || exit 1
clang -arch x86_64 -O1 -Wno-everything -Iw64 -o "$B/t" tests/unity/ftnptr_test.c "$B/mono_thunks.c" || exit 1
"$B/t"
