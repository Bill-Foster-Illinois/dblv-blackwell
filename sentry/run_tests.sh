#!/usr/bin/env bash
# Run the Sentry against DMTF's SPDM responder emulator, set up to answer as
# NVIDIA's driver expects a GPU to answer, and then set up wrongly in several
# ways that the Sentry must refuse.
#
# Usage:   ./run_tests.sh          (after ./build.sh)
#
# The emulator listens on TCP port 2323 on this machine. One scenario runs at
# a time. Each starts its own emulator and stops it.

set -uo pipefail

build="${SENTRY_BUILD_DIR:-$HOME/dblv-build}"
emu="$build/spdm-emu"
responder="$emu/build/bin/spdm_responder_emu"
sentry="$build/sentry/sentry_emu_test"
logs="$build/sentry/logs"

[ -x "$responder" ] && [ -x "$sentry" ] || { echo "error: run ./build.sh first" >&2; exit 2; }
mkdir -p "$logs"
cd "$emu/libspdm/unit_test/sample_key" || exit 2     # the emulator's sample certificates and keys

# What NVIDIA's driver requires of the GPU (spdmCheckConnection_GH100).
caps=CERT,MEAS_SIG,MEAS_FRESH,ENCRYPT,MAC,KEY_EX,KEY_UPD,ENCAP,MUT_AUTH,HBEAT
nvidia=(--trans MCTP --hash SHA_384 --meas_hash SHA_384 --asym ECDSA_P384 --req_asym RSAPSS_3072
        --dhe SECP_384_R1 --aead AES_256_GCM --key_schedule HMAC_HASH)

failures=0
number=0

ok()   { echo "    ok    $1"; }
bad()  { echo "    FAIL  $1"; failures=$((failures + 1)); }

# scenario NAME -- RESPONDER OPTIONS -- SENTRY OPTIONS
# Leaves the Sentry's exit code in $code, its output in $out, the emulator's log in $log.
scenario() {
    local name="$1"; shift; shift
    local responder_args=() sentry_args=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do responder_args+=("$1"); shift; done
    [ $# -gt 0 ] && shift
    sentry_args=("$@")

    number=$((number + 1))
    echo "$number. $name"
    log="$logs/responder-$number.log"
    out="$logs/sentry-$number.log"

    timeout 60 "$responder" "${responder_args[@]}" > "$log" 2>&1 &
    local responder_pid=$!
    timeout 40 "$sentry" "${sentry_args[@]}" > "$out" 2>&1
    code=$?
    wait "$responder_pid" 2> /dev/null
}

expect_pass() {
    [ "$code" -eq 0 ] && grep -q "^PASS$" "$out" && ok "the Sentry completes: $1" || bad "the Sentry should complete (exit $code): $(tail -2 "$out" | head -1)"
}

expect_refusal() {      # TEXT that the Sentry's reason must contain
    if [ "$code" -eq 1 ] && grep -q "$1" "$out" && ! grep -q "export master key taken" "$out"; then
        ok "the Sentry refuses: $(grep -m1 "failed:" "$out")"
    else
        bad "the Sentry should refuse with \"$1\" (exit $code): $(tail -2 "$out" | head -1)"
    fi
}

# The emulator logs its session secret in its debug output. The first 32 bytes must be the Sentry's key.
expect_same_secret() {
    local theirs ours
    theirs="$(grep -m1 "^export_master_secret" "$log" | sed 's/.* - //' | tr -d ' \r\n' | cut -c1-64)"
    ours="$(grep -m1 "^TEST-ONLY export_master_key" "$out" | awk '{print $3}')"
    [ ${#ours} -eq 64 ] && [ "$ours" = "$theirs" ] && ok "the Sentry's key is the first 32 bytes of the emulator's export master secret" \
        || bad "the Sentry and the emulator hold different secrets"
}

expect_in_log() {       # PATTERN, WHAT
    grep -q "$1" "$log" && ok "$2" || bad "$2"
}

scenario "SPDM 1.1 with mutual authentication, as on Hopper" -- \
    "${nvidia[@]}" --ver 1.1 --cap "$caps" --mut_auth W_ENCAP -- --show-secret
expect_pass "certificates, session, signed measurements, heartbeat, key, end of session"
expect_same_secret
expect_in_log "SPDM_FINISH(0xe5), size (0x1b4)" "the Sentry signed the handshake when the emulator asked it to"

scenario "SPDM 1.2 with mutual authentication" -- \
    "${nvidia[@]}" --ver 1.2 --cap "$caps" --mut_auth W_ENCAP -- --show-secret
expect_pass "the same steps under SPDM 1.2"
expect_same_secret

scenario "SPDM 1.1 without mutual authentication" -- \
    "${nvidia[@]}" --ver 1.1 --cap "$caps" --mut_auth NO -- --show-secret --no-mutual-auth
expect_pass "the same steps with no requester certificate"
expect_same_secret
expect_in_log "SPDM_FINISH(0xe5), size (0x34)" "no signature was asked for or sent"

scenario "Two sessions give two different secrets" -- \
    "${nvidia[@]}" --ver 1.1 --cap "$caps" --mut_auth W_ENCAP -- --show-secret
expect_pass "a fresh session"
first="$(grep -m1 "^TEST-ONLY" "$logs/sentry-1.log")"
again="$(grep -m1 "^TEST-ONLY" "$out")"
[ -n "$first" ] && [ -n "$again" ] && [ "$first" != "$again" ] && ok "the key differs from the first scenario's" || bad "the key repeated"

scenario "A GPU whose certificates lead to another root" -- \
    "${nvidia[@]}" --ver 1.1 --cap "$caps" --mut_auth W_ENCAP -- --wrong-root
expect_refusal "certificate chain"

scenario "A GPU that offers SHA-256 only" -- \
    "${nvidia[@]}" --hash SHA_256 --ver 1.1 --cap "$caps" --mut_auth W_ENCAP --
expect_refusal "connect failed"

scenario "A GPU that offers AES-128 only" -- \
    "${nvidia[@]}" --aead AES_128_GCM --ver 1.1 --cap "$caps" --mut_auth W_ENCAP --
expect_refusal "connect failed"

scenario "A GPU that offers the P-256 curve only for key exchange" -- \
    "${nvidia[@]}" --dhe SECP_256_R1 --ver 1.1 --cap "$caps" --mut_auth W_ENCAP --
expect_refusal "connect failed"

scenario "A GPU without the heartbeat capability" -- \
    "${nvidia[@]}" --ver 1.1 --cap "${caps%,HBEAT}" --mut_auth W_ENCAP --
expect_refusal "responder capabilities"

scenario "A GPU with an extra capability, pre-shared keys" -- \
    "${nvidia[@]}" --ver 1.1 --cap "$caps,PSK" --mut_auth W_ENCAP --
expect_refusal "responder capabilities"

scenario "A GPU that speaks SPDM 1.3 only" -- \
    "${nvidia[@]}" --ver 1.3 --cap "$caps" --mut_auth W_ENCAP --
expect_refusal "SPDM version"

scenario "A GPU that speaks SPDM 1.0 only" -- \
    "${nvidia[@]}" --ver 1.0 --cap CERT,MEAS_SIG,MEAS_FRESH --mut_auth NO --
expect_refusal "connect failed"

echo
if [ "$failures" -eq 0 ]; then
    echo "all scenarios passed"
else
    echo "$failures CHECKS FAILED. Logs are in $logs"
fi
exit $((failures > 0))
