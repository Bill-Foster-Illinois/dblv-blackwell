#!/usr/bin/env bash
# Test the relay with no GPU and no kernel.
#
#   1. The relay's driver code, called directly (relay_harness --unit).
#   2. The Sentry, the relay program and the mock GPU in a chain.
#   3. The same chain with the relay's driver code in it: the Sentry, the
#      relay program, the two driver files, the mock GPU.
#   4. Captures, with the mock GPU shaped like a real one: the relay
#      program's, and the driver's own rebuilt from its log lines, each
#      checked offline against a profile.
#
# Usage:   ./run_relay_tests.sh       (after ../sentry/build.sh and ./build.sh)
#
# The relay listens on TCP port 2324 and the mock GPU on 2325, on this
# machine only. One scenario runs at a time, and each starts its own programs.

set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
build="${SENTRY_BUILD_DIR:-$HOME/dblv-build}"
gpu="$build/sentry/mock_gpu"
sentry="$build/sentry/sentry_nv_test"
compare="$build/sentry/sentry_nv_compare"
relayd="$build/relay/spdm_relayd"
harness="$build/relay/relay_harness"
check="$build/sentry/check_capture"
profiles="$build/test-profiles"
logs="$build/relay/logs"
relay_port=2324
gpu_port=2325

[ -x "$gpu" ] && [ -x "$sentry" ] || { echo "error: run ../sentry/build.sh first" >&2; exit 2; }
[ -x "$relayd" ] && [ -x "$harness" ] || { echo "error: run ./build.sh first" >&2; exit 2; }
mkdir -p "$logs"
cd "$build/spdm-emu/libspdm/unit_test/sample_key" || exit 2     # DMTF's sample certificates and keys

failures=0
number=0

ok()   { echo "    ok    $1"; }
bad()  { echo "    FAIL  $1"; failures=$((failures + 1)); }

echo "== the relay's driver code, called directly"
"$harness" --unit > "$logs/unit.log" 2>&1
unit_code=$?
grep -E "^[0-9]+\. |^    (ok  |FAIL) " "$logs/unit.log"
unit_ok="$(grep -c "^    ok  " "$logs/unit.log")"
unit_bad="$(grep -c "^    FAIL" "$logs/unit.log")"
[ "$unit_code" -eq 0 ] && [ "$unit_bad" -eq 0 ] || failures=$((failures + unit_bad + 1))
echo "    $unit_ok checks passed, $unit_bad failed"

# scenario NAME -- MOCK GPU OPTIONS -- MIDDLE PROGRAM AND OPTIONS -- SENTRY PROGRAM AND OPTIONS
# Leaves the Sentry's exit code in $code and the middle program's in $mid_code,
# and their output in $out (Sentry), $mid (middle) and $log (mock GPU).
scenario() {
    local name="$1"; shift; shift
    local gpu_args=() middle=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do gpu_args+=("$1"); shift; done
    shift
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do middle+=("$1"); shift; done
    shift

    number=$((number + 1))
    echo "$number. $name"
    log="$logs/gpu-$number.log"
    mid="$logs/relay-$number.log"
    out="$logs/sentry-$number.log"

    timeout 60 "$gpu" --port "$gpu_port" "${gpu_args[@]}" > "$log" 2>&1 &
    local gpu_pid=$!
    timeout 50 "${middle[@]}" > "$mid" 2>&1 &
    local mid_pid=$!
    timeout 40 "$@" --port "$relay_port" > "$out" 2>&1
    code=$?
    wait "$mid_pid" 2> /dev/null
    mid_code=$?
    wait "$gpu_pid" 2> /dev/null
}

relay_alone=("$relayd" --mock "127.0.0.1:$gpu_port" --listen "$relay_port")
with_driver_code=("$harness" --mock "127.0.0.1:$gpu_port" --listen "$relay_port")

expect_pass() {
    [ "$code" -eq 0 ] && grep -q "^PASS$" "$out" && ok "the Sentry completes: $1" \
        || bad "the Sentry should complete (exit $code): $(grep -m1 "failed" "$out" || tail -1 "$out")"
}

expect_refusal() {      # TEXT that the Sentry's reason must contain
    if [ "$code" -eq 1 ] && grep -q "$1" "$out" && ! grep -q "export master key taken" "$out"; then
        ok "the Sentry refuses: $(grep -m1 "failed" "$out")"
    else
        bad "the Sentry should refuse with \"$1\" (exit $code): $(tail -2 "$out" | head -1)"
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
    grep -q -- "$2" "$1" && ok "$3" || bad "$3 (not found: \"$2\"; last line: $(tail -1 "$1"))"
}

