#!/usr/bin/env bash
# Build DMTF's SPDM emulator and library, release 3.5.0, and the Sentry test
# program that talks to it.
#
# Usage:   ./build.sh
#
# Everything is fetched and built under $SENTRY_BUILD_DIR (default
# ~/dblv-build), outside this repository. Needs git, gcc, make and cmake.
# If cmake is missing, install it, or put one in $SENTRY_BUILD_DIR/tools with
#     python3 -m pip install --target "$SENTRY_BUILD_DIR/tools" cmake
#
# 3.5.0 is the libspdm release that NVIDIA's driver 620.85.02 carries.
#
# It also builds sentry_nv_compare, which checks the Sentry's framing against
# NVIDIA's own functions. That needs two files of the driver source. They are
# fetched from GitHub, or read from a checkout named in DRIVER_DIR. Without
# them the rest still builds.

set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
build="${SENTRY_BUILD_DIR:-$HOME/dblv-build}"
release=3.5.0
emu="$build/spdm-emu"

if [ -x "$build/tools/bin/cmake" ]; then
    export PATH="$build/tools/bin:$PATH" PYTHONPATH="$build/tools${PYTHONPATH:+:$PYTHONPATH}"
fi
command -v cmake > /dev/null || { echo "error: cmake not found. See the top of this script." >&2; exit 1; }

mkdir -p "$build"
if [ ! -d "$emu" ]; then
    echo "== fetching DMTF spdm-emu $release"
    git clone --quiet --depth 1 -b "$release" https://github.com/DMTF/spdm-emu.git "$emu"
fi
if [ ! -f "$emu/libspdm/os_stub/mbedtlslib/mbedtls/CMakeLists.txt" ]; then
    echo "== fetching libspdm and mbedtls"
    git -C "$emu" submodule update --quiet --init --depth 1 libspdm SPDM-Responder-Validator
    git -C "$emu/libspdm" submodule update --quiet --init --depth 1 os_stub/mbedtlslib/mbedtls
fi

if [ ! -x "$emu/build/bin/spdm_responder_emu" ]; then
    echo "== building the emulator (a few minutes)"
    mkdir -p "$emu/build"
    ( cd "$emu/build"
      cmake -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DARCH=x64 -DTOOLCHAIN=GCC -DTARGET=Debug -DCRYPTO=mbedtls .. > cmake.log 2>&1
      make -j"$(nproc)" > make.log 2>&1 ) || { echo "error: the emulator build failed. See $emu/build/*.log" >&2; exit 1; }
fi

# The test programs link libspdm's silent debug library. The other one prints
# every session secret, which is what makes the emulator's log useful to the tests.
lib="$emu/build/lib"
out="$build/sentry"
mkdir -p "$out"

common=("$lib/libspdm_common_lib.a" "$lib/libspdm_secured_message_lib.a"
        "$lib/libspdm_crypt_lib.a" "$lib/libspdm_crypt_ext_lib.a"
        "$lib/libspdm_device_secret_lib_sample.a" "$lib/libcryptlib_mbedtls.a"
        "$lib/libmbedtls.a" "$lib/libmbedx509.a" "$lib/libmbedcrypto.a"
        "$lib/libmemlib.a" "$lib/libdebuglib_null.a" "$lib/libmalloclib.a" "$lib/librnglib.a" "$lib/libplatform_lib.a")
flags=(-O2 -g -flto -Wall -Wextra -Werror -I"$here" -I"$emu/libspdm/include" -I"$emu/libspdm/os_stub/include")
sentry=("$here/sentry_spdm.c" "$here/sentry_walk.c" "$here/test_support.c" "$here/nv_keys.c" "$here/nv_profile.c")
link=("$here/transport_nv.c" "$here/nv_link.c" "$here/nv_framing.c")

# program NAME SOURCES... -- LIBRARIES...
program() {
    local name="$1"; shift
    local sources=() libraries=()
    while [ "$1" != "--" ]; do sources+=("$1"); shift; done
    shift
    libraries=("$@")
    gcc "${flags[@]}" "${extra[@]}" -o "$out/$name" "${sources[@]}" -Wl,--start-group "${libraries[@]}" "${common[@]}" -Wl,--end-group
    echo "built $out/$name"
}

extra=()
echo "== building the test programs"
program sentry_emu_test "$here/sentry_emu_test.c" "$here/transport_emu.c" "${sentry[@]}" -- \
    "$lib/libspdm_requester_lib.a" "$lib/libspdm_transport_mctp_lib.a"
program sentry_nv_test "$here/sentry_nv_test.c" "${link[@]}" "${sentry[@]}" -- \
    "$lib/libspdm_requester_lib.a"
