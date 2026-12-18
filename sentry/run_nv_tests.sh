#!/usr/bin/env bash
# Run the Sentry against the mock GPU, with every message in NVIDIA's framing.
# First the mock GPU behaves, then it misbehaves in ways the Sentry must refuse.
# Then the same again with every message also framed by NVIDIA's own functions.
#
# Usage:   ./run_nv_tests.sh          (after ./build.sh)
#
# The mock GPU listens on TCP port 2324 on this machine only. One scenario
# runs at a time. Each starts its own mock GPU, which exits when the Sentry
# hangs up.

set -uo pipefail

build="${SENTRY_BUILD_DIR:-$HOME/dblv-build}"
gpu="$build/sentry/mock_gpu"
sentry="$build/sentry/sentry_nv_test"
compare="$build/sentry/sentry_nv_compare"
logs="$build/sentry/logs"

[ -x "$gpu" ] && [ -x "$sentry" ] || { echo "error: run ./build.sh first" >&2; exit 2; }
mkdir -p "$logs"
cd "$build/spdm-emu/libspdm/unit_test/sample_key" || exit 2     # DMTF's sample certificates and keys

failures=0
number=0

ok()   { echo "    ok    $1"; }
bad()  { echo "    FAIL  $1"; failures=$((failures + 1)); }

# scenario NAME -- MOCK GPU OPTIONS -- SENTRY PROGRAM AND OPTIONS
# Leaves the Sentry's exit code in $code, its output in $out, the mock GPU's log in $log.
scenario() {
    local name="$1"; shift; shift
    local gpu_args=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do gpu_args+=("$1"); shift; done
    [ $# -gt 0 ] && shift

    number=$((number + 1))
    echo "$number. $name"
    log="$logs/nv-gpu-$number.log"
    out="$logs/nv-sentry-$number.log"

    timeout 60 "$gpu" "${gpu_args[@]}" > "$log" 2>&1 &
    local gpu_pid=$!
    timeout 40 "$@" > "$out" 2>&1
    code=$?
    wait "$gpu_pid" 2> /dev/null
}

expect_pass() {
    [ "$code" -eq 0 ] && grep -q "^PASS$" "$out" && ok "the Sentry completes: $1" \
        || bad "the Sentry should complete (exit $code): $(grep -m1 "failed:" "$out" || tail -1 "$out")"
}

expect_refusal() {      # TEXT that the Sentry's reason must contain
    if [ "$code" -eq 1 ] && grep -q "$1" "$out" && ! grep -q "export master key taken" "$out"; then
        ok "the Sentry refuses: $(grep -m1 "failed:" "$out")"
    else
        bad "the Sentry should refuse with \"$1\" (exit $code): $(tail -2 "$out" | head -1)"
    fi
}

# Both ends print fingerprints of four keys derived from the session secret. They must be the same four.
expect_same_keys() {
    local ours theirs
    ours="$(grep "fingerprint" "$out")"
    theirs="$(grep "fingerprint" "$log")"
    [ "$(echo "$ours" | wc -l)" -eq 4 ] && [ "$ours" = "$theirs" ] \
        && ok "the Sentry and the mock GPU derive the same four keys" \
        || bad "the Sentry and the mock GPU derive different keys"
}

expect_frames() {       # what the mock GPU must have received, as it prints it
    grep -q "^frames received: $1\$" "$log" && ok "the mock GPU received $1" \
        || bad "the mock GPU should have received $1, but: $(grep "^frames received" "$log")"
}

# With every message framed twice, no frame may differ and none may be judged differently.
expect_no_differences() {
    local line
    line="$(grep -m1 "^framed by both" "$out")"
    if [ -n "$line" ] && echo "$line" | grep -q ", 0 differences$" && ! echo "$line" | grep -q ": 0 messages sent"; then
        ok "${line#framed by both the Sentry\'s code and NVIDIA\'s: }"
    else
        bad "the Sentry's framing and NVIDIA's disagree: ${line:-no count printed} $(grep -m1 "FRAMING DIFFERS" "$out")"
    fi
}

all="certificates, session, measurements, heartbeat, NVIDIA command, key update, key, end of session"

run_all() {             # the Sentry program and its options
    scenario "SPDM 1.1 with mutual authentication, as on Hopper" -- --spdm 1.1 -- "$@"
    expect_pass "$all"
    expect_same_keys
    expect_frames "6 plain, 13 secured, 1 application"
    [ $# -gt 1 ] && expect_no_differences

    scenario "SPDM 1.2 with mutual authentication" -- --spdm 1.2 -- "$@"
    expect_pass "the same steps under SPDM 1.2"
    expect_same_keys
    [ $# -gt 1 ] && expect_no_differences

    scenario "SPDM 1.1 without mutual authentication" -- --spdm 1.1 --no-mutual-auth -- "$@" --no-mutual-auth
    expect_pass "the same steps with no requester certificate"
    expect_same_keys
    [ $# -gt 1 ] && expect_no_differences

    scenario "A header with the wrong version" -- --fault bad-version -- "$@"
    expect_refusal "connect failed"
    [ $# -gt 1 ] && expect_no_differences

    scenario "A header that claims more bytes than arrived" -- --fault bad-size -- "$@"
    expect_refusal "connect failed"
    [ $# -gt 1 ] && expect_no_differences

    scenario "A header with an unknown message type" -- --fault bad-type -- "$@"
    expect_refusal "connect failed"
    [ $# -gt 1 ] && expect_no_differences

    scenario "One bit changed in a secured message" -- --fault flip-bit -- "$@"
    expect_refusal "session failed"
    [ $# -gt 1 ] && expect_no_differences

    scenario "A secured message sent twice" -- --no-mutual-auth --fault replay -- "$@" --no-mutual-auth
    expect_refusal "heartbeat failed"
    [ $# -gt 1 ] && expect_no_differences
}

echo "== The Sentry's own framing"
run_all "$sentry"

scenario "More bytes than the shared buffer holds" -- --fault too-long -- "$sentry"
expect_refusal "connect failed"

scenario "A GPU whose CT exponent is 30, not 31" -- --ct-exponent 30 -- "$sentry"
expect_refusal "CT exponent"

# TEST-ONLY: the key file for dblv_nonce holds this session's key, and only its owner can read it.
keyfile="$logs/nv-key-out.bin"
rm -f "$keyfile"
scenario "The key written for dblv_nonce" -- -- "$sentry" --key-out "$keyfile"
expect_pass "$all, and the key file"
if [ -f "$keyfile" ] && [ "$(stat -c %s "$keyfile")" -eq 32 ] && [ "$(stat -c %a "$keyfile")" = "600" ]; then
    ok "the key file is 32 bytes, readable by its owner only"
else
    bad "the key file should be 32 bytes with mode 600"
fi
if [ -x "$build/sentry/dblv_nonce" ] &&
   [ "$("$build/sentry/dblv_nonce" fingerprints "$keyfile")" = "$(grep "first channel" "$log")" ]; then
    ok "dblv_nonce derives from it the first channel's keys that the mock GPU holds"
else
    bad "the key file does not give the mock GPU's first channel keys"
fi
rm -f "$keyfile"

echo
if [ -x "$compare" ]; then
    echo "== The same, with every message also framed by NVIDIA's own functions"
    run_all "$compare" --compare-with-driver
else
    echo "== sentry_nv_compare was not built, so the framing was not checked against NVIDIA's functions"
    failures=$((failures + 1))
fi

echo
if [ "$failures" -eq 0 ]; then
    echo "all scenarios passed"
else
    echo "$failures CHECKS FAILED. Logs are in $logs"
fi
exit $((failures > 0))
