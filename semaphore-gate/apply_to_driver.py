#!/usr/bin/env python3
"""Add the DBLV semaphore-gate test to an NVIDIA open-gpu-kernel-modules tree.

Usage:
    python3 apply_to_driver.py /path/to/open-gpu-kernel-modules
    python3 apply_to_driver.py /path/to/open-gpu-kernel-modules --check

The script copies two files into kernel-open/nvidia-uvm/ and adds a line or
two to each of four driver files: the build list, the test list, the test
call table, and the module's exit, where the test frees what it keeps from
one run to the next. For step 3, the doorbell, it also adds a small
hook to the driver's work launch in uvm_channel.c and uvm_channel.h: one push
named by the test is queued with its doorbell held back, and the test rings
the doorbell from the CPU. Other work is launched as before. For step 4, the
doorbell without Confidential Computing, a second hook does the same in the
driver's ordinary launch: GPPut is written, the doorbell is not.

A tree patched by an earlier copy of this script, without the second hook,
counts as patched: start from a fresh tree to get it.

It does not use a diff, so it tolerates small differences between driver
releases. It stops without writing anything if an anchor is missing, or if a
constant that the runner relies on has a different value in this tree.
Running it twice is harmless.

Written against release 620.85.02. Also checked on 595.112.07 and 580.126.09.
"""

import argparse
import pathlib
import re
import shutil
import sys

HERE = pathlib.Path(__file__).resolve().parent
UVM_DIR = pathlib.PurePosixPath("kernel-open/nvidia-uvm")

NEW_FILES = ["uvm_dblv_gate_ioctl.h", "uvm_dblv_gate_test.c"]

# Present, in some letter case, in every line this script adds.
MARKER = "dblv_gate"

# file name -> (anchor regex matching one whole line, text to add after it)
INSERTIONS = {
    "nvidia-uvm-sources.Kbuild": (
        r"^NVIDIA_UVM_SOURCES \+= nvidia-uvm/uvm_host_test\.c[ \t]*$",
        "NVIDIA_UVM_SOURCES += nvidia-uvm/uvm_dblv_gate_test.c\n",
    ),
    "uvm_test.h": (
        r"^NV_STATUS uvm_test_host_sanity\(UVM_TEST_HOST_SANITY_PARAMS \*params, struct file \*filp\);[ \t]*$",
        '#include "uvm_dblv_gate_ioctl.h"\n'
        "NV_STATUS uvm_test_dblv_gate(UVM_TEST_DBLV_GATE_PARAMS *params, struct file *filp);\n"
        "void uvm_dblv_gate_exit(void);\n",
    ),
    "uvm.c": (
        r"^    uvm_chardev_exit\(\);[ \t]*$",
        "\n"
        "    // DBLV gate test: free the buffers, and the hold on the GPU, that it\n"
        "    // keeps from one run to the next. No call can come in by now.\n"
        "    uvm_dblv_gate_exit();\n",
    ),
    "uvm_test.c": (
        r"^[ \t]*UVM_ROUTE_CMD_STACK_INIT_CHECK\(UVM_TEST_HOST_SANITY,[ \t]*uvm_test_host_sanity\);[ \t]*$",
        "        UVM_ROUTE_CMD_STACK_INIT_CHECK(UVM_TEST_DBLV_GATE,                    uvm_test_dblv_gate);\n",
    ),
}

# The doorbell hook (step 3).
CHANNEL_C = "uvm_channel.c"
CHANNEL_H = "uvm_channel.h"

HOOK_DEFINITIONS = """// DBLV gate test (uvm_dblv_gate_test.c), added by apply_to_driver.py: the one
// push whose doorbell is held back when it is launched through the WLC. The
// test rings that doorbell from the CPU. NULL at all other times.
uvm_push_t *uvm_dblv_gate_hold_doorbell_push;

// DBLV gate test: ring a channel's doorbell from the CPU, as the WLC launch
// itself does in internal_channel_submit_work_wlc().
void uvm_dblv_gate_ring_doorbell(uvm_channel_t *channel)
{
    wmb();
    UVM_GPU_WRITE_ONCE(*channel->channel_info.workSubmissionOffset, TOKEN);
}

// DBLV gate test, step 4: the ordinary launch's write of GPPut
// (write_gpu_put in the host HAL, Volta and later), without the doorbell
// ring that ends it there. On a GPU that starts work on the GPPut write
// alone (before Volta) the round runs early, and the test flags it.
void uvm_dblv_gate_write_gpu_put_held(uvm_channel_t *channel, NvU32 gpu_put)
{
    if (channel->channel_info.dummyBar1Mapping)
        UVM_GPU_READ_ONCE(*channel->channel_info.dummyBar1Mapping);

    UVM_GPU_WRITE_ONCE(*channel->channel_info.gpPut, gpu_put);

    wmb();
}

"""