# For the shape of a Hopper GPU the mock must supply the requester's key itself (see mock_gpu.c).
# So one DMTF file is compiled here, unchanged but for one renamed call, with DMTF's own flags.
gcc -O0 -std=c99 -g -fshort-wchar -fno-strict-aliasing -Wall -Werror -Wno-array-bounds -fno-common -flto \
    -I"$emu/libspdm/include" -I"$emu/libspdm/os_stub" \
    -Dlibspdm_get_leaf_cert_public_key_from_cert_chain=mock_get_requester_public_key \
    -c -o "$out/mock_encap_get_certificate.o" \
    "$emu/libspdm/library/spdm_responder_lib/libspdm_rsp_encap_get_certificate.c"
program mock_gpu "$here/mock_gpu.c" "$out/mock_encap_get_certificate.o" "${link[@]}" "$here/test_support.c" \
    "$here/nv_keys.c" -- "$lib/libspdm_responder_lib.a"
program check_capture "$here/check_capture.c" "$here/nv_profile.c" "$here/test_support.c" "$here/nv_keys.c" -- \
    "$lib/libspdm_requester_lib.a"
# The Sentry's half of the nonce, for the doorbell test of ../semaphore-gate.
program dblv_nonce "$here/dblv_nonce.c" "$here/nv_keys.c" --
# The Sentry's end of live rounds.
program dblv_live "$here/dblv_live.c" "$here/nv_keys.c" --
# The same over RDMA, where the RDMA headers are at hand: from the system, or unpacked under
# $SENTRY_BUILD_DIR/rdma-dev/root by apt-get download (libibverbs-dev, librdmacm-dev, and their libraries).
rdma_root="$build/rdma-dev/root/usr"
if [ -f /usr/include/infiniband/verbs.h ] || [ -f "$rdma_root/include/infiniband/verbs.h" ]; then
    extra=(-DWITH_RDMA -I"$rdma_root/include")
    rdma_libs=(-L"$rdma_root/lib/x86_64-linux-gnu" -Wl,--unresolved-symbols=ignore-in-shared-libs -libverbs -lrdmacm)
    gcc "${flags[@]}" "${extra[@]}" -o "$out/dblv_live_rdma" "$here/dblv_live.c" "$here/nv_keys.c" \
        "$here/../semaphore-gate/live_rdma.c" -Wl,--start-group "${common[@]}" -Wl,--end-group "${rdma_libs[@]}"
    echo "built $out/dblv_live_rdma"
    extra=()
else
    echo "note: no RDMA headers, so dblv_live_rdma was not built"
fi

# Test profiles, shaped like NVIDIA's, with keys made for the purpose.
if [ ! -f "$build/test-profiles/blackwell/profile.txt" ]; then
    bash "$here/nvidia_profile/make_test_profiles.sh" "$build/test-profiles"
fi

# NVIDIA's own profiles, read from the driver source, when a copy is at hand.
profile_source="${DRIVER_DIR:-$build/ogkm}"
if [ -d "$profile_source/src/nvidia/generated" ]; then
    echo "== NVIDIA's profiles, from $profile_source"
    python3 -I "$here/nvidia_profile/extract_nvidia_profile.py" --driver-dir "$profile_source" \
        --out "$build/nvidia-profiles" > "$build/nvidia-profiles.log" || { cat "$build/nvidia-profiles.log"; exit 1; }
    tail -2 "$build/nvidia-profiles.log"
else
    echo "note: no driver source, so NVIDIA's profiles were not written. Set DRIVER_DIR."
fi

# NVIDIA's own framing functions, cut out of the driver source and compiled unchanged.
tag="${DRIVER_VERSION:-620.85.02}"
driver="$build/driver-framing-$tag"
if [ -n "${DRIVER_DIR:-}" ]; then
    python3 "$here/check_framing/extract_driver_framing.py" "$driver" --driver-dir "$DRIVER_DIR" || true
elif [ ! -f "$driver/driver_framing.inc" ]; then
    python3 "$here/check_framing/extract_driver_framing.py" "$driver" --tag "$tag" || true
fi

if [ -f "$driver/driver_framing.inc" ] && [ -f "$driver/rmspdmtransport.h" ]; then
    # The Sentry's files must be clean under -Wextra -Werror. The driver's code is compiled as it is.
    gcc -O2 -g -flto -Wall -c -o "$out/driver_framing.o" \
        -I"$here" -I"$here/check_framing" -I"$here/check_keys/stub_include" -I"$driver" \
        -I"$emu/libspdm/include" -I"$emu/libspdm/os_stub/include" \
        "$here/check_framing/driver_framing.c"
    extra=(-DWITH_DRIVER_FRAMING)
    program sentry_nv_compare "$here/sentry_nv_test.c" "$here/check_framing/compare_framing.c" "$out/driver_framing.o" \
        "${link[@]}" "${sentry[@]}" -- \
        "$lib/libspdm_requester_lib.a"
else
    rm -f "$out/sentry_nv_compare"
    echo "note: no driver source, so sentry_nv_compare was not built"
fi
