#!/usr/bin/env bash
# Test the Sentry's real-GPU profiles.
#
#   1. NVIDIA's own profiles, read from the driver source, check as chains
#      with libspdm's own cryptography.
#   2. The Sentry against a mock GPU shaped like a real one, with test keys:
#      Blackwell's shape, Hopper's with the driver's odd requester
#      certificate, and chains that must be refused.
#
# Usage:   ./run_profile_tests.sh        (after ./build.sh)
#
# The mock GPU listens on TCP port 2326, on this machine only.

set -uo pipefail

build="${SENTRY_BUILD_DIR:-$HOME/dblv-build}"
gpu="$build/sentry/mock_gpu"
sentry="$build/sentry/sentry_nv_test"
compare="$build/sentry/sentry_nv_compare"
check="$build/sentry/check_capture"
tests="$build/test-profiles"
nvidia="$build/nvidia-profiles"
logs="$build/sentry/logs"
port=2326

[ -x "$gpu" ] && [ -x "$sentry" ] && [ -x "$check" ] && [ -d "$tests/blackwell" ] \
    || { echo "error: run ./build.sh first" >&2; exit 2; }
mkdir -p "$logs"
cd "$build/spdm-emu/libspdm/unit_test/sample_key" || exit 2

failures=0
number=0

ok()   { echo "    ok    $1"; }
bad()  { echo "    FAIL  $1"; failures=$((failures + 1)); }

