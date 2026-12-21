#!/usr/bin/env bash
# Stage 1 of live rounds: the Sentry in a process of its own, the GPU
# simulated, UDP on this machine. Builds sim_live, and runs it against
# sentry/dblv_live (built by ../sentry/build.sh).
#
# Usage:   sim/run_live.sh [ROUNDS]
#
# Checks the protocol and the code, not the GPU: the simulated GPU's own
# time is a thread waking up, nothing like a real GPU's.

set -uo pipefail

sim="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
top="$(dirname "$sim")"
sentry="$(dirname "$top")/sentry"
build="${SENTRY_BUILD_DIR:-$HOME/dblv-build}"
live="$build/sentry/dblv_live"
rounds="${1:-2000}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

[ -x "$live" ] || { echo "error: build ../sentry first (./build.sh)" >&2; exit 2; }

mkdir -p "$work/include/linux/sched"
for header in uvm_global.h uvm_common.h uvm_hal.h uvm_push.h uvm_test.h uvm_va_space.h \
              uvm_mem.h uvm_rm_mem.h uvm_types.h uvm_ioctl.h uvm_channel.h uvm_conf_computing.h \
              linux/delay.h linux/ktime.h linux/mutex.h linux/random.h linux/sched/signal.h linux/uaccess.h; do
    echo '#include "uvm_stubs.h"' > "$work/include/$header"
done

echo "== building sim_live"
gcc -O2 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable -D__KERNEL__ -DSIM_LIVE \
    -I"$work/include" -I"$sim" -I"$top" -I"$sentry" \
    -o "$work/sim_live" "$top/uvm_dblv_gate_test.c" "$sim/sim_gpu.c" "$sim/sim_live.c" \
    "$top/live_link.c" "$sentry/nv_keys.c" -lcrypto -lpthread || exit 1

failures=0
ok()  { echo "    ok    $1"; }
bad() { echo "    FAIL  $1"; failures=$((failures + 1)); }

head -c 32 /dev/urandom > "$work/key"
port=$((20000 + RANDOM % 20000))

echo "1. $rounds live rounds, strict, on channel 8"
"$work/sim_live" "$work/key" 8 --port "$port" > "$work/host.log" 2>&1 &
host=$!
sleep 0.5
"$live" "$work/key" 8 --port "$port" --rounds "$rounds" --gap-us 20 --out "$work/rounds.csv" > "$work/sentry.log" 2>&1
sentry_code=$?
wait "$host"
host_code=$?
sed 's/^/    sentry: /' "$work/sentry.log" | tail -9
grep "^sim_live:" "$work/host.log" | sed 's/^/    host:   /'
[ "$sentry_code" -eq 0 ] && grep -q "answers that check: $rounds" "$work/sentry.log" \
    && ok "the Sentry sealed $rounds nonces for the IVs the host posted, and every answer checks" \
    || bad "the Sentry's run failed (exit $sentry_code)"
[ "$host_code" -eq 0 ] && ok "the host ran every round on the Sentry's nonce, none flagged" || bad "the host's run failed (exit $host_code)"
[ "$(wc -l < "$work/rounds.csv")" -eq $((rounds + 1)) ] && ok "one line a round in the Sentry's record" || bad "the Sentry's record is short"

echo "2. the Sentry seals with the wrong channel's key"
port=$((port + 1))
"$work/sim_live" "$work/key" 8 --port "$port" --timeout-ms 300 > "$work/host2.log" 2>&1 &
host=$!
sleep 0.5
"$live" "$work/key" 7 --port "$port" --rounds 5 --timeout-ms 1000 > "$work/sentry2.log" 2>&1
sentry_code=$?
wait "$host"
host_code=$?
[ "$sentry_code" -ne 0 ] && grep -q "answers that check: 0" "$work/sentry2.log" \
    && ok "no answer checks: the GPU could not open the nonce" || bad "the Sentry should have failed (exit $sentry_code)"
[ "$host_code" -ne 0 ] && grep -q "the test ran 1 of 5 rounds" "$work/host2.log" \
    && ok "the host's run stops at the first round" || bad "the host's run should stop at once: $(grep '^sim_live:' "$work/host2.log")"

echo "3. a Sentry that never comes"
port=$((port + 1))
"$work/sim_live" "$work/key" 8 --port "$port" --wait-s 1 > "$work/host3.log" 2>&1
host_code=$?
[ "$host_code" -ne 0 ] && grep -q "no HELLO from a Sentry" "$work/host3.log" \
    && ok "the host gives up before any round is queued" || bad "the host should give up: $(cat "$work/host3.log")"

echo "4. step 4, the plain doorbell: no keys, 200 rounds"
port=$((port + 1))
"$work/sim_live" --plain --port "$port" > "$work/host4.log" 2>&1 &
host=$!
sleep 0.5
"$live" --plain --port "$port" --rounds 200 --gap-us 20 > "$work/sentry4.log" 2>&1
sentry_code=$?
wait "$host"
host_code=$?
[ "$sentry_code" -eq 0 ] && grep -q "answers that check: 200" "$work/sentry4.log" && grep -q "^plain: no keys" "$work/sentry4.log" \
    && ok "the Sentry sent 200 nonces in the clear, and every answer is its nonce" \
    || bad "the plain Sentry's run failed (exit $sentry_code)"
[ "$host_code" -eq 0 ] && ok "the host ran every plain round on the Sentry's nonce, none flagged" \
    || bad "the plain host's run failed: $(grep '^sim_live:' "$work/host4.log")"

echo "5. a plain Sentry against a host that expects keys"
port=$((port + 1))
"$work/sim_live" "$work/key" 8 --port "$port" --timeout-ms 300 > "$work/host5.log" 2>&1 &
host=$!
sleep 0.5
"$live" --plain --port "$port" --rounds 3 --timeout-ms 1000 > "$work/sentry5.log" 2>&1
sentry_code=$?
wait "$host"
[ "$sentry_code" -ne 0 ] && grep -q "answers that check: 0" "$work/sentry5.log" \
    && ok "no answer checks: a nonce in the clear is not one the GPU can open" || bad "the plain Sentry should have failed (exit $sentry_code)"

echo
[ "$failures" -eq 0 ] && echo "all checks passed" || echo "$failures checks FAILED"
exit $((failures != 0))
