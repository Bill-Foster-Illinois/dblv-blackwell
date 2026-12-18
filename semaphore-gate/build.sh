#!/usr/bin/env bash
# Build the patched NVIDIA modules and the runner. Installs nothing and loads
# nothing; load.sh does the loading.
#
# Usage:   ./build.sh
#          DRIVER_VERSION=620.85.02 ./build.sh
#
# The driver source must be the same release as the NVIDIA driver already
# installed on the machine, because the modules need that release's firmware
# files and user-space tools. The release is read from the running driver, or
# from DRIVER_VERSION.
#
# Needs: git, make, gcc, python3, and the headers of the running kernel.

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

echo "== adding the test to the driver tree"
python3 "$here/apply_to_driver.py" "$src"

echo "== building the modules"
make -C "$src" modules -j"$(nproc)"

echo "== building the runner"
gcc -O2 -Wall -Wextra -o "$here/dblv_gate" "$here/dblv_gate.c" "$here/live_link.c" -lpthread

echo
echo "built:"
ls -l "$src/kernel-open/nvidia.ko" "$src/kernel-open/nvidia-uvm.ko" "$here/dblv_gate"
echo
echo "next: sudo ./load.sh $src"
