#!/usr/bin/env bash
# Build the relay program, and the harness that runs the relay's driver code
# in an ordinary program. Builds no kernel module: on a GPU machine,
# build_driver.sh does that.
#
# Usage:   ./build.sh
#          DRIVER_DIR=/path/to/open-gpu-kernel-modules ./build.sh
#
# The relay program needs only gcc. The harness also needs a few of NVIDIA's
# headers. They are read from DRIVER_DIR, or from a copy of the driver source
# that this script fetches from GitHub into the build folder.

set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
sentry="$here/../sentry"
build="${SENTRY_BUILD_DIR:-$HOME/dblv-build}"
out="$build/relay"
tag="${DRIVER_TAG:-620.85.02}"
driver="${DRIVER_DIR:-$build/ogkm}"
flags=(-O2 -g -Wall -Wextra -Werror)

mkdir -p "$out"

echo "== building the relay program"
gcc "${flags[@]}" -I"$here" -I"$sentry" -o "$out/spdm_relayd" \
    "$here/spdm_relayd.c" "$here/relay_core.c" "$sentry/nv_link.c" "$sentry/nv_keys.c"
echo "built $out/spdm_relayd"

if [ ! -d "$driver/src/nvidia" ]; then
    echo "== fetching NVIDIA's driver source, release $tag"
    git clone --quiet --depth 1 --branch "$tag" \
        https://github.com/NVIDIA/open-gpu-kernel-modules.git "$driver"
fi

echo "== checking that the patch fits the driver source"
python3 "$here/apply_to_driver.py" "$driver" --check > "$out/apply-check.log" \
    || { cat "$out/apply-check.log"; exit 1; }
echo "it fits: $driver"

echo "== building the harness"
includes=(-I"$here/test" -I"$here/test/stubs" -I"$here" -I"$sentry"
          -I"$driver/src/common/sdk/nvidia/inc" -I"$driver/src/nvidia/arch/nvalloc/common/inc")

# The two driver files, as they are. The kernel's own build does not warn about unused parameters.
gcc "${flags[@]}" -Wno-unused-parameter "${includes[@]}" -c -o "$out/spdm_relay.o" "$here/driver/spdm_relay.c"
gcc "${flags[@]}" -Wno-unused-parameter "${includes[@]}" -c -o "$out/nv-spdm-relay.o" "$here/driver/nv-spdm-relay.c"
gcc "${flags[@]}" "${includes[@]}" -c -o "$out/spdm_relay_package.o" "$here/driver/spdm_relay_package.c"

# The relay program, with its calls on the device sent to the driver file.
gcc "${flags[@]}" -I"$here" -I"$sentry" -include "$here/test/redirect.h" -c -o "$out/spdm_relayd_in_harness.o" "$here/spdm_relayd.c"

gcc "${flags[@]}" "${includes[@]}" -o "$out/relay_harness" \
    "$here/test/harness.c" "$out/spdm_relay.o" "$out/nv-spdm-relay.o" "$out/spdm_relay_package.o" \
    "$out/spdm_relayd_in_harness.o" \
    "$here/relay_core.c" "$sentry/nv_link.c" "$sentry/nv_keys.c" -lpthread
echo "built $out/relay_harness"
