#!/bin/bash
# crypt32 stores, chains and SSL policy (w64/cert.c) on this Mac. Makes its own self-signed server certificate.
cd "$(dirname "$0")/../.." || exit 1
B="${TMPDIR:?}/daisy-cert"; mkdir -p "$B"
/usr/bin/openssl req -x509 -newkey rsa:2048 -nodes -keyout "$B/k.pem" -out "$B/c.pem" -days 30 -subj /CN=daisy.test \
    -addext subjectAltName=DNS:daisy.test -addext extendedKeyUsage=serverAuth 2>/dev/null || exit 1
/usr/bin/openssl x509 -in "$B/c.pem" -outform der -out "$B/c.der" || exit 1
clang -DDAISY_MANAGED -O1 -Wno-unused -Iw64 -framework Security -framework CoreFoundation -o "$B/t" tests/unity/cert_test.c w64/cert.c || exit 1
"$B/t" "$B/c.der"
