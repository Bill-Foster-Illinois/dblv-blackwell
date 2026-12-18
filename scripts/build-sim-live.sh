#!/usr/bin/env bash
# Build sim_live, the simulated GPU's host side, with RDMA, into
# $SENTRY_BUILD_DIR/sim-live/. It stands in for the GPU host in stage 2.
# Needs sentry/build.sh first, and the RDMA libraries (setup-ubuntu.sh --rdma).
set -euo pipefail
top="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build="${SENTRY_BUILD_DIR:-$HOME/dblv-build}"
sg="$top/semaphore-gate"; sim="$sg/sim"; sentry="$top/sentry"; work="$build/sim-live"
mkdir -p "$work/include/linux/sched"
for header in uvm_global.h uvm_common.h uvm_hal.h uvm_push.h uvm_test.h uvm_va_space.h \
              uvm_mem.h uvm_rm_mem.h uvm_types.h uvm_ioctl.h uvm_channel.h uvm_conf_computing.h \
              linux/delay.h linux/ktime.h linux/mutex.h linux/random.h linux/sched/signal.h linux/uaccess.h; do
    echo '#include "uvm_stubs.h"' > "$work/include/$header"
done
gcc -O2 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable -D__KERNEL__ -DSIM_LIVE -DWITH_RDMA \
    -I"$work/include" -I"$sim" -I"$sg" -I"$sentry" \
    -o "$work/sim_live" "$sg/uvm_dblv_gate_test.c" "$sim/sim_gpu.c" "$sim/sim_live.c" \
    "$sg/live_link.c" "$sg/live_rdma.c" "$sentry/nv_keys.c" -libverbs -lrdmacm -lcrypto -lpthread
head -c 32 /dev/urandom > "$work/key"
echo "built $work/sim_live, and a random test key $work/key"
