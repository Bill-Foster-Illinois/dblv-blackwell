#!/usr/bin/env bash
# Stages 3.3 to 3.5, restart 2, on the GPU VM as root, straight after a restart:
#  3.3  the Sentry runs the GPU's session through the relay and hands the host
#       the whole key (TEST-ONLY), so that the host can seal test nonces too
#  3.4  the GPU's floor: doorbell rounds with the clocks locked
#  3.5  the Sentry's nonces: find the channel, seal 250,000 nonces, run on them, check
#
# Usage:   scripts/gpu/session2-relay-and-floor.sh
# Then restart the VM from the console for session 3.
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"
out="$HOME/dblv-runs/session2-$(date +%H%M%S)"; mkdir -p "$out"
rm -f "$key"
start_gpu --give-host-key

echo "### 3.4 the GPU's floor"
run first-after-load --mode doorbell-both --rounds 1
run doorbell         --mode doorbell      --rounds 100000 --cpu 3
run doorbell-nobar   --mode doorbell      --rounds 100000 --cpu 3 --no-barrier
run both             --mode doorbell-both --rounds 100000 --cpu 3
run both-nobar       --mode doorbell-both --rounds 100000 --cpu 3 --no-barrier

echo "### 3.5 the Sentry's nonces"
run calib --mode doorbell --rounds 16 --channel-index 0 --crypto-out "$out/calib.bin"
"$nonce" find "$key" "$out/calib.bin" || { echo "the channel was not found: stopping"; exit 1; }
"$nonce" prepare "$key" "$out/calib.bin" 250000 "$out/table.bin" "$out/secrets.bin"
run sentry-100k --mode doorbell --rounds 100000 --cpu 3 --channel-index 0 --no-barrier \
    --sentry-nonces "$out/table.bin" --crypto-out "$out/sentry-100k.bin"
"$nonce" check "$key" "$out/secrets.bin" "$out/sentry-100k.bin"
faults
echo "records in $out"
