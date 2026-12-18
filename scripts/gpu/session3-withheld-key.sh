#!/usr/bin/env bash
# Stages 3.6 to 3.8 and 4.1, restart 3, on the GPU VM as root, straight after a restart:
#  3.6  the Sentry runs the session and withholds channel 8's host-to-GPU key;
#       the probe confirms the rounds run on channel 8 and the host lacks its key
#  3.7  strict rounds on the Sentry's nonces only
#  3.8  live rounds: the Sentry, a separate process on this VM, times each round over UDP
#  4.1  load the shared-pages module, for stage 4
# Leaves the GPU ready for stage 4 (scripts/run-remote-rounds.sh, from your machine).
#
# Usage:   scripts/gpu/session3-withheld-key.sh
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"
out="$HOME/dblv-runs/session3-$(date +%H%M%S)"; mkdir -p "$out"
rm -f "$key"
start_gpu --withhold-channel "$CHANNEL"
dmesg | grep "keyed without" | cut -c1-200 || true

echo "### 3.6 the probe: no nonce is sent until it passes"
run probe --mode doorbell-both --probe --rounds 4 --channel-index 0 --crypto-out "$out/probe.bin"
"$nonce" probe "$key" "$CHANNEL" "$out/probe.bin" || { echo "the probe did not pass: stopping"; exit 1; }

echo "### 3.7 strict rounds: the Sentry's nonces only"
"$nonce" prepare-fresh "$key" "$CHANNEL" 250000 "$out/table.bin" "$out/secrets.bin"
run strict-1 --mode doorbell --rounds 1 --channel-index 0 --strict --sentry-nonces "$out/table.bin" --crypto-out "$out/strict-1.bin"
"$nonce" check "$key" "$out/secrets.bin" "$out/strict-1.bin" || { echo "stopping"; exit 1; }
run strict-100k --mode doorbell --rounds 100000 --cpu 3 --channel-index 0 --no-barrier --strict \
    --sentry-nonces "$out/table.bin" --crypto-out "$out/strict-100k.bin"
"$nonce" check "$key" "$out/secrets.bin" "$out/strict-100k.bin"

echo "### 3.8 live rounds, the Sentry on this VM, over UDP"
"$gate/dblv_gate" --mode doorbell --strict --channel-index 0 --no-barrier --cpu 3 --link-cpu 5 \
    --live 2325 --busy-poll --out "$out/live.csv" > "$out/live-host.log" 2>&1 &
host=$!
sleep 1
"$build/sentry/dblv_live" "$key" "$CHANNEL" --busy-poll --rounds 20000 --gap-us 100 --cpu 7 \
    --out "$out/live-sentry.csv" | grep -v "^the runner\|^connected"
wait $host

echo "### 4.1 shared pages, for a card in this confidential VM"
[ -e /dev/dblv_shmem ] || insmod "$gate/shmem/dblv_shmem.ko"
dmesg | grep "dblv_shmem: ready"
faults
echo "records in $out. The key for stage 4 is $key (TEST-ONLY)."
