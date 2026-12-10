"""Match the signed value, discriminator and destination of the six arm64e stores."""
import os
import re
import struct
import sys
from pathlib import Path

ir = Path(sys.argv[1]).read_text()
slots = range(0x1ec954000, 0x1ec954030, 8)
for address in slots:
    # The value handed to PAC must be the symbol address itself. The original
    # PACIZA(&stub) + inline PACIA(signed_stub, slot) fails this check.
    sign = re.search(r'(%[\w.]+) = .*@llvm\.ptrauth\.sign\(i64 ptrtoint '
                     rf'\(ptr @dummy_tpro_stub to i64\), i32 0, i64 {address}\)', ir)
    assert sign, f'missing single IA signature for slot {address:#x}'
    pointer = re.search(rf'(%[\w.]+) = inttoptr i64 {sign[1]} to ptr', ir)
    assert pointer and re.search(rf'store ptr {pointer[1]}, ptr inttoptr \(i64 {address} to ptr\)', ir), \
        f'signature stored in the wrong slot: {address:#x}'
print('TPRO: six IA signatures from the raw symbol, each stored at its own discriminator address')

# Opt in to checking the operator's pinned cache. The portable regression
# above and the synthetic slide chains need no Apple artifacts.
if os.environ.get('IOSWINE_DSC'):
    sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tools'))
    import dsc_tool

    dsc_tool.MAIN_CACHE = os.environ['IOSWINE_DSC']
    cache = dsc_tool.DSCCache()
    table, size = struct.unpack('<QQ', cache.read_bytes(0x180000000 + 0x208, 16))
    records = cache.read_bytes(table, size)
    assert struct.unpack_from('<II', records) == (1, len(slots))
    found = set()
    for slot, variants, image, flags, index, words in struct.iter_unpack('<QQQIHH', records[8:]):
        assert slot in slots and cache.read_uint64(slot) == 0
        assert flags >> 12 == 3  # pacAuth=1, pacAddress=1, pacKey=IA, pacDiversity=0
        found.add(slot)
    assert found == set(slots)
    path, _ = cache.va_to_file_off(slots[0])
    with open(path, 'rb') as f:
        f.seek(0x138)
        offset, count = struct.unpack('<II', f.read(8))
        f.seek(offset)
        maps = struct.iter_unpack('<6QII', f.read(count * 56))
        mapping = next(m for m in maps if m[0] <= slots[0] < m[0] + m[1])
        f.seek(mapping[3])
        version, page_size, pages, _, _ = struct.unpack('<4IQ', f.read(24))
        page = (slots[0] - mapping[0]) // page_size
        assert version == 5 and page < pages and slots[-1] < mapping[0] + (page + 1) * page_size
        f.seek(2 * page, os.SEEK_CUR)
        assert f.read(2) == b'\xff\xff'  # no slide-v5 fixups on the TPRO page
    print('23G90: six functionVariantInfo records match the stores; no slide-v5 entry on their page')
