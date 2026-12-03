#!/bin/sh
# Refresh the built-in CA bundle (certs/cacert.pem) from certifi's copy of the Mozilla roots.
set -eu
cd "$(dirname "$0")/.."
URL=${CACERT_URL:-https://raw.githubusercontent.com/certifi/python-certifi/master/certifi/cacert.pem}
curl -fsSL "$URL" -o certs/cacert.pem.new
grep -q "BEGIN CERTIFICATE" certs/cacert.pem.new
mv certs/cacert.pem.new certs/cacert.pem
echo "certs/cacert.pem: $(grep -c 'BEGIN CERTIFICATE' certs/cacert.pem) certificates. Rebuild with make."
