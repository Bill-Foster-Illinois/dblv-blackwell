#!/usr/bin/env python3
"""Add the SPDM relay to an NVIDIA open-gpu-kernel-modules tree.

Usage:
    python3 apply_to_driver.py /path/to/open-gpu-kernel-modules
    python3 apply_to_driver.py /path/to/open-gpu-kernel-modules --check

The script copies eight files into the tree and adds a few lines to five of
the driver's own files. It does not use a diff, so it tolerates small
differences between driver releases. It stops without writing anything if an
anchor line is missing, or if the tree no longer does what the relay relies
on. Running it twice is harmless.

Written against release 620.85.02.
"""

import argparse
import pathlib
import re
import shutil
import sys

HERE = pathlib.Path(__file__).resolve().parent / "driver"

# file beside this script -> where it goes in the driver tree
NEW_FILES = [
    ("nv-spdm-relay-ioctl.h", "kernel-open/common/inc/nv-spdm-relay-ioctl.h"),
    ("nv-spdm-relay.h", "kernel-open/common/inc/nv-spdm-relay.h"),
    ("nv-spdm-relay.h", "src/nvidia/arch/nvalloc/unix/include/nv-spdm-relay.h"),
    ("nv-spdm-relay.c", "kernel-open/nvidia/nv-spdm-relay.c"),
    ("spdm_relay.h", "src/nvidia/inc/kernel/gpu/spdm/spdm_relay.h"),
    ("spdm_relay.c", "src/nvidia/src/kernel/gpu/spdm/spdm_relay.c"),
    ("spdm_relay_package.h", "src/nvidia/inc/kernel/gpu/spdm/spdm_relay_package.h"),
    ("spdm_relay_package.c", "src/nvidia/src/kernel/gpu/spdm/spdm_relay_package.c"),
    ("../../sentry/nv_key_package.h", "src/nvidia/inc/kernel/gpu/spdm/nv_key_package.h"),
]

SPDM_C = "src/nvidia/src/kernel/gpu/spdm/spdm.c"
SPDM_GH100_C = "src/nvidia/src/kernel/gpu/spdm/arch/hopper/spdm_gh100.c"
KEYSTORE_GH100_C = "src/nvidia/src/kernel/gpu/conf_compute/arch/hopper/conf_compute_keystore_gh100.c"
KEYSTORE_GB100_C = "src/nvidia/src/kernel/gpu/conf_compute/arch/blackwell/conf_compute_keystore_gb100.c"

# The three hooks that let a key package stand in for the export master key.
# Kept apart so that ../sentry/check_keys can add them to its copies of the
# same driver functions, and check the result against the unpatched ones.
KEYSTORE_INSERTIONS = [
    (KEYSTORE_GH100_C, "after",
     r'^#include "kernel/gpu/spdm/libspdm_includes\.h"[ \t]*$',
     '#include "gpu/spdm/spdm_relay.h"\n'),
    # In confComputeKeyStoreDeriveKey_GH100, which Blackwell uses for its GSP and SEC2 keys.
    (KEYSTORE_GH100_C, "before",
     r"^    if \(!libspdm_hkdf_sha256_expand\(pConfCompute->m_exportMasterKey,[ \t]*$",
     "    // DBLV SPDM relay: with a key package from the Sentry, the key is in it.\n"
     "    {\n"
     "        NV_STATUS relayStatus;\n"
     "\n"
     "        if (spdmRelayLabelKey(CC_GKEYID_GET_STR(globalKeyId), pKey, (NvU32)keySize, &relayStatus))\n"
     "        {\n"
     "            return relayStatus;\n"
     "        }\n"
     "    }\n"
     "\n"),
    (KEYSTORE_GB100_C, "after",
     r'^#include "kernel/gpu/spdm/libspdm_includes\.h"[ \t]*$',
     '#include "gpu/spdm/spdm_relay.h"\n'),
    # In confComputeDeriveInitialKeySeed_GB100: with a package there is no export master key to start from.
    (KEYSTORE_GB100_C, "before",
     r"^    if \(!libspdm_hkdf_sha256_expand\(pConfCompute->m_exportMasterKey,[ \t]*$",
     "    // DBLV SPDM relay: with a key package there is no export master key. The package\n"
     "    // supplies the first channels' keys, and the seed after them.\n"
     "    if (spdmRelayHasKeyPackage())\n"
     "    {\n"
     "        portMemSet(confComputeGetCurrentKeySeed(pConfCompute), 0, sizeof(pConfCompute->channelKeySeed));\n"
     "        return NV_OK;\n"
     "    }\n"
     "\n"),
    # In confComputeKeyStoreDeriveViaChannel_GB100, for each new copy-engine channel.
    (KEYSTORE_GB100_C, "before",
     r"^        if \(confComputeGetAndUpdateCurrentKeySeed_HAL\(pConfCompute, curKeySeed\) != NV_OK\)[ \t]*$",
     "        // DBLV SPDM relay: with a key package, the first channels' keys come from it.\n"
     "        if (spdmRelayChannelKeys(pConfCompute->channelKeySeed, sizeof(pConfCompute->channelKeySeed),\n"
     "                                 (NvU8 *)(pKernelChannel->clientKmb.encryptBundle.key),\n"
     "                                 (NvU8 *)(pKernelChannel->clientKmb.decryptBundle.key),\n"
     "                                 sizeof(pKernelChannel->clientKmb.encryptBundle.key),\n"
     "                                 pKernelChannel->ChID, pKernelChannel->runlistId))\n"
     "        {\n"
     "            return NV_OK;\n"
     "        }\n"
     "\n"),
]