expect_not_in() {       # FILE TEXT WHAT
    grep -q -- "$2" "$1" && bad "$3 (found: \"$2\")" || ok "$3"
}

expect_relay_exit() {   # CODE WHAT
    [ "$mid_code" -eq "$1" ] && ok "$2" || bad "$2 (the relay program returned $mid_code, not $1)"
}

# The check value of the key, as the Sentry, the relay program and the driver each print it.
value_in() { grep -o "check value [0-9a-f]\{16\}" "$1" | head -1; }

# Every frame the Sentry sent must have reached the mock GPU, and no other.
expect_same_frame_count() {
    local relayed received
    relayed="$(grep -o "relay: [0-9]* frames each way" "$mid" | grep -o "[0-9]*")"
    received="$(grep "^frames received" "$log" | grep -o "[0-9]*" | paste -sd+ | bc)"
    [ -n "$relayed" ] && [ "$relayed" = "$received" ] \
        && ok "the relay passed $relayed frames each way, and the mock GPU received $received" \
        || bad "the relay passed \"$relayed\" frames but the mock GPU received \"$received\""
}

echo
echo "== the Sentry, the relay program and the mock GPU"

scenario "a whole session through the relay program" -- --spdm 1.1 -- "${relay_alone[@]}" -- "$sentry"
expect_pass "$(grep -m1 "^connected" "$out")"
expect_same_keys
expect_same_frame_count
expect_relay_exit 0 "the relay program reports no failure"

scenario "the same, with every frame also written to a file" -- --spdm 1.2 -- \
    "${relay_alone[@]}" --capture "$logs/capture.txt" -- "$sentry"
expect_pass "$(grep -m1 "^connected" "$out")"
frames="$(grep -o "relay: [0-9]* frames each way" "$mid" | grep -o "[0-9]*")"
[ "$(grep -c "^> " "$logs/capture.txt")" = "$frames" ] && [ "$(grep -c "^< " "$logs/capture.txt")" = "$frames" ] \
    && ok "the file holds $frames frames each way" || bad "the file does not hold $frames frames each way"
head -1 "$logs/capture.txt" | grep -q "^> [0-9]* 00000000[0-9a-f]\{8\}10000000" \
    && ok "the first is a plain frame in NVIDIA's framing" || bad "the first line is not a plain frame"

scenario "the Sentry's messages checked against NVIDIA's own framing code, through the relay" -- --spdm 1.1 -- \
    "${relay_alone[@]}" -- "$compare" --compare-with-driver
if [ -x "$compare" ]; then
    expect_pass "$(grep -m1 "framed by both" "$out")"
    expect_in "$out" ", 0 differences" "no difference from NVIDIA's framing"
else
    echo "    skipped: sentry_nv_compare was not built"
fi

scenario "the Sentry gives the host a key" -- --spdm 1.1 -- "${relay_alone[@]}" -- "$sentry" --give-host-key
expect_pass "$(grep -m1 "the host was given" "$out")"
[ -n "$(value_in "$out")" ] && [ "$(value_in "$out")" = "$(value_in "$mid")" ] \
    && ok "the relay program received the key the Sentry sent" || bad "the relay program received a different key"

scenario "a GPU that alters a secured message, behind the relay" -- --fault flip-bit -- "${relay_alone[@]}" -- "$sentry"
expect_refusal "0x80020000"

echo
echo "== the same chain with the relay's driver code in it"

scenario "the Sentry runs the session and gives the host the key" -- --spdm 1.1 -- \
    "${with_driver_code[@]}" -- "$sentry" --give-host-key --leave-session-open
expect_pass "$(grep -m1 "the host was given" "$out")"
expect_same_keys
expect_same_frame_count
expect_in "$mid" "the driver's relay returned status 0x0" "the driver goes on starting the GPU"
[ -n "$(value_in "$out")" ] && [ "$(value_in "$out")" = "$(grep "the driver took the key" "$mid" | grep -o "check value [0-9a-f]\{16\}")" ] \
    && ok "the driver holds the key the Sentry sent: $(value_in "$out")" || bad "the driver holds a different key, or none"
session="$(grep -o "^session 0x[0-9a-f]\{8\}" "$out" | grep -o "0x.*")"
expect_in "$mid" "the driver holds session id $session, session established 1, polling 0" \
    "the driver recorded the Sentry's session, $session"
expect_in "$mid" "a second take was refused" "the driver can take the key once"
expect_relay_exit 0 "the relay program reports no failure"

