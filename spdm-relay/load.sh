#!/usr/bin/env bash
# Swap the running NVIDIA module for the patched build. Nothing is
# installed: a reboot, or "sudo ./load.sh --restore", brings back the
# machine's own modules.
#
# Usage:   sudo ./load.sh driver-src-620.85.02 [OPTIONS]
#          sudo ./load.sh --restore
#
# Options:
#   --capture      the driver runs its own session, and writes every frame to
#                  the kernel log (RmSpdmCapture=1). The GPU starts as usual.
#                  Then: sudo dmesg | python3 capture_from_log.py --out capture.txt
#   --delay MS     the driver runs its own session, MS milliseconds late
#                  (RmSpdmDelayMs). Finds how long the GPU's firmware waits.
#   --relay        a Sentry runs the session (RmSpdmRelay=1). The default when
#                  neither --capture nor --delay is given. Goes with either.
#   --timeout S    how long the driver waits for a Sentry. Default 300.
#   --gate-test    also load nvidia-uvm with its built-in tests switched on,
#                  for ../semaphore-gate's dblv_gate. With the tests on, the
#                  driver renews a channel's IVs every 500 or so messages
#                  unless told otherwise; this tells it to wait about 2^31,
#                  as it does without the tests, so that a Sentry can seal
#                  nonces for the channel's IVs ahead of time.
#   --force-cc     adds RmConfidentialCompute=1. The driver runs an SPDM
#                  session only for a GPU in confidential-computing mode, and
#                  outside a confidential virtual machine it refuses such a
#                  GPU unless this is set.
#
# Stop anything that uses the GPU first (containers, a desktop session,
# training jobs). The script stops nvidia-persistenced itself.
#
# On some machines, such as Verda's confidential image, the GPU starts as
# soon as the module loads, and its firmware gives up if the session starts
# 3 to 5 seconds late. So start the relay program and the Sentry first.
# Elsewhere the driver starts the GPU, and begins to wait for a Sentry,
# when something first uses it, such as nvidia-smi.
#
# In confidential-computing mode the patched modules must be the first
# driver after a boot. Once any NVIDIA driver has run and unloaded, the GPU
# refuses the next one until the machine restarts (seen on Verda, December
# 11, 2026). So keep the installed modules from loading at boot first: see
# hold-stock-driver.conf beside this script.
#
# Run on Verda, December 2026.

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
if [ -z "$src" ] || [ ! -f "$src/kernel-open/nvidia.ko" ]; then
    echo "usage: sudo ./load.sh <driver source folder built by build_driver.sh> [--force-cc] [--timeout SECONDS]" >&2
    exit 1
fi
shift

relay=""
registry=""
uvm_args=()
add() { registry="${registry:+$registry;}$1"; }
while [ $# -gt 0 ]; do
    case "$1" in
        --relay)    relay=1 ;;
        --capture)  relay="${relay:-0}"; add "RmSpdmCapture=1" ;;
        --delay)    shift; relay="${relay:-0}"; add "RmSpdmDelayMs=${1:?--delay needs milliseconds}" ;;
        --timeout)  shift; add "RmSpdmRelayTimeoutSec=${1:?--timeout needs a number}" ;;
        --force-cc) add "RmConfidentialCompute=1" ;;
        --gate-test) uvm_args=(uvm_enable_builtin_tests=1 uvm_conf_computing_channel_iv_rotation_limit=2147483647) ;;
        *) echo "error: unknown option $1" >&2; exit 1 ;;
    esac
    shift
done
if [ "${relay:-1}" = 1 ]; then
    add "RmSpdmRelay=1"
fi

unload_all

load_file "$src/kernel-open/nvidia.ko" "NVreg_RegistryDwords=$registry"
if [ -f "$src/kernel-open/nvidia-uvm.ko" ]; then
    load_file "$src/kernel-open/nvidia-uvm.ko" "${uvm_args[@]}"
fi

echo "loaded the patched module with $registry:"
cat /proc/driver/nvidia/version
echo
if [ "${relay:-1}" = 1 ]; then
    echo "The relay program and the Sentry should already be running: on some machines"
    echo "(Verda's confidential image) the GPU starts as this module loads, and its"
    echo "firmware gives up if the session starts 3 to 5 s late. See README.md."
    echo "If nothing has started the GPU yet, in three terminals:"
    echo "  1.  sudo ./spdm_relayd --device      waits for the driver"
    echo "  2.  the Sentry, connecting to 127.0.0.1 port 2324, with --no-measurements --no-heartbeat"
    echo "  3.  nvidia-smi                       makes the driver start the GPU"
else
    echo "next:  nvidia-smi                      makes the driver start the GPU and run its own session"
    echo "then:  sudo dmesg | grep 'SPDM'        the delay, the capture, or the driver's errors"
fi
echo "watch the driver with:  sudo dmesg -w | grep 'SPDM'"
