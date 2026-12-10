#!/usr/bin/env python3
"""Inventory the pinned cache and staged app contracts. JSON on stdout; no builds or execution."""
import argparse
from collections import Counter
import csv
import hashlib
import json
from pathlib import Path
import plistlib
import re
import struct
import subprocess
import sys
import uuid

sys.dont_write_bytecode = True
import importcheck as macho
import metallib_scan

ROOT = Path(__file__).resolve().parents[1]
FRAMEWORKS = ('UIKitCore', 'Foundation', 'CFNetwork', 'Security', 'CoreServices', 'WebKit',
              'AVFoundation', 'QuartzCore', 'UniformTypeIdentifiers', 'Network', 'libdispatch.dylib',
              'AVFAudio', 'AVFCapture', 'AVFCore', 'AVRouting', 'VideoToolbox', 'ExtensionFoundation',
              'libsystem_notify.dylib', 'SystemConfiguration')
CACHE_UUID = 'f216d3f4-7064-3359-8840-41c1d1a2a72e'
LSK = '/usr/lib/system/libsystem_kernel.dylib'
APPLE_ID = re.compile(rb'(?:^|(?<=\0))(com\.apple\.[A-Za-z0-9._-]+)\0')
WATCH = {'_kevent', '_kevent64', '_kevent_qos', '_dlerror', '_dyld_program_sdk_at_least'}


def rows(path):
    with path.open() as f:
        return list(csv.DictReader(f, delimiter='\t'))


def source_inventory(stubs):
    exports = {r['name']: r['kind'] for r in rows(ROOT / 'gen/data/libsystem_kernel.exports.tsv')}
    asm = stubs.read_bytes()
    names = {s.strip('"') for s in re.findall(r'^\.globl (\S+)$', asm.decode(), re.M)}
    if not names or names - exports.keys():
        raise ValueError('stubs file is empty or incompatible with export manifest')
    src = ROOT / 'libsystem_kernel/src'
    dyld = (ROOT / 'loader/dyld_apis.c').read_text()
    handled = set(re.findall(r'is\(n, "([^"]+)"\)', dyld))
    numbered = set(re.findall(r'slot == (\d+)', dyld))
    slots = rows(ROOT / 'gen/data/dyld_apis_23G90.tsv')
    unmatched = {r['index']: r['demangled_symbol'] for r in slots if r['index'] not in numbered
                 and r['demangled_symbol'].split('(')[0].removeprefix('dyld4::APIs::') not in handled}
    hooks = {}
    calls = {}
    for path in sorted(src.glob('*.c')):
        for n, line in enumerate(path.read_text().splitlines(), 1):
            if re.search(r'(?:method_setImplementation|class_replaceMethod|class_addMethod)\s*\(', line):
                hooks.setdefault(path.name, []).append(n)
            match = re.search(r'\b(?:svchost_register|service_register|\w+_bootstrap_register)\(([^,\n]+),', line)
            if match and not match[1].startswith('const '):
                calls.setdefault(path.name, []).append([n, match[1]])
    code_names = {n for n in names if exports[n] == 'code'}
    return code_names, {'exports_by_kind': Counter(exports.values()), 'stub_sha256': hashlib.sha256(asm).hexdigest(),
                   'stubs_by_kind': Counter(exports[n] for n in names), 'slots_total': len(slots),
                   'slots_without_literal_dispatch': unmatched, 'hook_source_lines': hooks,
                   'service_registration_expressions': calls}


def commands(img):
    header = img._data(img._base, 32)
    if struct.unpack_from('<I', header, 4)[0] != 0x0100000C:
        raise ValueError('non-arm64 image')
    count, size = struct.unpack_from('<II', header, 16)
    data = img._data(img._base + 32, size)
    off = 0
    for _ in range(count):
        cmd, length = struct.unpack_from('<II', data, off)
        if length < 8 or off + length > len(data):
            raise ValueError('invalid load command')
        yield cmd, data[off:off + length]
        off += length


def sections(cmds):
    for cmd, data in cmds:
        if cmd == macho.LC_SEGMENT_64:
            for i in range(struct.unpack_from('<I', data, 64)[0]):
                pos = 72 + 80 * i
                name = data[pos:pos + 16].rstrip(b'\0')
                va, size, offset = struct.unpack_from('<QQI', data, pos + 32)
                yield name, va, size, offset


def providers(img, imports, resolver, names):
    hits = []
    for sym, ordinal, weak in sorted(set(imports)):
        if sym not in names:
            continue
        provider = None
        if 0 < ordinal <= len(img.dylibs):
            dep = img.dylibs[ordinal - 1][1]
            target = resolver.cache.image(dep)
            if target:
                provider = resolver.lookup(target, sym)
        hits.append({'name': sym, 'weak': weak, 'provider': provider})
    return hits