scenario "the same under SPDM 1.2, without mutual authentication" -- --spdm 1.2 --no-mutual-auth -- \
    "${with_driver_code[@]}" -- "$sentry" --no-mutual-auth --give-host-key --leave-session-open
expect_pass "$(grep -m1 "the host was given" "$out")"
expect_in "$mid" "the driver took the key" "the driver holds the key"

scenario "the Sentry runs the session and gives the host every key but one" -- --spdm 1.1 -- \
    "${with_driver_code[@]}" -- "$sentry" --withhold-channel 8 --leave-session-open
expect_pass "$(grep -m1 "the host was given a key package" "$out")"
expect_in "$mid" "the driver's relay returned status 0x0" "the driver goes on starting the GPU"
[ -n "$(value_in "$out")" ] && [ "$(value_in "$out")" = "$(grep "gave the host a key package" "$mid" | grep -o "check value [0-9a-f]\{16\}")" ] \
    && ok "the relay program passed on the package the Sentry made" || bad "the relay program passed on a different package"
expect_in "$mid" "the key it took is all zeros, as it should be" "the driver has no export master key"
label_sent="$(grep "the key cpu_gsp_locked_rpc" "$out" | grep -o "check value [0-9a-f]\{16\}")"
label_held="$(grep "the key cpu_gsp_locked_rpc" "$mid" | grep -o "check value [0-9a-f]\{16\}")"
[ -n "$label_sent" ] && [ "$label_sent" = "$label_held" ] \
    && ok "the driver's GSP key is the Sentry's: $label_held" || bad "the driver's GSP key differs from the Sentry's"
withheld="$(grep "withheld: the host-to-GPU key of copy-engine channel 8" "$out" | grep -o "check value [0-9a-f]\{16\}")"
held="$(grep "host-to-GPU key for the withheld channel" "$mid" | grep -o "check value [0-9a-f]\{16\}")"
[ -n "$withheld" ] && [ -n "$held" ] && [ "$withheld" != "$held" ] \
    && ok "channel 8's host-to-GPU key, $withheld, is not the one the driver holds" \
    || bad "the driver may hold channel 8's host-to-GPU key"
expect_in "$mid" "copy-engine channel 8 got the filler in place of its host-to-GPU key" "channel 8 gets the filler"
expect_in "$mid" "the package keyed 9 copy-engine channels" "the package keys channels 0 to 8, and no more"
expect_in "$mid" "the package has no key Lce02_h2d_kernel, and the driver says so" "a key the package lacks is an error"
expect_relay_exit 0 "the relay program reports no failure"

scenario "the Sentry runs the session and gives the host no key" -- --spdm 1.1 -- \
    "${with_driver_code[@]}" -- "$sentry" --give-no-key --leave-session-open
expect_pass "$(grep -m1 "the host was told" "$out")"
expect_in "$mid" "the driver's relay returned status 0x1b" "the driver gives up on the GPU"
expect_in "$mid" "the driver has no key" "the driver has no key"

scenario "the Sentry does not trust the GPU's certificates" -- --spdm 1.1 -- \
    "${with_driver_code[@]}" -- "$sentry" --wrong-root --give-host-key --leave-session-open
expect_refusal "failed"
expect_not_in "$out" "the host was given" "the Sentry gives the host nothing"
expect_in "$mid" "telling the driver that no key is coming" "the relay program tells the driver"
expect_in "$mid" "the driver has no key" "the driver has no key, and gives up on the GPU"

scenario "a GPU that alters a secured message" -- --fault flip-bit -- \
    "${with_driver_code[@]}" -- "$sentry" --give-host-key --leave-session-open
expect_refusal "0x80020000"
expect_in "$mid" "the driver has no key" "the driver has no key"

scenario "the Sentry hangs up without a last word" -- --spdm 1.1 -- \
    "${with_driver_code[@]}" -- "$sentry" --leave-session-open
expect_pass "the session itself"
expect_in "$mid" "the driver has no key" "the driver has no key"
expect_relay_exit 1 "the relay program reports a failure"

scenario "the Sentry tries to use its session after the driver has gone on" -- --spdm 1.1 -- \
    "${with_driver_code[@]}" -- "$sentry" --give-host-key
expect_in "$out" "end of session failed" "the relay is closed: the Sentry's next message gets no answer"
expect_in "$mid" "the driver took the key" "the driver still holds the key"

echo
echo "== captures, with the mock GPU shaped like a real one"

if [ ! -x "$check" ] || [ ! -d "$profiles/hopper" ]; then
    echo "    skipped: run ../sentry/build.sh to make check_capture and the test profiles"
