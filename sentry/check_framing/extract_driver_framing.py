#!/usr/bin/env python3
"""Pull NVIDIA's SPDM framing code out of the driver source, for driver_framing.c.

Usage:
    extract_driver_framing.py OUT_DIR [--driver-dir DIR] [--tag 620.85.02]

With --driver-dir it reads a checkout of NVIDIA/open-gpu-kernel-modules.
Without it, it fetches the two files it needs from GitHub at --tag.

It writes into OUT_DIR:
    rmspdmtransport.h       the driver's header, unchanged
    driver_framing.inc      five functions from spdm_gh100.c, cut out whole

Nothing from the driver is kept in this repository. If a function is missing
or has moved, this stops.
"""

import argparse
import pathlib
import sys
import urllib.request

RAW = "https://raw.githubusercontent.com/NVIDIA/open-gpu-kernel-modules/{tag}/{path}"

TRANSPORT_HEADER = "src/nvidia/arch/nvalloc/common/inc/spdm/rmspdmtransport.h"
SPDM_GH100 = "src/nvidia/src/kernel/gpu/spdm/arch/hopper/spdm_gh100.c"

FUNCTIONS = (
    "_spdmGetSecuredMessageVersionGsp",
    "_spdmGetSecuredMessageSequenceNumberGsp",
    "_spdmGetSecuredMessageMaxRandomNumberCountGsp",
    "_spdmEncodeMessageGsp",
    "_spdmDecodeMessageGsp",
)


def read_source(path, driver_dir, tag):
    if driver_dir:
        return (pathlib.Path(driver_dir) / path).read_text(encoding="utf-8")
    with urllib.request.urlopen(RAW.format(tag=tag, path=path), timeout=60) as reply:
        return reply.read().decode("utf-8")


def cut_function(text, name):
    """Return a whole function. The driver writes the return type, then the name alone on a line."""
    lines = text.splitlines()
    starts = [i for i, line in enumerate(lines) if line.strip() == name and i > 0]
    if len(starts) != 1:
        raise SystemExit(f"error: expected one definition of {name}, found {len(starts)}")
    for last in range(starts[0], len(lines)):
        if lines[last] == "}":
            return "\n".join(lines[starts[0] - 1:last + 1]) + "\n"
    raise SystemExit(f"error: no end found for {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("out_dir")
    parser.add_argument("--driver-dir")
    parser.add_argument("--tag", default="620.85.02")
    args = parser.parse_args()

    out = pathlib.Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)

    header = read_source(TRANSPORT_HEADER, args.driver_dir, args.tag)
    gh100 = read_source(SPDM_GH100, args.driver_dir, args.tag)
    functions = "\n".join(cut_function(gh100, name) for name in FUNCTIONS)

    (out / "rmspdmtransport.h").write_text(header, encoding="utf-8")
    (out / "driver_framing.inc").write_text(functions, encoding="utf-8")

    where = args.driver_dir or f"GitHub, tag {args.tag}"
    print(f"driver framing code extracted from {where} into {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
