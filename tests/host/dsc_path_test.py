"""Run from repo root: python3 -B tests/host/dsc_path_test.py DSC built-dsc_path.so"""
import ctypes
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import dsc_tool


def main(path, library):
    lookup = ctypes.CDLL(str(Path(library).resolve())).dsc_path_index
    lookup.argtypes = [ctypes.c_char_p, ctypes.c_uint32, ctypes.c_char_p]
    lookup.restype = ctypes.c_uint32
    missing = 0xffffffff
    # One edge "a" with index zero. Truncating any byte before its terminal,
    # an overflowing terminal, or an empty edge must never resolve to image 0.
    sample = b"\0\1a\0\5\1\0\0"
    assert lookup(sample, len(sample), b"a") == 0
    for size in range(len(sample)):
        assert lookup(sample, size, b"a") == missing
    for malformed in (b"\0\1\0\0", b"\0\1a\0\x7f", b"\0\1a\0\5\5\xff\xff\xff\xff\x10\0"):
        assert lookup(malformed, len(malformed), b"a") == missing

    dsc_tool.MAIN_CACHE = path
    cache = dsc_tool.DSCCache()
    with open(path, "rb") as f:
        f.seek(0x58)
        assert f.read(16) == bytes.fromhex("f216d3f470643359884041c1d1a2a72e"), "expected 23G90 cache"
        f.seek(0x108)
        trie = cache.read_bytes(*struct.unpack("<QQ", f.read(16)))

    def index(name):
        return lookup(trie, len(trie), name.encode())

    # The ordered image table is independent of the dylibs trie.
    images = list(cache.images)
    for i, name in enumerate(images):
        assert index(name) == i, name
    canonical = "/System/Library/Frameworks/Network.framework/Network"
    alias = "/usr/lib/libnetwork.dylib"
    assert alias not in images
    assert images[index(alias)] == images[index("/usr/lib/swift/libswiftNetwork.dylib")] == canonical
    assert images[index("/usr/lib/libc.dylib")] == "/usr/lib/libSystem.B.dylib"
    for name in ("libnetwork.dylib", alias[:-1], alias + "x", alias.upper(), "/usr/lib/swift/libswiftSecurity.dylib"):
        assert index(name) == missing, name

    # These are Mach-O definitions in the selected image's own export trie,
    # not RTLD_DEFAULT results. The addresses also guard against choosing a stub.
    mh = cache.images[images[index(alias)]]
    for symbol, address in (("_nw_protocol_options_access_handle", 0x181b26380),
                            ("_nw_protocol_metadata_access_handle", 0x181d6cb58),
                            ("_nw_protocol_options_copy", 0x181dde744)):
        assert cache.lookup_symbol(mh, symbol) == address, symbol
    assert cache.lookup_symbol(mh, "_nw_protocol_ioswine_missing") is None
    print(f"23G90: {len(images)} canonical paths; libnetwork -> image {index(alias)} {mh:#x}; three direct exports and exact misses OK")


if __name__ == "__main__":
    main(*sys.argv[1:])
