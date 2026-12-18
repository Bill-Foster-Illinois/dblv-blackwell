#!/usr/bin/env bash
# Compile uvm_dblv_gate_test.c in user space against a simulated GPU and run
# the scenarios in sim_gpu.c. Needs only gcc. Also compiles the runner.
#
# Usage:   sim/run_sim.sh
#
# This checks the test's logic and that both programs compile cleanly. It does
# not check the build against the real driver, or how a real GPU behaves.

set -euo pipefail

sim="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
top="$(dirname "$sim")"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

# Every header that the test file includes resolves to the stubs.
mkdir -p "$work/include/linux/sched"
for header in uvm_global.h uvm_common.h uvm_hal.h uvm_push.h uvm_test.h uvm_va_space.h \
              uvm_mem.h uvm_rm_mem.h uvm_types.h uvm_ioctl.h uvm_channel.h uvm_conf_computing.h \
              linux/delay.h linux/ktime.h linux/mutex.h linux/random.h linux/sched/signal.h linux/uaccess.h; do
    echo '#include "uvm_stubs.h"' > "$work/include/$header"
done

flags="-O2 -g -Wall -Wextra -Werror -Wdeclaration-after-statement"

echo "== compiling the test against the simulated GPU"
gcc $flags -D__KERNEL__ -I"$work/include" -I"$sim" -I"$top" \
    -o "$work/sim" "$top/uvm_dblv_gate_test.c" "$sim/sim_gpu.c" -lpthread

echo "== compiling the runner"
gcc $flags -o "$work/dblv_gate" "$top/dblv_gate.c" "$top/live_link.c" -lpthread
"$work/dblv_gate" --help > /dev/null

echo "== running the scenarios"
"$work/sim"
