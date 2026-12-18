#!/usr/bin/env bash
# Stage 3.1, on the GPU VM, as root, once: install the tools, build the
# patched driver for the release already installed, the Sentry, the runners
# and the shared-pages module; then hold NVIDIA's own driver back, so that
# ours is the first driver after the next start. About 15 minutes.
#
# Usage:   scripts/gpu/prepare-vm.sh
# Then restart the VM from the provider's console (on Verda: Shutdown, then Start).
set -euo pipefail
top="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
build="${SENTRY_BUILD_DIR:-$HOME/dblv-build}"
mkdir -p "$build"

apt-get update -q
DEBIAN_FRONTEND=noninteractive apt-get install -y -q build-essential git python3 python3-pip cmake openssl libssl-dev \
    bc "linux-headers-$(uname -r)" "linux-modules-extra-$(uname -r)" libibverbs-dev librdmacm-dev rdma-core ibverbs-utils

version="$(modinfo -F version nvidia)"
echo "$version" > "$build/driver-version"
echo "== NVIDIA driver release on this VM: $version"

(cd "$top/spdm-relay" && WITH_GATE_TEST=1 ./build_driver.sh)
DRIVER_DIR="$top/spdm-relay/driver-src-$version" "$top/sentry/build.sh"
(cd "$top/semaphore-gate" &&
    gcc -O2 -Wall -Wextra -o dblv_gate dblv_gate.c live_link.c -lpthread &&
    gcc -O2 -Wall -Wextra -Werror -DWITH_RDMA -o dblv_gate_rdma dblv_gate.c live_link.c live_rdma.c -libverbs -lrdmacm -lpthread)
make -C "$top/semaphore-gate/shmem"

cp "$top/spdm-relay/hold-stock-driver.conf" /etc/modprobe.d/dblv-hold-nvidia.conf
systemctl disable nvidia-persistenced nvidia-fabricmanager 2>/dev/null || true
ls "$build/nvidia-profiles"
echo
echo "Built. NVIDIA's driver is held back. Now restart the VM from the provider's console."