HOOK_DECLARATIONS = """// DBLV gate test (uvm_dblv_gate_test.c), added by apply_to_driver.py.
extern uvm_push_t *uvm_dblv_gate_hold_doorbell_push;
void uvm_dblv_gate_ring_doorbell(uvm_channel_t *channel);
void uvm_dblv_gate_write_gpu_put_held(uvm_channel_t *channel, NvU32 gpu_put);

"""

# Files read only to check the constants that dblv_gate.c hard-codes.
CHECKED_FILES = ["uvm_ioctl.h", "uvm_linux_ioctl.h", "uvm_test_ioctl.h", "uvm_api.h", "uvm_hal.h"]


class PatchError(Exception):
    pass


def insert_after(name, text):
    """Return text with the insertion for this file added, or unchanged if present."""
    anchor, addition = INSERTIONS[name]
    if MARKER in text.lower():
        return text
    matches = list(re.finditer(anchor, text, flags=re.MULTILINE))
    if len(matches) != 1:
        raise PatchError(f"{name}: expected one anchor line, found {len(matches)}: {anchor}")
    end = matches[0].end()
    # Step past the line ending of the anchor line.
    newline = text.find("\n", end)
    if newline == -1:
        raise PatchError(f"{name}: anchor line has no line ending")
    return text[: newline + 1] + addition + text[newline + 1 :]


def define_value(text, name):
    """Return the text of a one-line #define, or None."""
    match = re.search(rf"^#\s*define\s+{re.escape(name)}\s+(.+?)\s*$", text, flags=re.MULTILINE)
    return match.group(1) if match else None


def check_constants(files):
    """Compare the driver tree with what the runner and the test file assume."""
    problems = []

    def expect(condition, message):
        if not condition:
            problems.append(message)

    linux_ioctl = files["uvm_linux_ioctl.h"]
    ioctl = files["uvm_ioctl.h"]
    test_ioctl = files["uvm_test_ioctl.h"]

    expect(define_value(linux_ioctl, "UVM_INITIALIZE") == "0x30000001",
           "UVM_INITIALIZE is not 0x30000001")
    expect(define_value(ioctl, "UVM_REGISTER_GPU") == "UVM_IOCTL_BASE(37)",
           "UVM_REGISTER_GPU is not UVM_IOCTL_BASE(37)")
    expect(re.search(r"^#\s*define\s+UVM_IOCTL_BASE\(i\)\s+i\s*$", ioctl, flags=re.MULTILINE) is not None,
           "UVM_IOCTL_BASE(i) is not plain i on Linux")

    register = re.search(r"typedef struct\s*\{([^}]*)\}\s*UVM_REGISTER_GPU_PARAMS;", ioctl)
    if register:
        fields = re.findall(r"^\s*(\w+)\s+(\w+)\s*;", register.group(1), flags=re.MULTILINE)
        wanted = [
            ("NvProcessorUuid", "gpu_uuid"),
            ("NvBool", "numaEnabled"),
            ("NvS32", "numaNodeId"),
            ("NvS32", "rmCtrlFd"),
            ("NvHandle", "hClient"),
            ("NvHandle", "hSmcPartRef"),
            ("NV_STATUS", "rmStatus"),
        ]
        expect(fields == wanted, f"UVM_REGISTER_GPU_PARAMS has different fields: {fields}")
    else:
        problems.append("UVM_REGISTER_GPU_PARAMS not found")

    expect(define_value(test_ioctl, "UVM_TEST_IOCTL_BASE(i)") == "UVM_IOCTL_BASE(200 + i)",
           "UVM_TEST_IOCTL_BASE(i) is not UVM_IOCTL_BASE(200 + i)")
    expect(define_value(test_ioctl, "UVM_TEST_HOST_SANITY") == "UVM_TEST_IOCTL_BASE(88)",
           "UVM_TEST_HOST_SANITY is not UVM_TEST_IOCTL_BASE(88); pass the right number to dblv_gate --stock")

    used = {int(n) for n in re.findall(r"UVM_TEST_IOCTL_BASE\((\d+)\)", test_ioctl)}
    expect(900 not in used, "test call number 900 is already used in this tree")

    expect("UVM_ROUTE_CMD_STACK_INIT_CHECK" in files["uvm_api.h"],
           "UVM_ROUTE_CMD_STACK_INIT_CHECK not found in uvm_api.h")
    stack_limit = define_value(files["uvm_api.h"], "UVM_MAX_IOCTL_PARAM_STACK_SIZE")
    expect(stack_limit is not None and stack_limit.isdigit() and int(stack_limit) >= 80,
           f"UVM_MAX_IOCTL_PARAM_STACK_SIZE is {stack_limit}; the test call, 80 bytes, must fit")
    expect("semaphore_acquire" in files["uvm_hal.h"],
           "the host HAL has no semaphore_acquire in this tree")

    return problems


