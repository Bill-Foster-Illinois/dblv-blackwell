#!/usr/bin/env bash
# Install what the build and the tests need, on Ubuntu 24.04 (or WSL's Ubuntu).
# Run once, with sudo. Everything else builds under ~/dblv-build, without root.
#
# Usage:   sudo scripts/setup-ubuntu.sh [--rdma] [--kernel-headers]
#
#   --rdma            also the RDMA libraries and tools, for the RDMA builds
#                     (dblv_live_rdma, dblv_gate_rdma) and for stage 2
#   --kernel-headers  also a generic kernel's headers, to compile-check the
#                     patched driver on a machine with no GPU (stage 0)

set -euo pipefail

if [ "$(id -u)" != 0 ]; then
    echo "error: run with sudo" >&2
    exit 1
fi

packages=(build-essential git python3 python3-pip cmake openssl libssl-dev pkg-config bc kmod curl ca-certificates)
for option in "$@"; do
    case "$option" in
        --rdma) packages+=(libibverbs-dev librdmacm-dev rdma-core ibverbs-utils perftest) ;;
        --kernel-headers) packages+=(linux-headers-generic) ;;
        *) echo "error: unknown option $option" >&2; exit 2 ;;
    esac
done

apt-get update
DEBIAN_FRONTEND=noninteractive apt-get install -y "${packages[@]}"
echo "installed: ${packages[*]}"
