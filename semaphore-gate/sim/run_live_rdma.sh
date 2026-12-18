#!/usr/bin/env bash
# Live rounds over RDMA, with the GPU simulated: sim_live --rdma against
# dblv_live_rdma --rdma, on one Linux machine with software RoCE (rdma_rxe).
#
# Usage:   sudo sim/run_live_rdma.sh [ROUNDS]
#
# Needs: libibverbs-dev, librdmacm-dev, ibverbs-providers (the rxe provider),
# libssl-dev, the rdma_rxe module (Ubuntu: linux-modules-extra-$(uname -r)),
# and dblv_live_rdma from ../sentry/build.sh. Sets up a dummy interface,
# dblv0 with address 10.233.0.1, and a software RDMA device, rxe_dblv, on it.
# Set DBLV_RDMA_ADDRESS to use an RDMA device already set up on an address.
#
# Set DBLV_CARD_ADDRESS to the address of a real RDMA card's interface for a
# third case: the mailbox and the Sentry's area in shared pages from
# ../shmem/dblv_shmem.ko (built and loaded here if it is not loaded; needs the
# kernel's headers), registered by their dma-buf, over the card. That is the
# path a card can write in a confidential VM. Software RDMA takes no dma-buf.
#
# Checks the code over RDMA, not its speed: software RoCE is the kernel
# copying, not a network card writing memory. Its own interface keeps it
# apart from any RDMA card: in a confidential VM a card's writes land in
# bounce buffers, never in the program's memory.

set -uo pipefail

sim="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
top="$(dirname "$sim")"
sentry="$(dirname "$top")/sentry"
live="${DBLV_LIVE_RDMA:-${SENTRY_BUILD_DIR:-$HOME/dblv-build}/sentry/dblv_live_rdma}"
rounds="${1:-2000}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

[ -x "$live" ] || { echo "error: no dblv_live_rdma at $live" >&2; exit 2; }

# Software RDMA on a dummy interface of its own, unless an address is given.
address="${DBLV_RDMA_ADDRESS:-}"
if [ -z "$address" ]; then
    address=10.233.0.1
    if ! ip link show dblv0 > /dev/null 2>&1; then
        ip link add dblv0 type dummy && ip addr add "$address/32" dev dblv0 && ip link set dblv0 up \
            || { echo "error: cannot set up the dummy interface dblv0" >&2; exit 2; }
    fi
    if ! rdma link show 2>/dev/null | grep -q "netdev dblv0"; then
        modprobe rdma_rxe || { echo "error: no rdma_rxe module" >&2; exit 2; }
        rdma link add rxe_dblv type rxe netdev dblv0 || { echo "error: cannot add an rxe device on dblv0" >&2; exit 2; }
    fi
    echo "== RDMA: $(rdma link show | grep "netdev dblv0"), address $address"
else
    echo "== RDMA on $address"
fi

mkdir -p "$work/include/linux/sched"
for header in uvm_global.h uvm_common.h uvm_hal.h uvm_push.h uvm_test.h uvm_va_space.h \
              uvm_mem.h uvm_rm_mem.h uvm_types.h uvm_ioctl.h uvm_channel.h uvm_conf_computing.h \
              linux/delay.h linux/ktime.h linux/mutex.h linux/random.h linux/sched/signal.h linux/uaccess.h; do
    echo '#include "uvm_stubs.h"' > "$work/include/$header"
done

echo "== building sim_live with RDMA"
gcc -O2 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable -D__KERNEL__ -DSIM_LIVE -DWITH_RDMA \
    -I"$work/include" -I"$sim" -I"$top" -I"$sentry" \
    -o "$work/sim_live" "$top/uvm_dblv_gate_test.c" "$sim/sim_gpu.c" "$sim/sim_live.c" \
    "$top/live_link.c" "$top/live_rdma.c" "$sentry/nv_keys.c" -libverbs -lrdmacm -lcrypto -lpthread || exit 1

failures=0
ok()  { echo "    ok    $1"; }
bad() { echo "    FAIL  $1"; failures=$((failures + 1)); }