# (file, where, anchor regex matching one whole line, text to add)
INSERTIONS = [
    # Build the two new source files.
    ("kernel-open/nvidia/nvidia-sources.Kbuild", "after",
     r"^NVIDIA_SOURCES \+= nvidia/nv-procfs\.c[ \t]*$",
     "NVIDIA_SOURCES += nvidia/nv-spdm-relay.c\n"),
    ("src/nvidia/srcs.mk", "after",
     r"^SRCS \+= src/kernel/gpu/spdm/arch/hopper/spdm_gh100\.c[ \t]*$",
     "SRCS += src/kernel/gpu/spdm/spdm_relay.c\nSRCS += src/kernel/gpu/spdm/spdm_relay_package.c\n"),

    (SPDM_C, "after",
     r'^#include "gpu/spdm/libspdm_includes\.h"[ \t]*$',
     '#include "gpu/spdm/spdm_relay.h"\n'),

    # In spdmStart_IMPL: a Sentry runs the session in place of the driver.
    (SPDM_C, "after",
     r'^    NV_PRINTF\(LEVEL_INFO, "SPDM: Starting new SPDM connection\.\\n"\);[ \t]*$',
     "\n"
     "    // DBLV SPDM relay: an optional delay, and a remote Sentry in place of this driver.\n"
     "    spdmRelayDelay(pGpu);\n"
     "    if (spdmRelayEnabled(pGpu))\n"
     "    {\n"
     "        return spdmRelaySession(pGpu, pSpdm);\n"
     "    }\n"
     "\n"),

    # In spdmMessageProcess_GH100, which carries every frame to Hopper and Blackwell GPUs: the capture.
    (SPDM_GH100_C, "after",
     r'^#include "gpu/spdm/libspdm_includes\.h"[ \t]*$',
     '#include "gpu/spdm/spdm_relay.h"\n'),
    (SPDM_GH100_C, "before",
     r"^    if \(requestSize > pSpdm->payloadBufferSize\)[ \t]*$",
     "    // DBLV SPDM relay: with RmSpdmCapture=1, write the frame to the kernel log\n"
     "    // now, before the GPU's answer overwrites it in the shared buffer.\n"
     "    spdmRelayCaptureRequest(pGpu, pRequest, requestSize);\n"
     "\n"),
    (SPDM_GH100_C, "after",
     r"^    \*pResponseSize = transportResponseSize;[ \t]*$",
     "\n"
     "    // DBLV SPDM relay: with RmSpdmCapture=1, write the answer to the kernel log.\n"
     "    spdmRelayCaptureResponse(pGpu, pResponse, *pResponseSize);\n"),

    # In spdmRetrieveExportSecret_IMPL: the key is the one the Sentry handed over.
    (SPDM_C, "before",
     r"^    // Ensure we are in valid state\. Note that export master secret can only be retrieved once\.[ \t]*$",
     "    // DBLV SPDM relay: the key is the one the Sentry handed over.\n"
     "    if (spdmRelayEnabled(pGpu))\n"
     "    {\n"
     "        return spdmRelayTakeExportMasterKey(pGpu, pSpdm, keySize, pKeyOut);\n"
     "    }\n"
     "\n"),
] + KEYSTORE_INSERTIONS

# Read only, to check that the tree still does what the relay relies on.
CHECKED = {
    "nvoc": "src/nvidia/generated/g_spdm_nvoc.h",
    "gsp": "src/nvidia/src/kernel/gpu/gsp/arch/hopper/kernel_gsp_gh100.c",
    "transport": "src/nvidia/arch/nvalloc/common/inc/spdm/rmspdmtransport.h",
    "keystore": "src/nvidia/arch/nvalloc/common/inc/conf_compute/cc_keystore.h",
    "libspdm": "src/nvidia/src/libraries/libspdm/3.5.0/include/internal/libspdm_common_lib.h",
    "spdm": SPDM_C,
    "nvoc_c": "src/nvidia/generated/g_spdm_nvoc.c",
    "keystore_gh100": KEYSTORE_GH100_C,
    "keystore_gb100": KEYSTORE_GB100_C,
}


