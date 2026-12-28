#!/bin/bash
# FILE: toolchain/make_test_tls.sh
# A throwaway CA and a certificate for "localhost" signed by it, for the https_test smoke check
# (the key goes on the disk image: it protects nothing). Made with the host's OpenSSL.
#
# Usage: toolchain/make_test_tls.sh <output directory>

set -euo pipefail

OUT="$1"
OPENSSL="$(command -v /opt/homebrew/opt/openssl@3/bin/openssl || command -v openssl)"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/vos_tls_XXXXXX")"
trap 'rm -rf "${TMP}"' EXIT

mkdir -p "${OUT}"
"${OPENSSL}" req -x509 -newkey rsa:2048 -nodes -keyout "${TMP}/ca.key" -out "${OUT}/ca.pem" -days 3650 \
    -subj "/CN=vOS Test CA" -addext "basicConstraints=critical,CA:TRUE" \
    -addext "keyUsage=critical,keyCertSign" 2>/dev/null
"${OPENSSL}" req -newkey rsa:2048 -nodes -keyout "${OUT}/key.pem" -out "${TMP}/leaf.csr" \
    -subj "/CN=localhost" 2>/dev/null
printf 'subjectAltName=DNS:localhost\nbasicConstraints=CA:FALSE\nextendedKeyUsage=serverAuth\n' > "${TMP}/ext.cnf"
"${OPENSSL}" x509 -req -in "${TMP}/leaf.csr" -CA "${OUT}/ca.pem" -CAkey "${TMP}/ca.key" -CAcreateserial \
    -CAserial "${TMP}/ca.srl" -out "${OUT}/cert.pem" -days 3650 -extfile "${TMP}/ext.cnf" 2>/dev/null
echo "==> test CA and localhost certificate in ${OUT}"
