#!/usr/bin/env bash
# Check nv_keys.c against NVIDIA's own key-derivation code.
#
# Usage:   check_keys/run_check.sh [DRIVER_DIR]
#
# With DRIVER_DIR it reads a checkout of NVIDIA/open-gpu-kernel-modules.
# Without it, it fetches the five files it needs from GitHub, at the tag in
# DRIVER_VERSION (default 620.85.02).
#
# Needs gcc, python3, and the OpenSSL 3 development files (libssl-dev).

set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
top="$(dirname "$here")"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

if [ $# -ge 1 ]; then
    python3 "$here/extract_driver_code.py" "$work" --driver-dir "$1"
else
    python3 "$here/extract_driver_code.py" "$work" --tag "${DRIVER_VERSION:-620.85.02}"
fi

# The Sentry's own file must be clean. The driver's code is compiled as it is.
gcc -O2 -Wall -Wextra -Werror -c -o "$work/nv_keys.o" "$top/nv_keys.c"
# Release 580's per-channel derivation takes one more argument.
signature=()
grep -q "CC_KMB *\*keyMaterialBundle" "$work/driver_gb100.inc" && signature=(-DVIA_CHANNEL_HAS_KMB)

gcc -O2 -Wall -Wno-unused-variable -Wno-unused-but-set-variable "${signature[@]}" \
    -I"$here/stub_include" -I"$work" -I"$top" \
    -o "$work/check_keys" "$here/check_keys.c" "$work/nv_keys.o" -lcrypto

"$work/check_keys"

# Again, with the hooks the relay adds for a Sentry's key package, and the driver's code that answers them.
relay="$(dirname "$top")/spdm-relay/driver"
mkdir -p "$work/hooked" "$work/inc/gpu/spdm"
if [ $# -ge 1 ]; then
    python3 "$here/extract_driver_code.py" "$work/hooked" --driver-dir "$1" --relay-hooks
else
    python3 "$here/extract_driver_code.py" "$work/hooked" --tag "${DRIVER_VERSION:-620.85.02}" --relay-hooks
fi
cp "$relay/spdm_relay_package.h" "$top/nv_key_package.h" "$work/inc/gpu/spdm/"
gcc -O2 -Wall -Wextra -Werror -I"$here/stub_include" -I"$work/inc" -I"$work/inc/gpu/spdm" \
    -c -o "$work/spdm_relay_package.o" "$relay/spdm_relay_package.c"
gcc -O2 -Wall -Wno-unused-variable -Wno-unused-but-set-variable -DWITH_RELAY_HOOKS "${signature[@]}" \
    -I"$here/stub_include" -I"$work/hooked" -I"$work/inc" -I"$top" \
    -o "$work/check_keys_hooked" "$here/check_keys.c" "$work/nv_keys.o" "$work/spdm_relay_package.o" -lcrypto
echo
echo "== with the relay's key-package hooks"
"$work/check_keys_hooked"
