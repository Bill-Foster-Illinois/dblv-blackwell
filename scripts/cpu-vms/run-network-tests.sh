#!/usr/bin/env bash
# Stage 2, from your own machine: the network alone, between two CPU VMs,
# with the GPU simulated (sim_live answers in place on HOST_VM; the Sentry,
# dblv_live_rdma, runs on SENTRY_VM). Reads scripts/config.sh. Copies the
# Sentry's records to $RESULTS/stage2-<time>/.
#
# Usage:   scripts/cpu-vms/run-network-tests.sh [perftest] [rounds] [idle] [bursts] [udp]
#          (default: all five, in that order; about 30 minutes)
#
# Before: scripts/cpu-vms/setup-vm.sh on both VMs; sentry/build.sh and
# scripts/build-sim-live.sh here, with the RDMA libraries installed.
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
out="$RESULTS/stage2-$stamp"; mkdir -p "$out"
tests=("$@"); [ ${#tests[@]} -gt 0 ] || tests=(perftest rounds idle bursts udp)
device=$(ssh_to "$HOST_VM" "rdma link show | awk '/netdev $NETDEV/ {split(\$2, a, \"/\"); print a[1]}'")
echo "RDMA device on the host VM: $device. Records go to $out"

copy_to "$HOST_VM" /root/ "$build/sim-live/sim_live" "$build/sim-live/key"
copy_to "$SENTRY_VM" /root/ "$build/sentry/dblv_live_rdma" "$build/sentry/dblv_live" "$build/sim-live/key" "$top/scripts/summarize.sh"
ssh_to "$SENTRY_VM" "mkdir -p /root/rounds"
port=$((3000 + RANDOM % 2000))

# lat TEST SIZE LABEL [same]: one of NVIDIA's perftest latency tests; "same" runs both ends on HOST_VM
lat() {
    local client=$SENTRY_VM; [ "${4:-}" = same ] && client=$HOST_VM
    port=$((port + 1))
    ssh_to "$HOST_VM" "(timeout 60 taskset -c 3 $1 -d $device -R -n 50000 -s $2 -p $port > /root/srv.log 2>&1 &)"
    sleep 2
    ssh_to "$client" "timeout 50 taskset -c 2 $1 -d \$(rdma link show | awk '/netdev $NETDEV/ {split(\$2, a, \"/\"); print a[1]}') -R -n 50000 -s $2 -p $port $HOST_PRIVATE" |
        awk -v l="$3" -v s="$2" '$1 == s && NF >= 9 { printf "%-40s min %6.2f  typical %6.2f  99%% %6.2f  (us, as reported)\n", l, $3, $5, $8 }'
    sleep 2
}

# run NAME ROUNDS GAP_US "SENTRY OPTIONS" ["HOST OPTIONS"]: live rounds, simulated GPU in place
run() {
    port=$((port + 1))
    ssh_to "$HOST_VM" "cd /root; (timeout 300 ./sim_live key 8 --rdma $HOST_PRIVATE --port $port --link-cpu 1 --gpu-in-place ${5:-} > host.log 2>&1) > /dev/null 2>&1 &"
    sleep 2
    ssh_to "$SENTRY_VM" "cd /root; timeout 280 ./dblv_live_rdma key 8 --rdma --host $HOST_PRIVATE --port $port --rounds $2 --gap-us $3 --cpu 2 $4 --out rounds/$1.csv > rounds/$1.log 2>&1;
        printf '%-36s %s | %s\n' '$1' \"\$(grep -o 'answers that check: [0-9]*' rounds/$1.log)\" \"\$(bash summarize.sh rounds/$1.csv)\""
    sleep 1
}

for t in "${tests[@]}"; do
    case "$t" in
    perftest)
        echo "== 2.2 the cards alone: NVIDIA's perftest (write and send report half the round trip; read, one whole read)"
        lat ib_write_lat 8 "write, between the VMs"
        lat ib_send_lat 8 "send, between the VMs"
        lat ib_read_lat 8 "read, between the VMs"
        lat ib_write_lat 8 "write, within the host VM" same ;;
    rounds)
        echo "== 2.3 live rounds, simulated GPU: the Sentry writes, then pulls"
        run push-gap0 20000 0 ""
        run pull-gap0 20000 0 "--pull" ;;
    idle)
        echo "== 2.4 idle gaps, and warm-up reads before each nonce"
        for gap in 0 20 50 100 1000; do run "gap-$gap" 10000 $gap ""; done
        run gap100-warmup2 10000 100 "--warmup 2"
        for delay in 5 10 20; do run "gap200-warmup2-wait$delay" 10000 200 "--warmup 2 --warmup-delay-us $delay"; done ;;
    bursts)
        echo "== 2.4 bursts of 1,010 rounds, back to back; take rounds 11 on"
        for b in 1 2 3 4 5; do run "burst-$b" 1010 0 ""; sleep 3; done
        ssh_to "$SENTRY_VM" "cd /root/rounds; head -1 burst-1.csv > bursts.csv; for b in 1 2 3 4 5; do tail -n +12 burst-\$b.csv >> bursts.csv; done; echo \"all bursts, rounds 11 on: \$(bash ../summarize.sh bursts.csv)\"" ;;
    udp)
        echo "== 2.5 UDP through the kernel, with the cards' port stamps on both sides"
        port=$((port + 1))
        ssh_to "$HOST_VM" "cd /root; (timeout 200 ./sim_live key 8 --address $HOST_PRIVATE --port $port --link-cpu 1 --gpu-in-place --busy-poll --hw-stamps $NETDEV > host.log 2>&1) > /dev/null 2>&1 &"
        sleep 2
        ssh_to "$SENTRY_VM" "cd /root; timeout 190 ./dblv_live key 8 --host $HOST_PRIVATE --port $port --rounds 20000 --gap-us 0 --cpu 2 --busy-poll --hw-stamps $NETDEV --out rounds/udp-hw.csv > rounds/udp-hw.log 2>&1; grep -E 'answers that|nonce sent to|port|own|wire' rounds/udp-hw.log" ;;
    *) echo "unknown test $t" >&2; exit 2 ;;
    esac
done

copy_from "$SENTRY_VM" "/root/rounds/*" "$out/"
echo "records copied to $out"
