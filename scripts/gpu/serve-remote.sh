#!/usr/bin/env bash
# Stage 4, on the GPU VM as root, after session 3: wait for one Sentry on
# another machine, and run the rounds it asks for. Started for you by
# scripts/run-remote-rounds.sh.
#
# Usage:   scripts/gpu/serve-remote.sh udp|pull ADDRESS PORT NAME
#   udp    over UDP through the kernel, with the card's port stamps (NETDEV)
#   pull   over RDMA: the mailbox in shared pages; the Sentry pulls the answer
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"
kind=$1; address=$2; port=$3; name=$4
out="$HOME/dblv-runs/remote"; mkdir -p "$out"
common=(--mode doorbell --strict --channel-index 0 --no-barrier --cpu 3 --link-cpu 5 --out "$out/$name.csv")
case "$kind" in
    udp)  exec timeout 300 "$gate/dblv_gate" "${common[@]}" --live "$port" --live-address "$address" --busy-poll --hw-stamps "${NETDEV:-eth0}" ;;
    pull) exec timeout 300 "$gate/dblv_gate_rdma" "${common[@]}" --live-rdma "$port" --live-address "$address" --shared-mailbox ;;
    *) echo "usage: $0 udp|pull ADDRESS PORT NAME" >&2; exit 2 ;;
esac
