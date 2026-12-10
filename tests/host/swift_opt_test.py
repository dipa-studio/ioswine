"""Linux host oracle: python3 tests/host/swift_opt_test.py DSC LIBSWIFTOPT.so APP [APP ...]."""
import ctypes as C
import os
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import dsc_tool


class Result(C.Structure):
    _fields_ = [('kind', C.c_uint64), ('descriptor', C.c_uint64)]

    def __eq__(self, other):
        return (self.kind, self.descriptor) == other


def map_cache(path):
    dsc_tool.MAIN_CACHE = path
    cache = dsc_tool.DSCCache()
    libc = C.CDLL(None, use_errno=True)
    libc.mmap.argtypes = [C.c_void_p, C.c_size_t, C.c_int, C.c_int, C.c_int, C.c_long]
    libc.mmap.restype = C.c_void_p
    size = 0x142544000
    # Own one private reservation. MAP_FIXED only replaces pages inside it.
    base = libc.mmap(None, size, 0, 0x22, -1, 0)
    assert base not in (None, C.c_void_p(-1).value)
    for va, length, filename, offset, *_ in cache.mappings:
        dest = base + va - 0x180000000
        assert base <= dest <= base + size - length
        with open(filename, 'rb') as f:
            assert libc.mmap(dest, length, 1, 0x12, f.fileno(), offset) == dest
    return base, cache.images['/usr/lib/swift/libswiftCore.dylib']


def macho_layout(data):
    assert data[:4] == b'\xcf\xfa\xed\xfe'
    segments, sections = [], []
    cmd = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        kind, length = struct.unpack_from('<II', data, cmd)
        if kind == 0x19:
            va, _, off, backed = struct.unpack_from('<QQQQ', data, cmd + 24)
            segments.append((va, off, backed))
            for i in range(struct.unpack_from('<I', data, cmd + 64)[0]):
                s = cmd + 72 + i * 80
                if data[s:s + 16].rstrip(b'\0') == b'__swift5_proto':
                    sections.append(struct.unpack_from('<QQI', data, s + 32))
        cmd += length
    return segments, sections


def direct_records(sections, read):
    for va, length, _ in sections:
        refs = read(va, length)
        for i in range(0, length, 4):
            desc = va + i + struct.unpack_from('<i', refs, i)[0]
            proto_rel, type_rel, _, flags = struct.unpack('<iiiI', read(desc, 16))
            if not (proto_rel & 1 or flags & 0x38):  # direct native type and local protocol
                yield desc + proto_rel, desc + 4 + type_rel, desc


def check_app_sections(lib, path):
    data = Path(path).read_bytes()
    segments, sections = macho_layout(data)

    def file_offset(va):
        return next(off + va - start for start, off, n in segments if start <= va < start + n)

    def read(va, n):
        off = file_offset(va)
        return data[off:off + n]

    checked = 0
    for p, t, _ in direct_records(sections, read):
        assert lib.swift_opt_find(p, 0, t) == (2, 0)
        checked += 1
    return checked


