#!/usr/bin/env python3
"""Pull NVIDIA's key-derivation code out of the driver source, for check_keys.c.

Usage:
    extract_driver_code.py OUT_DIR [--driver-dir DIR] [--tag 620.85.02] [--relay-hooks]

With --driver-dir it reads a checkout of NVIDIA/open-gpu-kernel-modules.
Without it, it fetches the few files it needs from GitHub at --tag.

It writes into OUT_DIR:
    cc_drv.h, cc_keystore.h     the driver's headers, unchanged
    driver_slot.inc             the key-slot lookup
    driver_gh100.inc            label-based derivation and key rotation
    driver_gb100.inc            per-channel derivation

With --relay-hooks the two keystore files first get the three hooks that
../../spdm-relay/apply_to_driver.py adds for a Sentry's key package, by that
script's own code.

Nothing from the driver is kept in this repository. The functions are cut out
whole and compiled as they are. If one is missing or has moved, this stops.
"""

import argparse
import importlib.util
import pathlib
import re
import sys
import urllib.request

RAW = "https://raw.githubusercontent.com/NVIDIA/open-gpu-kernel-modules/{tag}/{path}"

CC_DRV = "src/common/sdk/nvidia/inc/cc_drv.h"
CC_KEYSTORE = "src/nvidia/arch/nvalloc/common/inc/conf_compute/cc_keystore.h"
CONF_COMPUTE = "src/nvidia/src/kernel/gpu/conf_compute/conf_compute.c"
KEYSTORE_GH100 = "src/nvidia/src/kernel/gpu/conf_compute/arch/hopper/conf_compute_keystore_gh100.c"
KEYSTORE_GB100 = "src/nvidia/src/kernel/gpu/conf_compute/arch/blackwell/conf_compute_keystore_gb100.c"


def read_source(path, driver_dir, tag):
    if driver_dir:
        return (pathlib.Path(driver_dir) / path).read_text(encoding="utf-8")
    with urllib.request.urlopen(RAW.format(tag=tag, path=path), timeout=60) as reply:
        return reply.read().decode("utf-8")


def cut_function(text, name):
    """Return the whole definition of a function, from its return type to its closing brace."""
    lines = text.splitlines()
    starts = [
        i for i, line in enumerate(lines)
        if re.match(r"^(?:[A-Za-z_][\w \t\*]*?[ \t\*])?" + re.escape(name) + r"\s*(\(.*)?$", line)
        and not line.rstrip().endswith(";")
    ]
    if len(starts) != 1:
        raise SystemExit(f"error: expected one definition of {name}, found {len(starts)}")

    first = starts[0]
    if lines[first].startswith(name):
        first -= 1                      # the return type is on the line above

    for last in range(starts[0], len(lines)):
        if lines[last] == "}":
            return "\n".join(lines[first:last + 1]) + "\n"
    raise SystemExit(f"error: no end found for {name}")


def cut_between(text, first_marker, last_marker):
    """Return the lines from the one that starts with first_marker to the one that starts with last_marker."""
    lines = text.splitlines()
    first = [i for i, line in enumerate(lines) if line.startswith(first_marker)]
    if len(first) != 1:
        raise SystemExit(f"error: expected one line starting {first_marker!r}, found {len(first)}")
    for last in range(first[0], len(lines)):
        if lines[last].startswith(last_marker):
            return "\n".join(lines[first[0]:last + 1]) + "\n"
    raise SystemExit(f"error: no line starting {last_marker!r} after {first_marker!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("out_dir")
    parser.add_argument("--driver-dir")
    parser.add_argument("--tag", default="620.85.02")
    parser.add_argument("--relay-hooks", action="store_true",
                        help="add the key-package hooks of ../../spdm-relay/apply_to_driver.py first")
    args = parser.parse_args()

    hooks = None
    if args.relay_hooks:
        installer = pathlib.Path(__file__).resolve().parents[2] / "spdm-relay" / "apply_to_driver.py"
        spec = importlib.util.spec_from_file_location("relay_installer", installer)
        hooks = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(hooks)

    def hooked(path, text):
        if hooks is None:
            return text
        for file, where, anchor, addition in hooks.KEYSTORE_INSERTIONS:
            if file == path:
                after = hooks.insert(path, text, where, anchor, addition)
                if after == text:
                    raise SystemExit(f"error: a relay hook did not go into {path}")
                text = after
        return text

    out = pathlib.Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)

    def source(path):
        return read_source(path, args.driver_dir, args.tag)

    (out / "cc_drv.h").write_text(source(CC_DRV), encoding="utf-8")
    (out / "cc_keystore.h").write_text(source(CC_KEYSTORE), encoding="utf-8")

    conf_compute = source(CONF_COMPUTE)
    (out / "driver_slot.inc").write_text(
        cut_function(conf_compute, "_confComputeGetKeyspaceSize")
        + "\n"
        + cut_function(conf_compute, "confComputeGetKeySlotFromGlobalKeyId_IMPL"),
        encoding="utf-8")

    gh100 = hooked(KEYSTORE_GH100, source(KEYSTORE_GH100))
    (out / "driver_gh100.inc").write_text(
        cut_between(gh100, "typedef struct cryptoBundle_t", "typedef cryptoBundle_t keySlot_t")
        + "\n"
        + cut_function(gh100, "confComputeKeyStoreDeriveKey_GH100")
        + "\n"
        + cut_function(gh100, "confComputeKeyStoreUpdateKey_GH100"),
        encoding="utf-8")

    gb100 = hooked(KEYSTORE_GB100, source(KEYSTORE_GB100))
    (out / "driver_gb100.inc").write_text(
        "\n".join(cut_function(gb100, name) for name in (
            "confComputeGetCurrentKeySeed_GB100",
            "confComputeDeriveInitialKeySeed_GB100",
            "confComputeGetAndUpdateCurrentKeySeed_GB100",
            "confComputeKeyStoreDeriveViaChannel_GB100",
        )),
        encoding="utf-8")

    where = args.driver_dir or f"GitHub, tag {args.tag}"
    print(f"driver code extracted from {where} into {out}" + (", with the relay's hooks" if hooks else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