class PatchError(Exception):
    pass


def insert(name, text, where, anchor, addition):
    """Return text with one addition made, or unchanged if it is already there."""
    if addition.strip() in text:
        return text
    matches = list(re.finditer(anchor, text, flags=re.MULTILINE))
    if len(matches) != 1:
        raise PatchError(f"{name}: expected one anchor line, found {len(matches)}: {anchor}")
    if where == "before":
        start = matches[0].start()
        return text[:start] + addition + text[start:]
    newline = text.find("\n", matches[0].end())
    if newline == -1:
        raise PatchError(f"{name}: anchor line has no line ending")
    return text[: newline + 1] + addition + text[newline + 1:]


def function_body(text, name):
    """Return the text of a function the driver writes with its name alone on a line."""
    lines = text.splitlines()
    starts = [i for i, line in enumerate(lines) if line.strip() == name]
    if len(starts) != 1:
        return None
    for last in range(starts[0], len(lines)):
        if lines[last] == "}":
            return "\n".join(lines[starts[0]:last + 1])
    return None


def check_tree(files):
    """Compare the driver tree with what the relay assumes about it."""
    problems = []

    def expect(condition, message):
        if not condition:
            problems.append(message)

    nvoc = files["nvoc"]
    for field in ("payloadBufferSize", "bSessionEstablished", "bUsePolling", "bExportSecretCleared", "sessionId"):
        expect(re.search(rf"\b{field}\s*;", nvoc) is not None, f"the Spdm object has no field {field}")
    expect("spdmMessageProcess_HAL" in nvoc, "spdmMessageProcess_HAL not found")

    # The order the relay fits into: session, then keys, then the signal to the GPU.
    establish = function_body(files["gsp"], "_kgspEstablishSpdmSession")
    if establish is None:
        problems.append("_kgspEstablishSpdmSession not found in kernel_gsp_gh100.c")
    else:
        steps = [establish.find("spdmEstablishSession(pGpu, pSpdm"),
                 establish.find("confComputeDeriveSessionKeys_HAL(pGpu, pConfCompute)"),
                 establish.find("NV_SPDM_REQUESTER_SECRETS_DERIVED")]
        expect(-1 not in steps and steps == sorted(steps),
               "_kgspEstablishSpdmSession no longer runs the session, then derives keys, then signals the GPU")

    # The capture sits in spdmMessageProcess_GH100. Every GPU that runs an SPDM session must use it.
    # Any other implementation must be a placeholder that only refuses. Its
    # generated name differs between releases, so its body is checked.
    process = re.findall(r"__spdmMessageProcess__ = &(spdmMessageProcess_\w+);", files["nvoc_c"])
    placeholders = [name for name in process[1:]
                    if re.search(rf"static inline NV_STATUS {name}\([^)]*\)\s*\{{\s*return NV_ERR_NOT_SUPPORTED;\s*\}}",
                                 nvoc) is None]
    expect(process[:1] == ["spdmMessageProcess_GH100"] and not placeholders,
           f"GPUs reach their SPDM responder through other functions too: {process}")

    start = function_body(files["spdm"], "spdmStart_IMPL")
    expect(start is not None and "libspdm_init_connection" in start and "libspdm_start_session" in start,
           "spdmStart_IMPL no longer runs the whole session")
    establish_session = function_body(files["spdm"], "spdmEstablishSession_IMPL")
    expect(establish_session is not None
           and -1 < establish_session.find("spdmContextInit(pGpu, pSpdm)") < establish_session.find("spdmStart(pGpu, pSpdm)"),
           "spdmEstablishSession_IMPL no longer sets up the transport before spdmStart")

    transport = files["transport"]
    expect(re.search(r"NvU32 msgType;\s*NvU32 msgSizeByte;\s*NvU32 version;\s*\} NV_SPDM_DESC_HEADER", transport) is not None,
           "NV_SPDM_DESC_HEADER has different fields")
    expect(re.search(r"^#define NV_SPDM_SYSMEM_SURFACE_SIZE_PAGE_ALIGNED\s+\(0x2000\)", transport, flags=re.MULTILINE) is not None,
           "the largest shared buffer is no longer 0x2000 bytes; change NV_SPDM_RELAY_MAX_FRAME")

    expect(re.search(r"^#define CC_EXPORT_MASTER_KEY_SIZE_BYTES\s+32\b", files["keystore"], flags=re.MULTILINE) is not None,
           "CC_EXPORT_MASTER_KEY_SIZE_BYTES is not 32")

    expect(re.search(r"^#define INVALID_SESSION_ID\s+0\s*$", files["libspdm"], flags=re.MULTILINE) is not None,
           "INVALID_SESSION_ID is not 0; change SPDM_RELAY_NO_SESSION_ID")

    # The key package's hooks. Each derivation they stand in for must be where they expect it.
    derive_key = function_body(files["keystore_gh100"], "confComputeKeyStoreDeriveKey_GH100(ConfidentialCompute *pConfCompute, NvU32 globalKeyId)")
    expect(derive_key is not None and "CC_GKEYID_GET_STR(globalKeyId)" in derive_key
           and derive_key.count("libspdm_hkdf_sha256_expand(pConfCompute->m_exportMasterKey,") == 1,
           "confComputeKeyStoreDeriveKey_GH100 no longer derives a labelled key from the export master key")
    initial = function_body(files["keystore_gb100"], "confComputeDeriveInitialKeySeed_GB100")
    expect(initial is not None and "CC_KEYID_PERCHANNEL_INITIAL_KEYSEED" in initial,
           "confComputeDeriveInitialKeySeed_GB100 no longer derives the first channel seed")
    via_channel = function_body(files["keystore_gb100"], "confComputeKeyStoreDeriveViaChannel_GB100")
    expect(via_channel is not None
           and via_channel.count("confComputeGetAndUpdateCurrentKeySeed_HAL(pConfCompute, curKeySeed)") == 1
           and "clientKmb.encryptBundle.key" in via_channel and "clientKmb.decryptBundle.key" in via_channel
           and "CC_KEYID_PERCHANNEL_CPU_GPU_UPDATE_KEY" in via_channel,
           "confComputeKeyStoreDeriveViaChannel_GB100 no longer keys a channel from the seed chain")

    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("driver_tree", type=pathlib.Path)
    parser.add_argument("--check", action="store_true", help="report what would change and write nothing")
    args = parser.parse_args()

    tree = args.driver_tree
    if not (tree / "kernel-open").is_dir() or not (tree / "src/nvidia").is_dir():
        sys.exit(f"error: {tree} is not the top of an open-gpu-kernel-modules tree.")

    for source, _ in NEW_FILES:
        if not (HERE / source).is_file():
            sys.exit(f"error: {source} is missing from {HERE}.")
    package_h = (HERE / "../../sentry/nv_key_package.h").read_text(encoding="utf-8")
    ioctl_h = (HERE / "nv-spdm-relay-ioctl.h").read_text(encoding="utf-8")
    size = re.search(r"^#define NV_SPDM_RELAY_PACKAGE_SIZE\s+(\d+)", ioctl_h, flags=re.MULTILINE)
    filler = re.search(r'^#define NV_KEY_PACKAGE_WITHHELD_FILLER\s+"([^"]*)"', package_h, flags=re.MULTILINE)
    if size is None or int(size.group(1)) != 80 + 16 * 64 + 32 * 64 or "MAX_LABELS           16" not in package_h \
            or "MAX_CHANNELS         32" not in package_h or filler is None or len(filler.group(1)) != 32:
        sys.exit("error: NV_SPDM_RELAY_PACKAGE_SIZE and nv_key_package.h disagree, or the filler is not 32 characters.")

    def read(path):
        if not (tree / path).is_file():
            sys.exit(f"error: {tree / path} not found.")
        return (tree / path).read_text(encoding="utf-8")

    problems = check_tree({key: read(path) for key, path in CHECKED.items()})
    spdm_text = read(SPDM_C)
    gh100_text = read(SPDM_GH100_C)
    if ("spdmRelaySession" in spdm_text and "spdmRelayDelay(pGpu);" not in spdm_text) or \
       ("spdmRelayCapture(" in gh100_text):
        problems.append("this tree has an older version of the relay. Start again from a fresh copy of the driver.")
    if problems:
        sys.exit("error: this driver tree differs from release 620.85.02:\n  - " + "\n  - ".join(problems))

    originals = {path: read(path) for path in {entry[0] for entry in INSERTIONS}}
    patched = dict(originals)
    counts = {path: 0 for path in originals}
    try:
        for path, where, anchor, addition in INSERTIONS:
            after = insert(path, patched[path], where, anchor, addition)
            counts[path] += after != patched[path]
            patched[path] = after
    except PatchError as error:
        sys.exit(f"error: {error}")

    for path in sorted(patched):
        added = counts[path]
        print(f"{path}: " + ("already patched" if added == 0 else f"{added} insertion" + ("s" if added > 1 else "")))
        if not args.check and added:
            (tree / path).write_text(patched[path], encoding="utf-8", newline="\n")

    for source, destination in NEW_FILES:
        print(f"{destination}: copied")
        if not args.check:
            shutil.copyfile(HERE / source, tree / destination)

    print("check only, nothing written" if args.check else f"done: {tree}")


if __name__ == "__main__":
    main()
