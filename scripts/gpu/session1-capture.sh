#!/usr/bin/env bash
# Stage 3.2, restart 1, on the GPU VM as root, straight after a restart:
# the driver runs its own SPDM session, as the stock driver would, and logs
# every frame. The Sentry then checks the GPU's certificate chain against
# the chip's profile, offline. Shows that the Sentry accepts this GPU before
# anything depends on it.
#
# Usage:   scripts/gpu/session1-capture.sh
# Then restart the VM from the console for session 2.
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"
out="$HOME/dblv-runs/session1-$(date +%H%M%S)"; mkdir -p "$out"
dmesg -C
"$top/spdm-relay/load.sh" "$driver" --capture > "$out/load.log" 2>&1
timeout 120 nvidia-smi --query-gpu=name --format=csv,noheader
dmesg | python3 "$top/spdm-relay/capture_from_log.py" --out "$out/capture.txt"
"$build/sentry/check_capture" --profile "$profile" "$out/capture.txt" | tee "$out/check.txt"
echo "records in $out"
