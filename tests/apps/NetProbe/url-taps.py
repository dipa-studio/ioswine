"""Turn measured iPhone URL key centres (360x800 pt) into probe-071 tap actions."""

import argparse
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("keymap", type=Path, help="one key x y per line; mode key: 123")
    parser.add_argument("--port", type=int, default=18776)
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("port outside 1..65535")
    centres = {}
    for line in args.keymap.read_text().splitlines():
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        key, x, y = line.split()
        x, y = int(x), int(y)
        if key in centres or not (0 <= x < 360 and 0 <= y < 800):
            parser.error(f"duplicate key or invalid CGPoint for {key}")
        centres[key] = f"tap:{4*x},{4*y}"
    # Letters first; on an iPhone URL keyplane the 123 pane has ':', '/',
    # digits and '.'. Never press Return, read a pasteboard or type other text.
    keys = [*"http", "123", *f"://127.0.0.1:{args.port}"]
    missing = set(keys) - centres.keys()
    if missing:
        parser.error("missing key centres: " + ", ".join(sorted(missing)))
    print(" ".join(centres[key] for key in keys))


if __name__ == "__main__":
    main()