echo "== NVIDIA's profiles, from the driver source"
if [ -d "$nvidia" ]; then
    count=0
    for profile in "$nvidia"/*/; do
        if "$check" --profile "$profile" > "$logs/profile-check.log" 2>&1; then
            count=$((count + 1))
        else
            bad "$(basename "$profile"): $(tail -1 "$logs/profile-check.log")"
        fi
    done
    [ "$count" -gt 0 ] && ok "$count profiles: each root signs its family certificate, which signs its chip certificate"
    if [ -f "$nvidia/GH100/requester.key.pem" ] && [ ! -f "$nvidia/GB100/requester.key.pem" ]; then
        ok "only Hopper's profile has the driver's requester identity"
    else
        bad "the requester identity should be in GH100's profile and not GB100's"
    fi
    [ "$(stat -c %s "$nvidia/GH100/requester.der" 2> /dev/null)" = 578 ] \
        && ok "Hopper's requester certificate is the driver's 578 bytes" \
        || bad "Hopper's requester certificate is not 578 bytes"
else
    echo "    skipped: no NVIDIA profiles. Run ./build.sh with DRIVER_DIR set."
fi

# scenario NAME -- MOCK GPU OPTIONS -- SENTRY PROGRAM AND OPTIONS
scenario() {
    local name="$1"; shift; shift
    local gpu_args=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do gpu_args+=("$1"); shift; done
    [ $# -gt 0 ] && shift

    number=$((number + 1))
    echo "$number. $name"
    log="$logs/profile-gpu-$number.log"
    out="$logs/profile-sentry-$number.log"

    timeout 60 "$gpu" --port "$port" "${gpu_args[@]}" > "$log" 2>&1 &
    local gpu_pid=$!
    timeout 40 "$@" --port "$port" > "$out" 2>&1
    code=$?
    wait "$gpu_pid" 2> /dev/null
}

expect_pass() {
    [ "$code" -eq 0 ] && grep -q "^PASS$" "$out" && ok "the Sentry completes: $1" \
        || bad "the Sentry should complete (exit $code): $(grep -m1 "failed" "$out" || tail -1 "$out")"
}

expect_refusal() {      # TEXT that the Sentry's reason must contain
    if [ "$code" -eq 1 ] && grep -q -- "$1" "$out" && ! grep -q "export master key taken" "$out"; then
        ok "the Sentry refuses: $(grep -m1 "failed" "$out")"
    else
        bad "the Sentry should refuse with \"$1\" (exit $code): $(grep -m1 "failed" "$out" || tail -1 "$out")"
    fi
}

expect_same_keys() {
    local ours theirs
    ours="$(grep "fingerprint" "$out")"
    theirs="$(grep "fingerprint" "$log")"
    [ "$(echo "$ours" | wc -l)" -eq 4 ] && [ "$ours" = "$theirs" ] \
        && ok "the Sentry and the mock GPU derive the same four keys" \
        || bad "the Sentry and the mock GPU derive different keys"
}

expect_in() {           # FILE TEXT WHAT
    grep -q -- "$2" "$1" && ok "$3" || bad "$3 (not found: \"$2\")"
}

echo
echo "== the Sentry against a mock GPU shaped like a real one"

scenario "Blackwell's shape" -- --gpu "$tests/blackwell/gpu" -- "$sentry" --profile "$tests/blackwell"
expect_pass "$(grep -m1 "^the GPU sent" "$out" | cut -c1-60)"
expect_same_keys
expect_in "$out" "mutual authentication not offered" "no mutual authentication, as on Blackwell"

scenario "Hopper's shape, SPDM 1.1" -- --gpu "$tests/hopper/gpu" -- "$sentry" --profile "$tests/hopper"
expect_pass "$(grep -m1 "^session" "$out")"
expect_same_keys
expect_in "$log" "the requester offered the expected .*-byte certificate, as plain DER" \
    "the Sentry offered the driver's certificate, as the driver does: plain DER"
expect_in "$log" "the mock supplies the driver's RSA key" "the mock checked the Sentry's signature with the driver's key"

scenario "Hopper's shape, SPDM 1.2" -- --spdm 1.2 --gpu "$tests/hopper/gpu" -- "$sentry" --profile "$tests/hopper"
expect_pass "$(grep -m1 "^connected" "$out" | cut -c1-40)"
expect_same_keys

if [ -x "$compare" ]; then
    scenario "Hopper's shape, every message also framed by NVIDIA's own functions" -- --gpu "$tests/hopper/gpu" -- \
        "$compare" --compare-with-driver --profile "$tests/hopper"
    expect_pass "$(grep -m1 "framed by both" "$out")"
    expect_in "$out" ", 0 differences" "no difference from NVIDIA's framing"
fi

scenario "a profile with another root" -- --gpu "$tests/blackwell/gpu" -- "$sentry" --profile "$tests/other-root"
expect_refusal "do not lead to the OTHER profile's root"

scenario "a profile with another chip certificate" -- --gpu "$tests/blackwell/gpu" -- "$sentry" --profile "$tests/wrong-l3"
expect_refusal "do not lead to the TEST-W3 profile's root"

scenario "a GPU whose leaf another identity certificate signed" -- --gpu "$tests/gpu-broken" -- \
    "$sentry" --profile "$tests/blackwell"
expect_refusal "do not lead to the TEST-BW profile's root"

scenario "a GPU that sends its leaf alone" -- --gpu "$tests/gpu-short" -- "$sentry" --profile "$tests/blackwell"
expect_refusal "the GPU's 1 certificate does not lead"

scenario "Hopper's shape, but the Sentry signs with another key" -- --gpu "$tests/hopper/gpu" -- \
    "$sentry" --profile "$tests/hopper-other-key"
expect_refusal "session failed"

scenario "Hopper's shape, but the Sentry offers another certificate" -- --gpu "$tests/hopper/gpu" -- \
    "$sentry" --profile "$tests/hopper-other-cert"
expect_refusal "session failed"
expect_in "$log" "are not the expected certificate" "the mock GPU refused the certificate"

if [ -d "$nvidia/GH100" ]; then
    scenario "NVIDIA's real Hopper profile against the mock" -- --gpu "$tests/hopper/gpu" -- \
        "$sentry" --profile "$nvidia/GH100"
    expect_refusal "do not lead to the GH100 profile's root"

    scenario "NVIDIA's real Blackwell profile against the mock" -- --gpu "$tests/blackwell/gpu" -- \
        "$sentry" --profile "$nvidia/GB100"
    expect_refusal "do not lead to the GB100 profile's root"
fi

echo
if [ "$failures" -eq 0 ]; then
    echo "all scenarios passed"
else
    echo "$failures checks FAILED. Logs are in $logs"
fi
exit "$((failures != 0))"
