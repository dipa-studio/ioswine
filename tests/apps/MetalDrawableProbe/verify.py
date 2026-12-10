"""Check a guest log and two independent, portrait presenter/display captures."""

import argparse
from pathlib import Path
import re
import struct
import subprocess
import sys


def check_log(path):
    log = path.read_text(errors="replace")
    if re.search(r"\[(?:snapshot|carender)\] frame |MetalDrawableProbe: STOP ", log):
        raise ValueError("guest stopped or logged a CPU-rendered frame")
    messages = [s.removeprefix("MetalDrawableProbe: ") for s in log.splitlines()
                if s.startswith("MetalDrawableProbe: ")]
    required = [r"snapshot=(?:unset|0) carender=(?:unset|0)",
                r"factory=MTLCreateSystemDefaultDevice begin", r"factory=device class=.+",
                r"device-name=.+ registryID=0x[0-9a-f]+", r"queue=ok class=.+", r"layer=ok class=.+"]
    for n in (1, 2):
        required.extend(f"frame={n} {event}" for event in (
            "drawable=ok format=BGRA8Unorm size=64x64", "presentDrawable begin", "commit begin",
            "waitUntilCompleted begin", "command-status=4", "drawable-pixels=4096/4096"))
    required.append("guest-drawable-readback=ok display=unverified")
    last = -1
    for event in required:
        indexes = [i for i, msg in enumerate(messages) if re.fullmatch(event, msg)]
        if len(indexes) != 1 or indexes[0] <= last:
            raise ValueError(f"missing, repeated or out-of-order guest stage: {event}")
        last = indexes[0]


def capture(path, viewport):
    with path.open("rb") as f:
        header = f.read(24)
    if not header.startswith(b"\x89PNG\r\n\x1a\n\0\0\0\rIHDR") or len(header) != 24:
        raise ValueError(f"{path}: expected screen PNG")
    w, h = struct.unpack(">II", header[16:24])
    if not 160 <= w < h <= 8192:
        raise ValueError(f"{path}: expected a portrait display capture, got {w}x{h}")
    x, y, vw, vh = viewport or (0, 0, w, h)
    if min(x, y) < 0 or min(vw, vh) < 128 or x + vw > w or y + vh > h:
        raise ValueError(f"{path}: invalid app viewport")
    cmd = ["magick", "-regard-warnings", f"png:{path.resolve()}", "-crop", f"{vw}x{vh}+{x}+{y}",
           "+repage", "-sample", "64x64!", "-background", "black", "-alpha", "remove", "-alpha", "off",
           "-colorspace", "sRGB", "-depth", "8", "rgb:-"]
    raw = subprocess.run(cmd, check=True, capture_output=True, timeout=15).stdout
    if len(raw) != 64 * 64 * 3:
        raise ValueError(f"{path}: expected one screen image")
    return (w, h), list(struct.iter_unpack("BBB", raw))


def check_capture(pixels, frame):
    # Keep away from system bars and the filtering boundary of the scaled scissor rect.
    cyan, magenta, yellow = (0, 255, 255), (255, 0, 255), (255, 255, 0)
    groups = {}
    for y in range(6, 58):
        for x in range(5, 59):
            if 30 <= x <= 33 or 54 <= x <= 57 or 14 <= y <= 17 or 46 <= y <= 49:
                continue
            color = cyan if frame == 1 else (yellow if 32 <= x < 56 and 16 <= y < 48 else magenta)
            actual = pixels[y * 64 + x]
            groups.setdefault(color, []).append(max(abs(a - b) for a, b in zip(actual, color)) <= 32)
    for rgb, sampled in groups.items():
        coverage = sum(sampled) / len(sampled)
        if coverage < 0.95:
            raise ValueError(f"frame {frame}: only {coverage:.1%} of expected RGB {rgb} region matched")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("guest_log", type=Path)
    parser.add_argument("first_screen", type=Path)
    parser.add_argument("second_screen", type=Path)
    parser.add_argument("--viewport", type=int, nargs=4, metavar=("X", "Y", "WIDTH", "HEIGHT"),
                        help="app view in screen pixels if the presenter letterboxes it")
    args = parser.parse_args()
    check_log(args.guest_log)
    first_size, first = capture(args.first_screen, args.viewport)
    second_size, second = capture(args.second_screen, args.viewport)
    if first_size != second_size:
        raise ValueError("capture sizes differ")
    check_capture(first, 1)
    check_capture(second, 2)
    print("Guest drawable readbacks and both supplied display captures match. Vulkan backend unverified.")


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, subprocess.SubprocessError) as exc:
        sys.exit(f"MetalDrawableProbe verification failed: {exc}")
