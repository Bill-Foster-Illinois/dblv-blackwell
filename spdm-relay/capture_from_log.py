#!/usr/bin/env python3
"""Turn the driver's capture lines in a kernel log into a capture file.

Usage:
    sudo dmesg | python3 capture_from_log.py --out capture.txt
    python3 capture_from_log.py --out capture.txt kernel.log [--session N]

With RmSpdmCapture=1, the patched driver writes every SPDM frame and the
GPU's answer to the kernel log, 32 bytes to a line:

    ... SPDM capture: FRAME DIRECTION SIZE OFFSET HEX

This script puts the lines back together and writes the frames in the same
form as spdm_relayd --capture: "> SIZE HEX" for a frame to the GPU, "< SIZE HEX"
for its answer. ../sentry/check_capture reads that form.

Each time the driver is loaded its frame count starts again at 1. That
begins a new session. The last session in the log is written unless
--session says otherwise.

It stops with an error if a line is missing, as when the kernel log has
overflowed. A frame with no answer at all is written, with a warning: the
GPU did not answer it. With dmesg's timestamps it also reports how long the session took.
"""

import argparse
import re
import sys

LINE = re.compile(r"(?:\[\s*(\d+\.\d+)\])?.*?SPDM capture: (\d+) ([<>]) (\d+) (\d+) ([0-9a-f]*)\s*$")


class CaptureError(Exception):
    pass


def read_sessions(lines):
    """[[{"frame", "direction", "size", "time", "chunks": {offset: bytes}}, ...], ...] in log order."""
    sessions, current, last_frame = [], {}, 0
    for line in lines:
        match = LINE.search(line)
        if not match:
            continue
        time, frame, direction, size, offset, data = match.groups()
        frame, size, offset = int(frame), int(size), int(offset)
        if frame < last_frame:
            sessions.append(current)
            current = {}
        last_frame = frame
        entry = current.setdefault((frame, direction), {
            "frame": frame, "direction": direction, "size": size,
            "time": float(time) if time else None, "chunks": {}})
        if entry["size"] != size:
            raise CaptureError(f"frame {frame} {direction}: two sizes, {entry['size']} and {size}")
        entry["chunks"][offset] = bytes.fromhex(data)
    if current:
        sessions.append(current)
    return sessions


def assemble(entry):
    data, offset = b"", 0
    while offset < entry["size"]:
        chunk = entry["chunks"].get(offset)
        if not chunk:
            raise CaptureError(f"frame {entry['frame']} {entry['direction']}: the line at byte {offset} is missing")
        data += chunk
        offset += len(chunk)
    if len(data) != entry["size"] or len(entry["chunks"]) != (entry["size"] + 31) // 32:
        raise CaptureError(f"frame {entry['frame']} {entry['direction']}: the lines do not add up to {entry['size']} bytes")
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("log", nargs="?", help="a kernel log. Without it, standard input.")
    parser.add_argument("--out", required=True, help="the capture file to write")
    parser.add_argument("--session", type=int, default=0, help="which session, counted from 1. Default: the last.")
    args = parser.parse_args()

    try:
        if args.log:
            with open(args.log, encoding="utf-8", errors="replace") as log:
                sessions = read_sessions(log)
        else:
            sessions = read_sessions(sys.stdin)
        if not sessions:
            raise CaptureError("no capture lines. Was the driver loaded with RmSpdmCapture=1?")
        index = (args.session or len(sessions)) - 1
        if not 0 <= index < len(sessions):
            raise CaptureError(f"there are {len(sessions)} sessions in the log")
        session = sessions[index]

        frames = sorted(session.values(), key=lambda e: (e["frame"], e["direction"] == "<"))
        numbers = sorted({e["frame"] for e in frames})
        if numbers != list(range(1, len(numbers) + 1)):
            raise CaptureError(f"frames are missing: the log has frames {numbers[0]} to {numbers[-1]}, "
                               f"but only {len(numbers)} of them")
        unanswered = []
        for number in numbers:
            if (number, ">") not in session:
                raise CaptureError(f"frame {number} lacks the frame itself, and has only an answer")
            if (number, "<") not in session:
                unanswered.append(number)

        with open(args.out, "w", encoding="ascii") as out:
            for entry in frames:
                out.write(f"{entry['direction']} {entry['size']} {assemble(entry).hex()}\n")
    except (CaptureError, OSError, ValueError) as error:
        sys.exit(f"error: {error}")

    print(f"session {index + 1} of {len(sessions)}: {len(numbers)} frames, written to {args.out}")
    for number in unanswered:
        print(f"warning: frame {number} has no answer. The GPU did not answer it, or the call failed.")
    times = [e["time"] for e in frames if e["time"] is not None]
    if len(times) == len(frames):
        print(f"from the first frame to the last answer: {(max(times) - min(times)) * 1000:.1f} ms by the kernel's clock")


if __name__ == "__main__":
    main()
