#!/usr/bin/env bash
# On each CPU VM, once, as root: the RDMA driver and tools, which Verda's
# minimal Ubuntu 24.04 image lacks. Then shows the RDMA device and whether
# the card stamps packets in hardware.
#
# Usage (from your machine):   ssh root@VM 'bash -s' < scripts/cpu-vms/setup-vm.sh
set -euo pipefail
apt-get update -q
DEBIAN_FRONTEND=noninteractive apt-get install -y -q "linux-modules-extra-$(uname -r)" rdma-core ibverbs-utils perftest ethtool libssl3
modprobe mlx5_ib
rdma link show
netdev=$(ip route get 1.1.1.1 | awk '{for (i = 1; i < NF; i++) if ($i == "dev") print $(i + 1)}')
echo "== hardware time stamps on $netdev:"
ethtool -T "$netdev" | grep -E "hardware-(transmit|receive)|PTP Hardware Clock" || echo "none"