else
    scenario "Blackwell's shape through the relay program, captured" -- --gpu "$profiles/blackwell/gpu" -- \
        "${relay_alone[@]}" --capture "$logs/capture-bw.txt" -- "$sentry" --profile "$profiles/blackwell"
    expect_pass "$(grep -m1 "^the GPU sent" "$out" | cut -c1-50)"
    "$check" --profile "$profiles/blackwell" "$logs/capture-bw.txt" > "$logs/check-bw.txt" 2>&1
    [ $? -eq 0 ] && grep -q "they lead to its root: OK" "$logs/check-bw.txt" \
        && ok "offline, the captured chain checks against the profile" \
        || bad "offline, the captured chain should check: $(grep -m1 "chain" "$logs/check-bw.txt")"
    grep -q "^capabilities: CT exponent 31, flags 0x000073f2.*: met" "$logs/check-bw.txt" \
        && ok "offline, the capture shows the GPU meets the driver's requirements" \
        || bad "offline, the capture should show the driver's requirements met"
    expect_in "$logs/check-bw.txt" "mutual authentication not requested" "offline, no mutual authentication, as on Blackwell"
    # The same capture with one bit changed in the chain's length field.
    python3 -I - "$logs/capture-bw.txt" "$logs/capture-bad-length.txt" <<'PY'
import sys
out, done = [], False
for line in open(sys.argv[1]).read().splitlines():
    direction, size, data = line.split(" ")
    frame = bytearray.fromhex(data)
    if not done and direction == "<" and len(frame) > 22 and frame[13] == 0x02:   # the first CERTIFICATE answer
        frame[20] ^= 0x01
        done = True
    out.append(f"{direction} {size} {frame.hex()}")
open(sys.argv[2], "w").write("\n".join(out) + "\n")
PY
    "$check" --profile "$profiles/blackwell" "$logs/capture-bad-length.txt" > "$logs/check-length.txt" 2>&1
    [ $? -eq 1 ] && grep -q "length field says" "$logs/check-length.txt" \
        && ok "offline, a chain whose length field is wrong is refused" \
        || bad "offline, a chain whose length field is wrong should be refused"
    "$check" --profile "$profiles/other-root" "$logs/capture-bw.txt" > "$logs/check-other.txt" 2>&1
    [ $? -eq 1 ] && grep -q "REFUSED" "$logs/check-other.txt" \
        && ok "offline, the same capture is refused against another root" \
        || bad "offline, the capture should be refused against another root"

    scenario "Hopper's shape, with the relay's driver code capturing as RmSpdmCapture=1 would" -- \
        --gpu "$profiles/hopper/gpu" -- \
        "${with_driver_code[@]}" --capture "$logs/capture-relayd.txt" -- \
        "$sentry" --profile "$profiles/hopper" --no-extras --give-host-key --leave-session-open
    expect_pass "$(grep -m1 "the host was given" "$out")"
    expect_in "$mid" "the driver took the key" "the driver holds the key"
    if python3 -I "$here/capture_from_log.py" "$mid" --out "$logs/capture-driver.txt" > "$logs/convert.txt" 2>&1; then
        ok "the driver's log lines rebuild into a capture: $(head -1 "$logs/convert.txt")"
    else
        bad "the driver's log lines should rebuild into a capture: $(cat "$logs/convert.txt")"
    fi
    cmp -s "$logs/capture-driver.txt" "$logs/capture-relayd.txt" \
        && ok "the driver's capture is byte for byte the relay program's" \
        || bad "the driver's capture differs from the relay program's"
    "$check" --profile "$profiles/hopper" "$logs/capture-driver.txt" > "$logs/check-h.txt" 2>&1
    [ $? -eq 0 ] && ok "offline, the driver's capture checks against the profile" \
        || bad "offline, the driver's capture should check: $(grep -m1 "chain" "$logs/check-h.txt")"
    expect_in "$logs/check-h.txt" "mutual authentication requested, with an encapsulated request (0x02)" \
        "offline, the capture shows the GPU asking for mutual authentication, as on Hopper"

    grep -v "SPDM capture: 5 < .* 32 " "$mid" > "$logs/driver-log-gap.txt"
    if python3 -I "$here/capture_from_log.py" "$logs/driver-log-gap.txt" --out "$logs/capture-gap.txt" \
            > "$logs/convert-gap.txt" 2>&1; then
        bad "a log with a line missing should be refused"
    else
        ok "a log with a line missing is refused: $(cut -c1-80 "$logs/convert-gap.txt")"
    fi
fi

echo
if [ "$failures" -eq 0 ]; then
    echo "all scenarios passed"
else
    echo "$failures checks FAILED. Logs are in $logs"
fi
exit "$((failures != 0))"