head -c 32 /dev/urandom > "$work/key"
port=$((20000 + RANDOM % 20000))

echo "1. $rounds live rounds over RDMA, strict, on channel 8"
"$work/sim_live" "$work/key" 8 --rdma "$address" --port "$port" > "$work/host.log" 2>&1 &
host=$!
sleep 1
"$live" "$work/key" 8 --rdma --host "$address" --port "$port" --rounds "$rounds" --gap-us 20 \
    --out "$work/rounds.csv" > "$work/sentry.log" 2>&1
sentry_code=$?
wait "$host"
host_code=$?
sed 's/^/    sentry: /' "$work/sentry.log" | tail -9
grep "^sim_live:\|^live:" "$work/host.log" | sed 's/^/    host:   /'
[ "$sentry_code" -eq 0 ] && grep -q "answers that check: $rounds" "$work/sentry.log" \
    && ok "the Sentry wrote $rounds nonces into the mailbox, and every answer checks" \
    || bad "the Sentry's run failed (exit $sentry_code)"
[ "$host_code" -eq 0 ] && ok "the host ran every round on the Sentry's nonce, none flagged" || bad "the host's run failed (exit $host_code)"

echo "2. the Sentry seals with the wrong channel's key"
port=$((port + 1))
"$work/sim_live" "$work/key" 8 --rdma "$address" --port "$port" --timeout-ms 300 > "$work/host2.log" 2>&1 &
host=$!
sleep 1
"$live" "$work/key" 7 --rdma --host "$address" --port "$port" --rounds 5 --timeout-ms 1000 > "$work/sentry2.log" 2>&1
sentry_code=$?
wait "$host"
host_code=$?
[ "$sentry_code" -ne 0 ] && grep -q "answers that check: 0" "$work/sentry2.log" \
    && ok "no answer checks" || bad "the Sentry should have failed (exit $sentry_code)"
[ "$host_code" -ne 0 ] && grep -q "the test ran 1 of 5 rounds" "$work/host2.log" \
    && ok "the host's run stops at the first round" || bad "the host's run should stop at once: $(grep '^sim_live:' "$work/host2.log")"

if [ -n "${DBLV_CARD_ADDRESS:-}" ]; then
    echo "3. $rounds live rounds over the card at $DBLV_CARD_ADDRESS, both sides in shared pages"
    if [ ! -e /dev/dblv_shmem ]; then
        cp -r "$top/shmem" "$work/shmem" && make -C "$work/shmem" > "$work/shmem.log" 2>&1 \
            && insmod "$work/shmem/dblv_shmem.ko" || { tail -5 "$work/shmem.log"; echo "error: cannot build or load dblv_shmem" >&2; exit 1; }
    fi
    dmesg | grep "dblv_shmem: ready" | tail -1 | sed 's/^/    /'
    port=$((port + 1))
    timeout -k 5 120 "$work/sim_live" "$work/key" 8 --rdma "$DBLV_CARD_ADDRESS" --shared --port "$port" \
        > "$work/host3.log" 2>&1 &
    host=$!
    sleep 1
    timeout -k 5 120 "$live" "$work/key" 8 --rdma --shared --host "$DBLV_CARD_ADDRESS" --port "$port" \
        --rounds "$rounds" --gap-us 20 --out "$work/rounds3.csv" > "$work/sentry3.log" 2>&1
    sentry_code=$?
    wait "$host"
    host_code=$?
    sed 's/^/    sentry: /' "$work/sentry3.log" | tail -10
    grep "^sim_live:\|^live:" "$work/host3.log" | sed 's/^/    host:   /'
    [ "$sentry_code" -eq 0 ] && grep -q "answers that check: $rounds" "$work/sentry3.log" \
        && ok "the card wrote $rounds nonces into the shared mailbox, and every answer checks" \
        || bad "the run over the card failed (exit $sentry_code)"
    [ "$host_code" -eq 0 ] && ok "the host ran every round on the Sentry's nonce" || bad "the host's run failed (exit $host_code)"
fi

echo
[ "$failures" -eq 0 ] && echo "all checks passed" || echo "$failures checks FAILED"
exit $((failures != 0))