def cache_evidence(cache, name, names, resolver):
    suffix = '/' + name if name.endswith('.dylib') else f'/{name}.framework/{name}'
    paths = [p for p in cache.images if p.endswith(suffix)]
    if len(paths) != 1:
        raise ValueError(f'expected one cache image for {name}: {paths}')
    img = cache.image(paths[0])
    cmds = list(commands(img))
    syms = next(d for c, d in cmds if c == 2)
    dyn = next(d for c, d in cmds if c == 11)
    symoff, _, stroff, strsize = struct.unpack_from('<4I', syms, 8)
    first, count = struct.unpack_from('<II', dyn, 24)
    undef = img.linkedit_read(symoff + 16 * first, 16 * count)
    imports = []
    for index, _, _, desc, _ in struct.iter_unpack('<IBBHQ', undef):
        if index >= strsize:
            raise ValueError('nlist string outside string table')
        raw = img.linkedit_read(stroff + index, min(256, strsize - index))
        if b'\0' in raw:
            imports.append((raw.split(b'\0', 1)[0].decode('utf8', 'replace'), desc >> 8, bool(desc & 0x40)))
    literals = {}
    for sect, addr, size, _ in sections(cmds):
        if sect == b'__cstring':
            for match in APPLE_ID.finditer(cache.read(addr, size)):
                literals[match[1].decode()] = hex(addr + match.start(1))
    return {'path': img.path, 'undefined_entries': count, 'compared_names': len(imports),
            'reexports': [p for kind, p, _ in img.dylibs if kind == 'reexport'],
            'selected_imports': providers(img, imports, resolver, names), 'apple_id_literals': literals}


def entitlement_keys(data):
    magic, length, count = struct.unpack_from('>3I', data)
    if magic != 0xfade0cc0 or length > len(data) or 12 + count * 8 > length:
        raise ValueError('bad signature superblob')
    result = {}
    for slot, pos in struct.iter_unpack('>II', data[12:12 + 8 * count]):
        if slot not in (5, 7):
            continue
        magic, size = struct.unpack_from('>II', data, pos)
        if size < 8 or pos + size > length:
            raise ValueError('invalid entitlement slot')
        if slot == 5 and magic == 0xfade7171:
            result['xml_keys'] = sorted(plistlib.loads(data[pos + 8:pos + size]))
        elif slot == 7:
            result['der_present'] = magic == 0xfade7172
    return result


def app_image(path, names, resolver):
    img = macho.load_macho_file(str(path))
    cmds = list(commands(img))
    imports = macho.parse_chained_imports(img) + macho.parse_bind_opcodes(img)
    selected = providers(img, [(i['name'], i['ordinal'], i['weak']) for i in imports], resolver, names)
    result = {'selected_imports': selected, 'entitlements': None, 'code_scan': 'clear',
              'tpidrro_sites': 0, 'svc80_sites': 0}
    for cmd, data in cmds:
        if cmd == 0x1b:
            result['uuid'] = str(uuid.UUID(bytes=data[8:24]))
        if cmd == 0x32:
            platform, minimum, sdk = struct.unpack_from('<3I', data, 8)
            result['build_version'] = {'platform': platform, 'minos': hex(minimum), 'sdk': hex(sdk)}
        elif cmd == 0x25:
            minimum, sdk = struct.unpack_from('<2I', data, 8)
            result['legacy_iphoneos_version'] = {'minos': hex(minimum), 'sdk': hex(sdk)}
        if cmd == 0x1d:
            result['entitlements'] = entitlement_keys(img.linkedit_read(*struct.unpack_from('<II', data, 8)))
        if cmd in (0x21, 0x2c) and struct.unpack_from('<I', data, 16)[0]:
            result.update(code_scan='encrypted-skipped', tpidrro_sites=None, svc80_sites=None)
    if result['code_scan'] == 'clear':
        for sect, _, size, offset in sections(cmds):
            if sect != b'__text':
                continue
            text = img.linkedit_read(offset, size)
            for key, pattern in [('tpidrro_sites', rb'[\x60-\x7f]\xd0\x3b\xd5'),
                                 ('svc80_sites', b'\x01\x10\x00\xd4')]:
                result[key] += sum(m.start() % 4 == 0 for m in re.finditer(pattern, text))
    return result


