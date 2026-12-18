#!/usr/bin/env bash
# Make test profiles shaped like NVIDIA's, with keys made for the purpose,
# and matching folders for the mock GPU.
#
# Usage:   ./make_test_profiles.sh OUT
#
# Like NVIDIA's: a root, a family certificate and a chip certificate in the
# profile; the GPU sends two more, an identity certificate and the leaf it
# signs with; all ECDSA P-384 with SHA-384. For Hopper's shape, the driver's
# identity: a self-signed P-384 certificate, and an RSA-3072 key that it
# does not hold, as in NVIDIA's driver.
#
#   OUT/blackwell, OUT/hopper            good profiles
#   OUT/blackwell/gpu, OUT/hopper/gpu    the mock GPU that matches them
#   OUT/other-root                       a profile with another root
#   OUT/wrong-l3                         the right root and family, another chip certificate
#   OUT/hopper-other-key                 the driver's certificate, but another key
#   OUT/hopper-other-cert                the driver's key, but another certificate
#   OUT/gpu-broken                       a GPU whose leaf another identity certificate signed
#   OUT/gpu-short                        a GPU that sends its leaf alone
#
# Needs openssl. Nothing here is NVIDIA's.

set -euo pipefail

out="${1:?usage: make_test_profiles.sh OUT}"
work="$out/.work"
rm -rf "$out"
mkdir -p "$work"

cat > "$work/ext.cnf" <<'CNF'
[ req ]
distinguished_name = dn
[ dn ]
[ ca ]
basicConstraints = critical, CA:true
keyUsage = critical, keyCertSign, cRLSign, digitalSignature
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid
[ leaf ]
basicConstraints = critical, CA:false
keyUsage = critical, digitalSignature, nonRepudiation
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid
CNF

serial=1000

# cert NAME SUBJECT ISSUER|self ca|leaf
cert() {
    local name="$1" subject="$2" issuer="$3" kind="$4"
    openssl ecparam -name secp384r1 -genkey -noout -out "$work/$name.key" 2> /dev/null
    if [ "$issuer" = self ]; then
        openssl req -new -x509 -key "$work/$name.key" -subj "$subject" -days 36500 -sha384 \
            -config "$work/ext.cnf" -extensions "$kind" -out "$work/$name.pem"
    else
        serial=$((serial + 1))
        openssl req -new -key "$work/$name.key" -subj "$subject" -config "$work/ext.cnf" -out "$work/$name.csr"
        openssl x509 -req -in "$work/$name.csr" -CA "$work/$issuer.pem" -CAkey "$work/$issuer.key" \
            -set_serial "$serial" -days 36500 -sha384 -extfile "$work/ext.cnf" -extensions "$kind" \
            -out "$work/$name.pem" 2> /dev/null
    fi
    openssl x509 -in "$work/$name.pem" -outform der -out "$work/$name.der"
}

cert l1   "/CN=Test Device Identity CA/O=DBLV tests"          self ca
cert l2   "/CN=Test Family Identity/O=DBLV tests"             l1   ca
cert l3   "/CN=Test Chip Provisioner ICA/O=DBLV tests"        l2   ca
cert ik   "/CN=Test GPU Identity Key/O=DBLV tests"            l3   ca
cert ak   "/CN=Test GPU Attestation Key/O=DBLV tests"         ik   leaf

cert b1   "/CN=Other Device Identity CA/O=DBLV tests"         self ca
cert b2   "/CN=Other Family Identity/O=DBLV tests"            b1   ca
cert b3   "/CN=Other Chip Provisioner ICA/O=DBLV tests"       b2   ca
cert l3x  "/CN=Test Chip Provisioner ICA 2/O=DBLV tests"      l2   ca
cert ik2  "/CN=Test GPU Identity Key 2/O=DBLV tests"          l3   ca
cert ak2  "/CN=Test GPU Attestation Key 2/O=DBLV tests"       ik2  leaf

# The driver's identity, shaped like NVIDIA's: a self-signed P-384 certificate, and an RSA key it does not hold.
cert req  "/CN=Test Driver/O=DBLV tests"                      self ca
cert req2 "/CN=Test Driver 2/O=DBLV tests"                    self ca
openssl genrsa -traditional -out "$work/req.rsa.pem" 3072 2> /dev/null
openssl genrsa -traditional -out "$work/req2.rsa.pem" 3072 2> /dev/null

# profile NAME CHIP MUTUAL L1 L2 L3 [REQUESTER_CERT REQUESTER_KEY]
profile() {
    local dir="$out/$1"
    mkdir -p "$dir"
    cp "$work/$4.der" "$dir/l1.der"
    cp "$work/$5.der" "$dir/l2.der"
    cp "$work/$6.der" "$dir/l3.der"
    printf "chip %s\nmutual_auth %s\nsource make_test_profiles.sh: test keys, not NVIDIA's\n" "$2" "$3" > "$dir/profile.txt"
    if [ "$3" = yes ]; then
        cp "$work/$7.der" "$dir/requester.der"
        cp "$work/$8" "$dir/requester.key.pem"
    fi
}

# gpu NAME CHAIN... -- LEAF_KEY [REQUESTER_CERT REQUESTER_KEY]
gpu() {
    local dir="$out/$1"; shift
    mkdir -p "$dir"
    : > "$dir/chain.der"
    while [ "$1" != "--" ]; do cat "$work/$1.der" >> "$dir/chain.der"; shift; done
    shift
    cp "$work/$1.key" "$dir/ak.key.pem"
    if [ $# -ge 3 ]; then
        cp "$work/$2.der" "$dir/requester.der"
        cp "$work/$3" "$dir/requester.key.pem"
    fi
}

profile blackwell         TEST-BW  no  l1 l2 l3
profile hopper            TEST-H   yes l1 l2 l3  req  req.rsa.pem
profile other-root        OTHER    no  b1 b2 b3
profile wrong-l3          TEST-W3  no  l1 l2 l3x
profile hopper-other-key  TEST-HK  yes l1 l2 l3  req  req2.rsa.pem
profile hopper-other-cert TEST-HC  yes l1 l2 l3  req2 req.rsa.pem

gpu blackwell/gpu  ik ak  -- ak
gpu hopper/gpu     ik ak  -- ak  req req.rsa.pem
gpu gpu-broken     ik ak2 -- ak2
gpu gpu-short      ak     -- ak

# Check the good chains here, so that a test failure is not a fault of this script.
openssl verify -x509_strict -CAfile "$work/l1.pem" -untrusted <(cat "$work/l2.pem" "$work/l3.pem" "$work/ik.pem") \
    "$work/ak.pem" > /dev/null
! openssl verify -CAfile "$work/l1.pem" -untrusted <(cat "$work/l2.pem" "$work/l3.pem" "$work/ik.pem") \
    "$work/ak2.pem" > /dev/null 2>&1

rm -rf "$work"
echo "test profiles in $out"
