#!/bin/bash
# The bridge's unitytls table (tools/unity_gen.py TLS_C) against a fake Windows-convention engine. x86_64 only.
cd "$(dirname "$0")/../.." || exit 1
B="${TMPDIR:?}/daisy-tlsbridge"; mkdir -p "$B"
python3 -I -c 'import sys; sys.path.insert(0, "tools"); import unity_gen; open(sys.argv[1], "w").write(unity_gen.TLS_C)' "$B/tls_c.inc" || exit 1
clang -arch x86_64 -O1 -Wall -Wno-unused-function -Wno-unused-variable -I "$B" -o "$B/t" tests/unity/tls_bridge_test.c || exit 1
"$B/t"
