#!/usr/bin/env python3
# SPDX-License-Identifier: CC0-1.0
"""Create a new series directory with a three-page CBZ and its cover, both CC0-1.0."""

import argparse
from hashlib import sha256
from pathlib import Path
import struct
from zipfile import ZipFile, ZipInfo
import zlib


# Original bitmaps. The number can be read even if the presenter loses colour.
PAGES = (
    ("ffdb36", "181818", ("010", "110", "010", "010", "111")),
    ("173284", "ffffff", ("111", "001", "111", "100", "111")),
    ("bf264e", "ffffff", ("111", "001", "111", "001", "111")),
)
COMIC_INFO = b"""<?xml version="1.0" encoding="UTF-8"?>
<ComicInfo>
  <Series>SignalBook</Series><Number>1</Number><Manga>YesAndRightToLeft</Manga>
</ComicInfo>
"""


def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


def page_png(background, ink, digit):
    width, height = 48, 72
    rows = [bytearray(width) for _ in range(height)]
    for y, line in enumerate(digit):
        for x, bit in enumerate(line):
            if bit == "1":
                for row in rows[16 + y * 8:24 + y * 8]:
                    row[12 + x * 8:20 + x * 8] = b"\x01" * 8

    pixels = b"".join(b"\0" + row for row in rows)  # PNG filter: none
    # One uncompressed DEFLATE block: byte-for-byte stable across compressors.
    size = len(pixels)
    stream = b"\x78\x01\x01" + struct.pack("<HH", size, 0xffff - size) + pixels
    stream += struct.pack(">I", zlib.adler32(pixels))
    header = struct.pack(">IIBBBBB", width, height, 8, 3, 0, 0, 0)
    palette = bytes.fromhex(background + ink)
    return b"".join((b"\x89PNG\r\n\x1a\n", chunk(b"IHDR", header), chunk(b"PLTE", palette),
                     chunk(b"IDAT", stream), chunk(b"IEND", b"")))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="new output directory (use SignalBook for the scanner test)")
    dest = parser.parse_args().directory
    if dest.exists():
        parser.error(f"output already exists: {dest}")
    dest.mkdir(parents=True)

    pages = {f"{i:03}.png": page_png(*page) for i, page in enumerate(PAGES, start=1)}
    archive = dest / "Chapter-01.cbz"
    with ZipFile(archive, "x") as book:
        for name, data in [*pages.items(), ("ComicInfo.xml", COMIC_INFO)]:
            entry = ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))  # ZIP_STORED
            entry.create_system = 3  # Unix, independent of the generating host
            entry.external_attr = 0o100644 << 16
            book.writestr(entry, data)
    (dest / "cover.png").write_bytes(pages["001.png"])
    print(f"{sha256(archive.read_bytes()).hexdigest()}  {archive}")


if __name__ == "__main__":
    main()
