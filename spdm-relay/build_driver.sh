#!/usr/bin/env bash
# On a GPU machine: build NVIDIA's driver with the relay in it, and the relay
# program. Installs nothing and loads nothing. load.sh does the loading.
#
# Usage:   ./build_driver.sh
#          DRIVER_VERSION=620.85.02 ./build_driver.sh
#          WITH_GATE_TEST=1 ./build_driver.sh      also add ../semaphore-gate's test
#
# The driver source must be the same release as the NVIDIA driver already
# installed on the machine, because the modules need that release's firmware
# files and user-space tools. The release is read from the running driver, or
# from DRIVER_VERSION.
#
# Needs: git, make, gcc, python3, and the headers of the running kernel.
#
# Run on Verda, December 2026.

set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
version="${DRIVER_VERSION:-}"

if [ -z "$version" ] && [ -r /proc/driver/nvidia/version ]; then
    version="$(grep -oE '[0-9]+\.[0-9]+(\.[0-9]+)?' /proc/driver/nvidia/version | head -1 || true)"
fi

if [ -z "$version" ] && modinfo nvidia >/dev/null 2>&1; then
    version="$(modinfo -F version nvidia)"
fi

if [ -z "$version" ]; then
    echo "error: no NVIDIA driver found. Install one, or set DRIVER_VERSION." >&2
    exit 1
fi

if [ ! -d "/lib/modules/$(uname -r)/build" ]; then
    echo "error: no kernel headers for $(uname -r). On Ubuntu: sudo apt install linux-headers-$(uname -r)" >&2
    exit 1
fi

src="$here/driver-src-$version"

echo "== driver release $version"

if [ ! -d "$src" ]; then
    git clone --depth 1 --branch "$version" \
        https://github.com/NVIDIA/open-gpu-kernel-modules.git "$src"
fi

echo "== adding the relay to the driver tree"
python3 "$here/apply_to_driver.py" "$src"

if [ "${WITH_GATE_TEST:-0}" = 1 ]; then
    echo "== adding the semaphore-gate test to the driver tree"
    python3 "$here/../semaphore-gate/apply_to_driver.py" "$src"
fi

echo "== building the modules"
make -C "$src" modules -j"$(nproc)"

echo "== building the relay program"
gcc -O2 -Wall -Wextra -I"$here" -I"$here/../sentry" -o "$here/spdm_relayd" \
    "$here/spdm_relayd.c" "$here/relay_core.c" "$here/../sentry/nv_link.c" "$here/../sentry/nv_keys.c"

echo
echo "built:"
ls -l "$src/kernel-open/nvidia.ko" "$here/spdm_relayd"
echo
echo "next: sudo ./load.sh $src"