def main():
    cache_path, library, *apps = sys.argv[1:]
    base, swift_core = map_cache(cache_path)
    lib = C.CDLL(os.path.abspath(library))
    u64 = C.c_uint64
    lib.swift_opt_init.argtypes = [C.c_void_p]
    lib.swift_opt_add_image.argtypes = [u64]
    lib.swift_opt_find.argtypes = [u64, u64, u64]
    lib.swift_opt_find_foreign.argtypes = [u64, C.c_void_p, C.c_size_t]
    lib.swift_opt_find.restype = lib.swift_opt_find_foreign.restype = Result
    assert lib.swift_opt_version() == 0 and lib.swift_opt_init(C.create_string_buffer(1024)) == 0
    assert lib.swift_opt_find(base, base, base) == (2, 0)
    assert lib.swift_opt_init(base) and lib.swift_opt_version() == 1
    # Independent section oracle with exactly one live owner. Resolve the
    # signed relative references from the Mach-O, without reading hash rows.
    slide = base - 0x180000000
    lib.swift_opt_add_image(swift_core + slide)
    def read_cache(va, n):
        return C.string_at(va + slide, n)
    cmds_size = struct.unpack('<I', read_cache(swift_core + 20, 4))[0]
    _, sections = macho_layout(read_cache(swift_core, 32 + cmds_size))
    core_keys = {}
    for protocol, typ, desc in direct_records(sections, read_cache):
        core_keys.setdefault((protocol, typ), set()).add(desc + slide)
    assert core_keys
    for (protocol, typ), descriptors in core_keys.items():
        actual = lib.swift_opt_find(protocol + slide, 0, typ + slide)
        assert actual.kind == 0 and actual.descriptor in descriptors
    print(f'libswiftCore: {len(core_keys)} direct keys verified against __swift5_proto')
    # Walk the packed *rows* in storage order. Do not use Jenkins, check
    # bytes, hash slots or target offsets to generate the expected result.
    offsets = [0x77668068, 0x78c2ca80, 0x78c51e70]
    ends = [0x14649d0, 0x225f0, 0xcaea0]
    ro = base + 0x7a261658 + 8

    def load(owner):
        entry = ro + 24 * owner
        lib.swift_opt_add_image(entry + C.c_int64.from_address(entry).value)

    def check(kind, k, p, expected):
        if kind == 2:
            name = C.string_at(base + (k & 0xffffffffffff), k >> 48)
            actual = lib.swift_opt_find_foreign(base + p, name, len(name))
        else:
            actual = lib.swift_opt_find(base + p, base + k if kind else 0, 0 if kind else base + k)
        assert actual == expected, (kind, hex(k), hex(p), actual.kind, actual.descriptor, expected)

    for kind, (offset, end) in enumerate(zip(offsets, ends)):
        cap, count, _, _, _, tab = struct.unpack('<6I', C.string_at(base + offset, 24))
        first = 1056 + tab + 5 * cap
        rows = C.string_at(base + offset + first, end - first)
        # Two passes. First test an unloaded duplicate, loading the later
        # owner then the earlier one (as with dlopen); then load every owner.
        if kind == 0:
            prev = None
            for k, p, v in struct.iter_unpack('<3Q', rows):
                if (prev and prev[2] & 1 and prev[2] >> 48 != v >> 48
                        and lib.swift_opt_find(base + p, 0, base + k) == (2, 0)):
                    assert prev[:2] == (k, p)
                    check(kind, k, p, (2, 0))
                    for value in (v, prev[2]):
                        load(value >> 48)
                        check(kind, k, p, (0, base + ((value & 0xffffffffffff) >> 1)))
                    break
                prev = k, p, v
            else:
                raise AssertionError('expected a duplicate with distinct owners')
            for owner in range(3904):
                load(owner)
        keys = duplicates = embedded_nul = 0
        skip = False
        for k, p, v in struct.iter_unpack('<3Q', rows):
            if not skip:
                desc = base + ((v & 0xffffffffffff) >> 1)
                check(kind, k, p, (0, desc))
                keys += 1
                if kind == 2 and b'\0' in C.string_at(base + (k & 0xffffffffffff), k >> 48):
                    embedded_nul += 1
            else:
                duplicates += 1
            skip = bool(v & 1)
        assert not skip and keys == count
        if kind == 2:
            assert embedded_nul and lib.swift_opt_find_foreign(base + p, b'x', 1) == (2, 0)
        print(f'{("type", "ObjC", "foreign")[kind]}: {keys} keys, {duplicates} additional rows')
    assert lib.swift_opt_find(base + 1, base + 2, base + 3) == (2, 0)
    for app in apps:
        n = check_app_sections(lib, app)
        assert n, f'no direct local test records in {app}'
        print(f'{Path(app).name}: {n} external direct conformance records retain fallback')


if __name__ == '__main__':
    main()
