#!/usr/bin/env bash
# Swap the running NVIDIA modules for the patched build, with the driver's
# built-in tests switched on. Nothing is installed: a reboot, or
# "sudo ./load.sh --restore", brings back the machine's own modules.
#
# Usage:   sudo ./load.sh driver-src-620.85.02
#          sudo ./load.sh --restore
#
# Stop anything that uses the GPU first (containers, a desktop session,
# training jobs). The script stops nvidia-persistenced itself.

set -euo pipefail

if [ "$(id -u)" != 0 ]; then
    echo "error: run with sudo" >&2
    exit 1
fi

unload_all() {
    systemctl stop nvidia-persistenced 2>/dev/null || true

    local module
    for module in nvidia_drm nvidia_modeset nvidia_peermem nvidia_uvm nvidia; do
        if grep -q "^$module " /proc/modules; then
            if ! rmmod "$module"; then
                echo "error: cannot unload $module. Something still uses the GPU:" >&2
                grep "^$module " /proc/modules >&2 || true
                exit 1
            fi
        fi
    done
}

# insmod does not load what a module depends on, so do that first.
load_file() {
    local file="$1"
    shift

    local dependency
    for dependency in $(modinfo -F depends "$file" | tr ',' ' '); do
        case "$dependency" in
            nvidia*) ;;
            *) modprobe "$dependency" ;;
        esac
    done

    insmod "$file" "$@"
}

if [ "${1:-}" = "--restore" ]; then
    unload_all
    modprobe nvidia
    modprobe nvidia_uvm
    systemctl start nvidia-persistenced 2>/dev/null || true
    echo "restored the machine's own modules:"
    cat /proc/driver/nvidia/version
    exit 0
fi

src="${1:-}"
if [ -z "$src" ] || [ ! -f "$src/kernel-open/nvidia.ko" ] || [ ! -f "$src/kernel-open/nvidia-uvm.ko" ]; then
    echo "usage: sudo ./load.sh <driver source folder built by build.sh>" >&2
    exit 1
fi

unload_all

load_file "$src/kernel-open/nvidia.ko"
load_file "$src/kernel-open/nvidia-uvm.ko" uvm_enable_builtin_tests=1

# Device files. nvidia-modprobe is installed with the NVIDIA user-space tools.
if command -v nvidia-modprobe >/dev/null 2>&1; then
    nvidia-modprobe -u -c 0
elif [ ! -e /dev/nvidia-uvm ]; then
    major="$(awk '$2 == "nvidia-uvm" {print $1}' /proc/devices)"
    mknod -m 666 /dev/nvidia-uvm c "$major" 0
fi

# Starts the GPU once, so that its UUID appears under /proc.
if command -v nvidia-smi >/dev/null 2>&1; then
    nvidia-smi -L || true
fi

echo
echo "loaded:"
cat /proc/driver/nvidia/version
echo "built-in tests: $(cat /sys/module/nvidia_uvm/parameters/uvm_enable_builtin_tests)"
echo
echo "next: sudo ./dblv_gate --stock --mode both --rounds 1000 --out rounds.csv"