def app_evidence(app, names, resolver):
    binaries = set(app.rglob('*.dylib'))
    declarations, errors, identity = {}, {}, {}
    for path in sorted(app.rglob('Info.plist')):
        if path.parent.suffix not in ('.app', '.framework', '.appex', '.xpc', '.bundle'):
            continue
        rel = str(path.relative_to(app))
        try:
            info = plistlib.loads(path.read_bytes())
            if path.parent == app:
                identity = {k: info.get(k) for k in ('CFBundleIdentifier', 'CFBundleVersion', 'CFBundleShortVersionString')}
            exe = info.get('CFBundleExecutable')
            if exe and Path(exe).name == exe:
                binaries.add(path.parent / exe)
            keys = ('UTExportedTypeDeclarations', 'UTImportedTypeDeclarations', 'CFBundleDocumentTypes', 'MachServices')
            declarations[rel] = {k: len(info[k]) for k in keys if k in info}
        except (ValueError, TypeError, OSError, plistlib.InvalidFileException) as exc:
            errors[rel] = str(exc)
    images = {}
    for path in sorted(binaries):
        rel = str(path.relative_to(app))
        try:
            images[rel] = app_image(path, names, resolver)
        except (ValueError, IndexError, struct.error, OSError, plistlib.InvalidFileException) as exc:
            errors[rel] = str(exc)
    shaders = {}
    for path in sorted(app.rglob('*.metallib')):
        rel = str(path.relative_to(app))
        try:
            parsed = metallib_scan.parse_metallib(path)
            shaders[rel] = {'platform': parsed['header']['platform_name'], 'functions': len(parsed['functions']),
                            'hash_mismatches': sum(f['hash_match'] is False for f in parsed['functions'])}
        except (metallib_scan.ParseError, ValueError, IndexError, struct.error, OSError) as exc:
            shaders[rel] = {'parse_error': str(exc)}
    return {'identity': identity, 'images': images, 'plist_declarations': declarations, 'errors': errors,
            'metallibs': shaders}


def display_scalar_returns(cache_file):
    """Only literal CADisplayLink getters with recognizable scalar C return types."""
    output = subprocess.check_output(['ipsw', 'class-dump', str(cache_file), 'QuartzCore', '--class',
                                      '^CADisplayLink$', '-V', '--no-color'], text=True, timeout=60)
    declared = dict((sel, t) for t, sel in re.findall(r'^- \(([^)]+)\)(\w+);', output, re.M))
    if 'minimumFrameDuration' not in declared:
        raise ValueError('targeted CADisplayLink class dump incomplete')
    src = (ROOT / 'libsystem_kernel/src/cadisplay.c').read_text()
    definitions = dict((fn, t) for t, fn in re.findall(r'^static (long|int|double|float) (cdl_\w+)\(', src, re.M))
    out = {}
    for sel, fn in re.findall(r'cdl_install_one\(cls, "(\w+)",\s*\(void \*\)(\w+)', src):
        if fn in definitions and sel in declared:
            apple, shim = declared[sel], definitions[fn]
            out[sel] = {'cache_type': apple, 'shim_type': shim, 'function': fn,
                        'fp_bank_differs': (apple in ('double', 'float')) != (shim in ('double', 'float'))}
    return out


def ranked_imports(frameworks, apps, names):
    counts = {}
    def collect(owner, images, kind):
        symbols = {r['name'] for img in images for r in img['selected_imports']
                   if r['provider'] == LSK and r['name'] in names}
        for sym in symbols:
            counts.setdefault(sym, {'code_stub': sym, 'apps': [], 'cache_images': []})[kind].append(owner)
    for name, image in frameworks.items():
        collect(name, [image], 'cache_images')
    for name, app in apps.items():
        collect(name, app['images'].values(), 'apps')
    return sorted(counts.values(), key=lambda r: (-len(r['apps']), -len(r['cache_images']), r['code_stub']))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--stubs', type=Path, default=ROOT / 'build/lsk/gen/stubs.S')
    parser.add_argument('--cache-dir', default=macho.DEFAULT_CACHE_DIR)
    parser.add_argument('--apps', type=Path, default=ROOT / 'vendor-local/apps')
    parser.add_argument('--objc', action='store_true', help='compare selected scalar getters with ipsw class-dump')
    args = parser.parse_args()
    if not args.stubs.is_file():
        parser.error('pass --stubs for an existing gen/stubs.S from the matching LSK build')
    names, source = source_inventory(args.stubs)
    cache = macho.Cache(args.cache_dir)
    main_cache = next(iter(cache.mm.values()))
    cache_id = str(uuid.UUID(bytes=main_cache[0x58:0x68]))
    if cache_id != CACHE_UUID:
        raise ValueError(f'unexpected cache UUID: {cache_id}')
    resolver = macho.Resolver(cache, [], cache.image(LSK), '')
    apps = sorted(args.apps.glob('*/x/Payload/*.app'))
    if not apps:
        raise ValueError(f'no staged */x/Payload/*.app under {args.apps}')
    frameworks = {n: cache_evidence(cache, n, names | WATCH, resolver) for n in FRAMEWORKS}
    corpus = {str(p.relative_to(args.apps)): app_evidence(p, names | WATCH, resolver) for p in apps}
    result = {'schema': 1, 'source': source, 'cache_uuid': cache_id, 'cache_images': len(cache.images),
              'frameworks': frameworks, 'apps': corpus, 'watch_names': sorted(WATCH),
              'ranked_code_stub_imports': ranked_imports(frameworks, corpus, names)}
    if args.objc:
        result['display_scalar_returns'] = display_scalar_returns(Path(args.cache_dir) / 'dyld_shared_cache_arm64e')
    print(json.dumps(result, indent=2, sort_keys=True))


if __name__ == '__main__':
    main()
