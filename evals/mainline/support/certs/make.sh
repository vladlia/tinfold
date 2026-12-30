#!/bin/sh
# Makes the certificates that crypto/certificates.tin checks. They are valid from 2026 to
# 2036 unless named otherwise. Run it here; it needs OpenSSL 3.4 or later.
set -eu
# Keys live only in a directory of their own, removed on exit.
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
dates="-not_before 20260101000000Z -not_after 20360101000000Z"
ca_ext='basicConstraints=critical,CA:TRUE
keyUsage=critical,keyCertSign,cRLSign'
leaf_ext() { printf 'basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\nextendedKeyUsage=%s\nsubjectAltName=DNS:%s\n' "$1" "$2"; }

key() { openssl genpkey -quiet $2 -out "$tmp/$1.key"; }
# sign <name> <subject> <issuer> <extensions> [dates] [digest]; KEY names another key
sign() {
    k=${KEY:-$1}
    KEY=
    printf '%s\n' "$4" > "$tmp/ext.cnf"
    openssl req -new -key "$tmp/$k.key" -subj "/CN=$2" -out "$tmp/$1.csr"
    if [ "$3" = self ]; then
        openssl x509 -req -in "$tmp/$1.csr" -key "$tmp/$k.key" ${5:-$dates} -${6:-sha256} -extfile "$tmp/ext.cnf" -out "$1.pem" 2>/dev/null
    else
        openssl x509 -req -in "$tmp/$1.csr" -CA "$3.pem" -CAkey "$tmp/$3.key" ${5:-$dates} -${6:-sha256} -extfile "$tmp/ext.cnf" -out "$1.pem" 2>/dev/null
    fi
}

key root "-algorithm EC -pkeyopt ec_paramgen_curve:P-256"
sign root "Test Root" self "$ca_ext"
key other "-algorithm EC -pkeyopt ec_paramgen_curve:P-384"
sign other "Other Root" self "$ca_ext" "$dates" sha384
key middle "-algorithm RSA -pkeyopt rsa_keygen_bits:2048"
sign middle "Test Middle" root "$ca_ext"
key leaf "-algorithm EC -pkeyopt ec_paramgen_curve:P-384"
sign leaf "Test Leaf" middle "$(leaf_ext serverAuth '*.example.test')" "$dates" sha384
KEY=leaf sign client "Test Leaf" middle "$(leaf_ext clientAuth '*.example.test')"
KEY=leaf sign stranger "Test Leaf" other "$(leaf_ext serverAuth '*.example.test')"
key plain "-algorithm RSA -pkeyopt rsa_keygen_bits:2048"
sign plain "Test Middle" root 'basicConstraints=critical,CA:FALSE'
KEY=leaf sign under_plain "Test Leaf" plain "$(leaf_ext serverAuth '*.example.test')"
KEY=leaf sign odd "Test Leaf" middle "$(leaf_ext serverAuth '*.example.test')
1.2.3.4=critical,ASN1:NULL"
key old_middle "-algorithm EC -pkeyopt ec_paramgen_curve:P-256"
sign old_middle "Test Middle" root "$ca_ext" "-not_before 20200101000000Z -not_after 20250101000000Z"
KEY=leaf sign under_old "Test Leaf" old_middle "$(leaf_ext serverAuth '*.example.test')"
# `middle`'s key, also signed by Other Root: a cross-signed authority.
KEY=middle sign cross "Test Middle" other "$ca_ext"
# An authority that may have none under it, and its own new key, which it signed itself.
key strict "-algorithm EC -pkeyopt ec_paramgen_curve:P-256"
sign strict "Strict CA" root "basicConstraints=critical,CA:TRUE,pathlen:0
keyUsage=critical,keyCertSign"
key renewed "-algorithm EC -pkeyopt ec_paramgen_curve:P-256"
sign renewed "Strict CA" strict "$ca_ext"
KEY=leaf sign under_renewed "Test Leaf" renewed "$(leaf_ext serverAuth '*.example.test')"
# A path length limit that needs two bytes.
key wide "-algorithm EC -pkeyopt ec_paramgen_curve:P-256"
sign wide "Wide CA" root "basicConstraints=critical,CA:TRUE,pathlen:300
keyUsage=critical,keyCertSign"
KEY=leaf sign under_wide "Test Leaf" wide "$(leaf_ext serverAuth '*.example.test')"
cat root.pem other.pem > roots.pem
