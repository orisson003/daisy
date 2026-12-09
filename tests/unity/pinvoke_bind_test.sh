#!/bin/bash
# P/Invoke thunk binding and the last error (tools/unity_gen.py thunks_c) on x86_64.
cd "$(dirname "$0")/../.." || exit 1
B="${TMPDIR:?}/daisy-pinvoke"; mkdir -p "$B"
python3 -I -c 'import sys; sys.path.insert(0, "tools"); import unity_gen
t, rep = unity_gen.thunks_c([], [("kernel32.dll", "GetFileAttributesExW", "i(iii)")]); open(sys.argv[1], "w").write(t)' "$B/mono_thunks.c" || exit 1
clang -arch x86_64 -O1 -Wno-everything -Iw64 -o "$B/t" tests/unity/pinvoke_bind_test.c "$B/mono_thunks.c" || exit 1
"$B/t"
