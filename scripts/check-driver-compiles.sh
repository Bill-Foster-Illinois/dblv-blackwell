#!/usr/bin/env bash
# Stage 0.3: apply the relay and the gate test to NVIDIA's open driver, and
# compile the whole driver, for each release, on a machine with no GPU.
# Nothing is loaded. The driver source is fetched into $SENTRY_BUILD_DIR.
#
# Usage:   scripts/check-driver-compiles.sh [RELEASE ...]
#          (default: 580.126.09 595.112.07 620.85.02)
#
# Needs a kernel's headers: sudo scripts/setup-ubuntu.sh --kernel-headers.
# Uses the newest /usr/src/linux-headers-*-generic, or KERNEL_HEADERS.
# Takes about 2 minutes a release on 14 cores.

set -euo pipefail

top="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build="${SENTRY_BUILD_DIR:-$HOME/dblv-build}"
headers="${KERNEL_HEADERS:-$(ls -d /usr/src/linux-headers-*-generic 2>/dev/null | sort -V | tail -1)}"
[ -d "$headers" ] || { echo "error: no kernel headers. Run: sudo scripts/setup-ubuntu.sh --kernel-headers" >&2; exit 1; }
uname_r="$(basename "$headers" | sed 's/^linux-headers-//')"
releases=("$@")
[ ${#releases[@]} -gt 0 ] || releases=(580.126.09 595.112.07 620.85.02)
failed=0

for release in "${releases[@]}"; do
    clone="$build/ogkm-$release"
    work="$build/compile-$release"
    if [ ! -d "$clone/.git" ]; then
        echo "== fetching NVIDIA open-gpu-kernel-modules $release"
        git clone --quiet --depth 1 --branch "$release" https://github.com/NVIDIA/open-gpu-kernel-modules.git "$clone"
    fi
    rm -rf "$work" && mkdir -p "$work"
    git -C "$clone" archive HEAD | tar -x -C "$work"
    python3 "$top/spdm-relay/apply_to_driver.py" "$work" > "$work/apply.log" 2>&1 &&
        python3 "$top/semaphore-gate/apply_to_driver.py" "$work" >> "$work/apply.log" 2>&1 ||
        { echo "== $release: the patches did not apply"; tail -5 "$work/apply.log"; failed=1; continue; }
    if (cd "$work" && make modules -j"$(nproc)" SYSSRC="$headers" SYSOUT="$headers" KERNEL_UNAME="$uname_r" > build.log 2>&1); then
        ours=$(grep -E "(spdm_relay[_a-z]*\.c|nv-spdm-relay\.c|uvm_dblv_gate_test\.c):[0-9]+" "$work/build.log" | grep -ci "warning\|error" || true)
        echo "== $release: compiled, $(ls "$work"/kernel-open/*.ko | wc -l) modules; warnings in our files: $ours"
        [ "$ours" = 0 ] || failed=1
    else
        echo "== $release: the build FAILED; see $work/build.log"
        grep -m5 -i "error" "$work/build.log" || true
        failed=1
    fi
done
exit $failed
