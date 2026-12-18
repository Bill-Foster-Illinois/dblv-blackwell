#!/usr/bin/env bash
# Stage 4, from your own machine: the real GPU timed by a Sentry on another
# machine. HOST_VM (in scripts/config.sh) is the GPU VM, after
# scripts/gpu/session3-withheld-key.sh; SENTRY_VM is a CPU VM on the same
# private network. Copies the session's test-only key to the Sentry, runs the
# rounds, and copies the records to $RESULTS/stage4-<time>/.
#
# Usage:   scripts/run-remote-rounds.sh
#
# The GPU's runner is strict: a round whose nonce never arrives stops the
# GPU's channel, and the GPU then needs a restart. So UDP runs first, then RDMA.
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/lib.sh"
out="$RESULTS/stage4-$stamp"; mkdir -p "$out"
repo=/root/dblv-blackwell          # where the repository sits on the GPU VM
channel=8

copy_from "$HOST_VM" /root/dblv-build/dblv-key "$out/.gpukey"
copy_to "$SENTRY_VM" /root/ "$out/.gpukey" "$build/sentry/dblv_live" "$build/sentry/dblv_live_rdma"
rm -f "$out/.gpukey"
ssh_to "$SENTRY_VM" "mkdir -p /root/remote"
port=$((3300 + RANDOM % 2000))

# rounds NAME udp|pull ROUNDS GAP_US "EXTRA SENTRY OPTIONS"
rounds() {
    port=$((port + 1))
    ssh_to "$HOST_VM" "(NETDEV=$NETDEV $repo/scripts/gpu/serve-remote.sh $2 $HOST_PRIVATE $port $1 > /root/dblv-runs/remote-$1.log 2>&1 &)"
    sleep 2
    local sentry="./dblv_live_rdma .gpukey $channel --pull"
    [ "$2" = udp ] && sentry="./dblv_live .gpukey $channel --busy-poll --hw-stamps $NETDEV"
    echo "== $1: $2, $3 rounds, gap $4 us $5"
    ssh_to "$SENTRY_VM" "cd /root; timeout 280 $sentry --host $HOST_PRIVATE --port $port --rounds $3 --gap-us $4 --cpu 2 $5 --out remote/$1.csv > remote/$1.log 2>&1; grep -vE '^the runner|^connected|found to doorbell|answer to sent' remote/$1.log"
    sleep 2
    ssh_to "$HOST_VM" "grep -E 'rounds run|doorbell to encrypted|error' /root/dblv-runs/remote-$1.log; echo faults: \$(dmesg | grep -i 'xid\|fault' | grep -vc defaulting)"
}

rounds udp-gap0      udp  20000   0 ""
rounds udp-gap100    udp  10000 100 ""
rounds pull-short    pull   200   0 ""
rounds pull-gap0     pull 20000   0 ""
rounds pull-gap100   pull 10000 100 ""
rounds pull-warmup2  pull 10000 100 "--warmup 2"

copy_from "$SENTRY_VM" "/root/remote/*" "$out/"
ssh_to "$SENTRY_VM" "rm -f /root/.gpukey"
echo "records copied to $out; the key was removed from the Sentry's VM"