def patch_channel_c(text):
    """Add the doorbell hook to the WLC launch in uvm_channel.c."""
    if MARKER in text.lower():
        return text

    starts = list(re.finditer(r"^static void internal_channel_submit_work_indirect_wlc\(", text, flags=re.MULTILINE))
    if len(starts) != 1:
        raise PatchError(f"{CHANNEL_C}: expected one internal_channel_submit_work_indirect_wlc(), found {len(starts)}")
    start = starts[0].start()
    end = text.find("\n}\n", start)
    if end == -1:
        raise PatchError(f"{CHANNEL_C}: the end of internal_channel_submit_work_indirect_wlc() was not found")
    end += 3

    # The doorbell token, written as this release's own WLC launch writes it.
    tokens = re.findall(r"UVM_GPU_WRITE_ONCE\(\*wlc_channel->channel_info\.workSubmissionOffset,\s*(.+?)\);",
                        text, flags=re.DOTALL)
    if len(tokens) != 1:
        raise PatchError(f"{CHANNEL_C}: expected one WLC doorbell write, found {len(tokens)}")
    token = " ".join(tokens[0].split()).replace("wlc_channel", "channel")

    # In the indirect launch, the GPU's own ring of the target channel's doorbell.
    body = text[start:end]
    rings = list(re.finditer(
        r"^([ \t]+)uvm_push_set_flag\(&indirect_push, UVM_PUSH_FLAG_NEXT_MEMBAR_GPU\);\n"
        r"[ \t]+do_semaphore_release\(&indirect_push,\s*"
        r"push->channel->channel_info\.workSubmissionOffsetGpuVa,\s*[^;]+\);\n",
        body, flags=re.MULTILINE))
    if len(rings) != 1:
        raise PatchError(f"{CHANNEL_C}: expected one doorbell ring in the indirect WLC launch, found {len(rings)}")
    ring = rings[0]
    indent = ring.group(1)
    held = (
        f"{indent}// DBLV gate test (uvm_dblv_gate_test.c): the push the test names is\n"
        f"{indent}// queued, but its doorbell is left for the test to ring from the CPU.\n"
        f"{indent}if (push == READ_ONCE(uvm_dblv_gate_hold_doorbell_push)) {{\n"
        f"{indent}    WRITE_ONCE(uvm_dblv_gate_hold_doorbell_push, NULL);\n"
        f"{indent}}}\n"
        f"{indent}else {{\n"
        + "".join(f"    {line}\n" for line in ring.group(0).rstrip("\n").split("\n"))
        + f"{indent}}}\n"
    )
    body = body[: ring.start()] + held + body[ring.end():]

    text = text[:start] + HOOK_DEFINITIONS.replace("TOKEN", token) + body + text[end:]
    return patch_plain_launch(text)


