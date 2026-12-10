#!/usr/bin/env python3
"""Run against a plain or sanitizer build of tools/prepare-dsc.c."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

NAME = 'dyld_shared_cache_arm64e'
AUTH = 1 << 63
NEXT = 0x7ff << 52
BASE = 0x180000000
PAGE = 16384


def header():
    data = bytearray(PAGE)
    data[:16] = b'dyld_v1  arm64e\0'
    struct.pack_into('<II', data, 0x138, 0x200, 1)
    return data


def fixture(source):
    source.mkdir()
    main = header()
    struct.pack_into('<II', main, 0x188, 0x300, 1)
    struct.pack_into('<16sQ32s', main, 0x300, bytes(range(16)), 0, b'.01.dylddata')
    (source / NAME).write_bytes(main)
    data = header() + bytes(3 * PAGE)
    data[0x58:0x68] = bytes(range(16))
    struct.pack_into('<6Q2I', data, 0x200, BASE, PAGE*3, PAGE, 0x401, 30, 0, 3, 3)
    struct.pack_into('<4IQ3H', data, 0x401, 5, PAGE, 3, 0, BASE, 0, 8, 65535)
    # First page has a head plain, two distant auth slots separated by two
    # plain slots, and a final tagged plain. Second has *only* a tagged plain.
    slots = [0, 8, 4096, 8192, 16368, 16376]
    words = [5, AUTH | (3 << 50) | (0x1234 << 34) | 9, 7, 0, AUTH | 12, 0x81 << 34]
    for i, (off, v) in enumerate(zip(slots, words)):
        delta = (slots[i+1]-off)//8 if i+1 < len(slots) else 0
        struct.pack_into('<Q', data, PAGE+off, v | delta << 52)
    struct.pack_into('<Q', data, 2*PAGE+8, (0xff << 34) | 0x12345)
    (source / (NAME+'.01.dylddata')).write_bytes(data)
    return bytes(data)


def apply_like_loader(image):
    # Model the process-specific signature by XORing the key/discriminator
    # and final slot VA into the target. Preserve all nonpointer bytes too.
    data = bytearray(image[PAGE:]); metadata = {}
    for p, start in enumerate(struct.unpack_from('<3H', image, 0x401+24)):
        if start == 65535:
            continue
        off = p*PAGE+start
        while True:
            raw, = struct.unpack_from('<Q', data, off)
            value = BASE + (raw & 0x3ffffffff)
            if raw & AUTH:
                metadata[off] = raw & ~(NEXT | 0x3ffffffff)
                value ^= metadata[off] ^ (BASE+off)
            else:
                value |= ((raw >> 34) & 0xff) << 56
            struct.pack_into('<Q', data, off, value)
            step = ((raw & NEXT) >> 52) * 8
            if not step:
                break
            off += step
    return data, metadata


def main(exe, loader=None):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td); source = root / 'original'; out = root / 'prepared'
        orig = fixture(source)
        result = subprocess.run([exe, source, out], stdout=subprocess.PIPE, text=True, check=True)
        assert 'prepared 5 plain slots; retained 2 auth slots' in result.stdout
        assert '3 fewer COW pages, 2 remaining' in result.stdout
        name = NAME+'.01.dylddata'
        assert (source/name).read_bytes() == orig and not os.path.samefile(source/name, out/name)
        assert os.path.samefile(source/NAME, out/NAME)
        prepared = (out/name).read_bytes()
        assert struct.unpack_from('<3H', prepared, 0x401+24) == (8, 65535, 65535)
        assert apply_like_loader(orig) == apply_like_loader(prepared)
        if loader:
            subprocess.run([loader, 'raw-fixture', source/name], check=True)
            subprocess.run([loader, 'prepared-fixture', out/name], check=True)
        assert subprocess.run([exe, source, out]).returncode != 0
        assert (out/name).read_bytes() == prepared
        # A chain crossing the end of the page cannot publish a partial set.
        bad = bytearray(orig); struct.pack_into('<H', bad, 0x401+24, PAGE-4)
        (source/name).write_bytes(bad)
        assert subprocess.run([exe, source, root/'bad']).returncode != 0
        assert set(root.iterdir()) == {source, out}
    print('prepare-dsc: byte equivalence, PAC metadata, COW, source isolation and atomic publication passed')


if __name__ == '__main__':
    main(*sys.argv[1:])
