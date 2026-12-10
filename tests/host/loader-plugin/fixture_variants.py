"""Derive parser controls from the linked arm64 fixture (no Apple binaries)."""
import struct
import sys
from pathlib import Path

path = Path(sys.argv[1])
data = path.read_bytes()


def write(suffix, contents):
    Path(f'{path}.{suffix}').write_bytes(contents)


def replace(suffix, off, fmt, value):
    copy = bytearray(data)
    struct.pack_into(fmt, copy, off, value)
    write(suffix, copy)


write('truncated', data[:31])
replace('badcpu', 4, '<I', 7)
replace('badtype', 12, '<I', 2)
replace('badcmd', 36, '<I', 0)
replace('badseg', 32 + 32, '<Q', 2**64-1)
off = 32
segments = []
while off < 32 + struct.unpack_from('<I', data, 20)[0]:
    cmd, size = struct.unpack_from('<II', data, off)
    if cmd == 0x19:
        segments.append(struct.unpack_from('<Q', data, off + 40)[0])  # fileoff
    if cmd == 0x80000034:
        blob, = struct.unpack_from('<I', data, off + 8)
        replace('badchain', blob + 4, '<I', 0xffffffff)
    off += size
assert b'__objc_empty_cache\0' in data and b'/usr/lib/libobjc.A.dylib\0' in data
write('badbind', data.replace(b'__objc_empty_cache\0', b'__objc_empty_cachX\0'))
write('missingdep', data.replace(b'/usr/lib/libobjc.A.dylib\0', b'/usr/lib/libobjc.X.dylib\0'))

# NDK ld64.lld cannot emit arm64e authenticated relocation chains. Keep the
# linked class/selector/protocol layout; re-encode its pointer words for a
# host parser control. This is not a guest-executable authenticated fixture.
arm64e = bytearray(data)
struct.pack_into('<I', arm64e, 8, 0x80000002)
starts = blob + struct.unpack_from('<I', data, blob + 4)[0]
for i, fileoff in enumerate(segments):
    rel, = struct.unpack_from('<I', data, starts + 4 + i * 4)
    if not rel:
        continue
    seg = starts + rel
    page_size, fmt = struct.unpack_from('<HH', data, seg + 4)
    assert fmt == 2
    struct.pack_into('<H', arm64e, seg + 6, 12)  # ARM64E_USERLAND24
    pages, = struct.unpack_from('<H', data, seg + 20)
    for page in range(pages):
        start, = struct.unpack_from('<H', data, seg + 22 + 2 * page)
        if start == 0xffff:
            continue
        loc = fileoff + page * page_size + start
        while True:
            raw, = struct.unpack_from('<Q', data, loc)
            advance = ((raw >> 51) & 0xfff) * 4
            assert advance % 8 == 0
            payload = raw & ((1 << 51) - 1)
            assert payload < 2**32  # fixture has neither top bytes nor addends
            word = (1 << 63) | ((raw >> 63) << 62) | ((advance // 8) << 51) | payload
            struct.pack_into('<Q', arm64e, loc, word)
            if not advance:
                break
            loc += advance
write('arm64e-parser', arm64e)
