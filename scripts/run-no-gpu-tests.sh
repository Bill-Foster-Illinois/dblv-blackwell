#!/usr/bin/env bash
# Stage 1: every test that needs no GPU, in the order of docs/03-no-gpu.md.
# Builds what it needs under $SENTRY_BUILD_DIR (default ~/dblv-build).
# Stops at the first failure. Takes 10 to 30 minutes the first time.
#
# Usage:   scripts/run-no-gpu-tests.sh

set -euo pipefail

top="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build="${SENTRY_BUILD_DIR:-$HOME/dblv-build}"
export SENTRY_BUILD_DIR="$build"
mkdir -p "$build"

step() { echo; echo "======== $*"; }

# Without a system cmake, use one from PyPI, in the build folder.
if ! command -v cmake > /dev/null && [ ! -x "$build/tools/bin/cmake" ]; then
    step "fetching cmake from PyPI into $build/tools"
    python3 -m pip install --quiet --target "$build/tools" cmake
fi

step "1.1 the Sentry's keys against NVIDIA's own code (three driver releases)"
for tag in 580.126.09 595.112.07 620.85.02; do
    DRIVER_VERSION="$tag" "$top/sentry/check_keys/run_check.sh"
done

step "0.2 building the Sentry, libspdm and DMTF's emulator"
"$top/sentry/build.sh"

step "1.2 the Sentry against DMTF's emulator, NVIDIA's framing and the mock GPU"
"$top/sentry/run_tests.sh"
"$top/sentry/run_nv_tests.sh"
"$top/sentry/run_profile_tests.sh"
"$build/sentry/dblv_nonce" self-test

step "1.3 the relay chain"
"$top/spdm-relay/build.sh"
"$top/spdm-relay/run_relay_tests.sh"

step "1.4 the gate test in the GPU simulator"
bash "$top/semaphore-gate/sim/run_sim.sh"

step "1.5 live rounds against the simulated GPU, over UDP"
bash "$top/semaphore-gate/sim/run_live.sh"

echo
echo "all tests that need no GPU passed"