def patch_plain_launch(text):
    """Step 4: hold the doorbell in the ordinary launch, internal_channel_submit_work()."""
    starts = list(re.finditer(r"^static void internal_channel_submit_work\(", text, flags=re.MULTILINE))
    if len(starts) != 1:
        raise PatchError(f"{CHANNEL_C}: expected one internal_channel_submit_work(), found {len(starts)}")
    start = starts[0].start()
    end = text.find("\n}\n", start)
    if end == -1:
        raise PatchError(f"{CHANNEL_C}: the end of internal_channel_submit_work() was not found")
    end += 3

    body = text[start:end]
    writes = list(re.finditer(r"^([ \t]+)gpu->parent->host_hal->write_gpu_put\(channel, new_gpu_put\);\n",
                              body, flags=re.MULTILINE))
    if len(writes) != 1:
        raise PatchError(f"{CHANNEL_C}: expected one write_gpu_put() in internal_channel_submit_work(), "
                         f"found {len(writes)}")
    write = writes[0]
    indent = write.group(1)
    held = (
        f"{indent}// DBLV gate test (uvm_dblv_gate_test.c), step 4: the push the test\n"
        f"{indent}// names is queued, but its doorbell is left for the test to ring.\n"
        f"{indent}if (push == READ_ONCE(uvm_dblv_gate_hold_doorbell_push)) {{\n"
        f"{indent}    WRITE_ONCE(uvm_dblv_gate_hold_doorbell_push, NULL);\n"
        f"{indent}    uvm_dblv_gate_write_gpu_put_held(channel, new_gpu_put);\n"
        f"{indent}}}\n"
        f"{indent}else {{\n"
        f"{indent}    gpu->parent->host_hal->write_gpu_put(channel, new_gpu_put);\n"
        f"{indent}}}\n"
    )
    body = body[: write.start()] + held + body[write.end():]
    return text[:start] + body + text[end:]


def patch_channel_h(text):
    """Declare the doorbell hook at the end of uvm_channel.h."""
    if MARKER in text.lower():
        return text
    ends = list(re.finditer(r"^#endif // __UVM_CHANNEL_H__[ \t]*$", text, flags=re.MULTILINE))
    if len(ends) != 1:
        raise PatchError(f"{CHANNEL_H}: expected one closing #endif // __UVM_CHANNEL_H__, found {len(ends)}")
    return text[: ends[0].start()] + HOOK_DECLARATIONS + text[ends[0].start():]


def transform(files):
    """Take {name: text} for the driver files and return {name: new text}."""
    problems = check_constants(files)
    if problems:
        raise PatchError("this driver tree differs from release 620.85.02:\n  - " + "\n  - ".join(problems))
    patched = {name: insert_after(name, files[name]) for name in INSERTIONS}
    patched[CHANNEL_C] = patch_channel_c(files[CHANNEL_C])
    patched[CHANNEL_H] = patch_channel_h(files[CHANNEL_H])
    return patched


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("driver_tree", type=pathlib.Path)
    parser.add_argument("--check", action="store_true", help="report what would change and write nothing")
    args = parser.parse_args()

    uvm = args.driver_tree / UVM_DIR
    if not uvm.is_dir():
        sys.exit(f"error: {uvm} is not a folder. Pass the top of an open-gpu-kernel-modules tree.")

    for name in NEW_FILES:
        if not (HERE / name).is_file():
            sys.exit(f"error: {name} is missing beside this script.")

    files = {}
    for name in list(INSERTIONS) + [CHANNEL_C, CHANNEL_H] + CHECKED_FILES:
        path = uvm / name
        if not path.is_file():
            sys.exit(f"error: {path} not found.")
        files[name] = path.read_text(encoding="utf-8")

    try:
        patched = transform(files)
    except PatchError as error:
        sys.exit(f"error: {error}")

    for name, text in patched.items():
        state = "already patched" if text == files[name] else "patched"
        print(f"{name}: {state}")
        if not args.check and text != files[name]:
            (uvm / name).write_text(text, encoding="utf-8", newline="\n")

    for name in NEW_FILES:
        print(f"{name}: copied")
        if not args.check:
            shutil.copyfile(HERE / name, uvm / name)

    print("check only, nothing written" if args.check else f"done: {uvm}")


if __name__ == "__main__":
    main()
