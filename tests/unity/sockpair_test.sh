#!/bin/bash
# curl's Windows socketpair through w64/net.c on this Mac. NETC=<file> builds against another net.c (the control:
# the net.c before the loopback fix must FAIL the 7.80 arm).
cd "$(dirname "$0")/../.." || exit 1
B="${TMPDIR:?}/daisy-sockpair"; mkdir -p "$B"
NETC="${NETC:-w64/net.c}"; cp "$NETC" "$B/net.c" || exit 1
clang -DDAISY_MANAGED -O1 -Wno-unused -Iw64 -o "$B/t" tests/unity/sockpair_test.c "$B/net.c" || exit 1
"$B/t" "${1:-300}"
