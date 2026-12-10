"""Check pasteboard client/provider NSXPC argument and reply types in the supplied 23G90 cache."""
import argparse
import struct
import sys
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tools"))
from importcheck import Cache


# Selectors and extended encodings must occupy the same protocol method slot.
CLIENT = {
    "localGeneralPasteboardCompletionBlock:": 'v24@0:8@?<v@?@"PBItemCollection"@"NSError">16',
    "helloCompletionBlock:": 'v24@0:8@?<v@?>16',
    "pasteboardWithName:createIfNeeded:completionBlock:":
        'v36@0:8@"NSString"16B24@?<v@?@"PBItemCollection"@"NSError">28',
    "savePasteboard:dataProviderEndpoint:completionBlock:":
        'v40@0:8@"PBItemCollection"16@"NSXPCListenerEndpoint"24@?<v@?@"PBSaveResponse"@"NSError">32',
    "requestItemFromPasteboardWithName:UUID:authenticationMessage:itemIndex:typeIdentifier:dataOwner:loadContext:completionBlock:":
        'v80@0:8@"NSString"16@"NSUUID"24@"BKSHIDEventAuthenticationMessage"32Q40@"NSString"48q56'
        '@"PBLoadRequestContext"64@?<v@?@"NSData"@"PBSecurityScopedURLWrapper"@"PBResponseMetadata"@"NSError">72',
    "deletePersistentPasteboardWithName:completionBlock:": 'v32@0:8@"NSString"16@?<v@?Q@"NSError">24',
}
PROVIDER = {
    "helloCompletionBlock:": 'v24@0:8@?<v@?>16',
    "callCleanupBlockWithUUID:": 'v24@0:8@"NSUUID"16',
    "loadRepresentationForItemAtIndex:type:completionBlock:":
        'v40@0:8Q16@"NSString"24@?<v@?@"NSData"@"PBSecurityScopedURLWrapper"@"NSError"@"NSUUID">32',
}


def pointer(cache, address):
    # Pinned slide-info v5 shared-cache pointer, runtime offset in the low 34 bits.
    raw, = struct.unpack("<Q", cache.read(address, 8))
    if not raw:
        raise ValueError(f"missing protocol metadata at {address:#x}")
    return 0x180000000 + (raw & ((1 << 34) - 1))


def text(cache, address):
    data, terminator, _ = cache.read(address, 512).partition(b"\0")
    if not terminator:
        raise ValueError(f"unterminated metadata at {address:#x}")
    return data.decode("ascii")


def check_protocol(cache, address, protocol, expected):
    if text(cache, pointer(cache, address + 8)) != protocol:
        raise ValueError(f"wrong protocol at {address:#x}")
    methods = pointer(cache, address + 24)  # required instance methods
    extended_types = pointer(cache, address + 72)
    flags, count = struct.unpack("<II", cache.read(methods, 8))
    if flags != 0xc000000f or not 0 < count <= 32:
        raise ValueError(f"unexpected relative method list for {protocol}")
    matched = set()
    for i in range(count):
        offset, = struct.unpack("<i", cache.read(methods + 8 + 12 * i, 4))
        selector = text(cache, 0x1fa27fe60 + offset)  # cache's relativeMethodSelectorBase
        if selector in expected:
            signature = text(cache, pointer(cache, extended_types + 8 * i))
            if signature != expected[selector] or selector in matched:
                raise ValueError(f"{protocol}: unexpected signature/duplicate for {selector}")
            matched.add(selector)
    if matched != expected.keys():
        raise ValueError(f"{protocol}: missing {sorted(expected.keys() - matched)}")
    print(f"{protocol}: {len(matched)} selector/argument/reply signatures verified")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cache_dir", type=Path)
    directory = parser.parse_args().cache_dir
    with (directory / "dyld_shared_cache_arm64e").open("rb") as f:
        f.seek(0x58)
        if uuid.UUID(bytes=f.read(16)) != uuid.UUID("f216d3f4-7064-3359-8840-41c1d1a2a72e"):
            parser.error("cache UUID differs from pinned 23G90; these offsets do not apply")
    cache = Cache(directory)
    check_protocol(cache, 0x27ffb9b98, "PBClientToServerProtocol", CLIENT)
    check_protocol(cache, 0x27ffb9cb8, "PBDataProviderProtocol", PROVIDER)


if __name__ == "__main__":
    main()
