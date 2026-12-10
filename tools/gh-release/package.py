"""Build a reproducible GitHub release from a tested candidate, without a device."""

import argparse
import hashlib
import io
import os
from pathlib import Path
import plistlib
import re
import stat
import struct
import sys
import tempfile
import zipfile

from lib.host import CACHE_UUID, DEVICE_SUMS, DOCS, GENERATOR, SCRIPTS, TLS, manifest, payload_modes, regular, sha, verified_payload


HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
TESTED = '677902459512347d829bf443a3eedd37bb729ffb9806015c9c91f093017fa0d7'
LSK_ID = b'/usr/lib/system/libsystem_kernel.dylib'
EXT = 'System/Library/Extensions/'
METAL = EXT + 'IOSwineMetal.bundle/IOSwineMetal'
GLES = EXT + 'IOSwineGLEngine.bundle/IOSwineGLEngine'
# Only these in-tree implementations may be Mach-O. Dependencies in LC_LOAD_DYLIB
# can of course reference iOS. LC_ID_DYLIB identifies the file itself instead.
MACHO = {
    'libsystem_kernel.dylib': (6, LSK_ID, b'IOSWINE_TRUST_LAUNCH'),
    'trustd/daemon.dylib': (6, LSK_ID, b'IOSWINE_TRUST_LAUNCH'),
    'WebKitHelper': (2, None, b'ioswine.webkit.relay.v1'),
    METAL: (8, None, b'IOSwineMetalDevice'),
    GLES: (6, ('/' + GLES).encode(), b'IOSWINE_GLES_HELPER_SOCK'),
    'usr/lib/ioswine/pasted.dylib': (6, b'/usr/lib/ioswine/pasted.dylib', b'IOSWINE_CLIPBOARD_BRIDGE'),
    'usr/lib/ioswine/webkit_bridge.dylib': (6, b'/usr/lib/ioswine/webkit_bridge.dylib', b'ioswine.webkit.relay.v1'),
}
MAGICS = {bytes.fromhex(m) for m in 'feedface cefaedfe feedfacf cffaedfe cafebabe bebafeca cafebabf bfbafeca'.split()}
# Don't publish the private identifiers in the source of the privacy check.
# A two-byte/common prefix cheaply locates candidate windows for an exact match.
PRIVATE = (
    (b'andr', 12, 'd29f67a85d7d63be90f0aaebbd93cd828dd8b246cd5f1988f94c9fa30352f847', 'developer account identifier'),
    (b'damj', 12, '1335f9bfa5ce0a1a398e6437bbc2d357b48e3c7a686e3069aba72e018f62b8af', 'developer account identifier'),
    (b'4d', 8, '8db83cf45b4b5803bbc262e4b9f353b6eb4f4d72eba98d0b30043a0874641996', 'device serial'),
    (b'/home/', 10, 'f0feb570660e8031b464c87b1e918783d87ab550aafd4232c9a665b05fcd06d8', 'developer home path'),
    (b'100.', 7, '0cc0d667be180e2c64f5ff42dab38353ccaf3dab344296802cb878cb88484243', 'private network address'),
    (b'xt', 6, 'ba2958e0f812a7cd26869023c4bdd7594d6550290571f7ec05e2791c3a8a5d3f', 'private hostname'),
)
ENCODINGS = ('ascii', 'utf-16-le', 'utf-16-be')
EMAIL = re.compile(rb'(?<![\w.%+-])[\w%+-]+(?:\.[\w%+-]+)*@(?:[a-z0-9](?:[a-z0-9-]*[a-z0-9])?\.)+[a-z]{2,63}\b', re.I)
# Consecutive printable ASCII characters separated by NULs, in either UTF-16 byte order.
WIDE_WORD = re.compile(rb'[!-~](?:\x00[!-~]){4,}')


def email_addresses(data):
    addresses = set(EMAIL.findall(data))
    if b'@\0' in data or b'\0@' in data:
        for word in WIDE_WORD.finditer(data):
            if b'@' in word.group():
                addresses.update(EMAIL.findall(word.group()[::2]))
    # Retina image filenames in presenter metadata have the same spelling as an address.
    return {address.decode('ascii') for address in addresses
            if not re.search(br'@[23]x\.(?:png|jpe?g|webp)$', address, re.I)}


def private_count(lower, prefix, size, digest):
    hits = 0
    for encoding in ENCODINGS:
        needle = prefix.decode().encode(encoding)
        width = size if encoding == 'ascii' else size * 2
        offset = lower.find(needle)
        while offset >= 0:
            window = lower[offset:offset+width]
            try:
                candidate = window.decode(encoding).encode('ascii')
            except UnicodeError:
                candidate = b''
            hits += sha(candidate) == digest
            offset = lower.find(needle, offset+1)
    return hits


def inspect_bytes(name, data, *, binary=False, warnings=None, emails=None):
    parts = name.lower().split('/')
    if 'vendor-local' in parts or any(p.endswith(('.ipa', '.ipsw', '.app', '.dmg', '.aea', '.keystore',
                                                  '.jks', '.p12', '.pfx', '.pk8', '.key')) for p in parts):
        raise ValueError(f'{name}: forbidden firmware, app or key path')
    if parts[-1].startswith('dyld_shared_cache') or data.startswith(b'dyld_v'):
        raise ValueError(f'{name}: dyld shared cache')
    if data.startswith(b'PK\x03\x04') and name != 'payload/android/ioswine-surface.apk':
        raise ValueError(f'{name}: unexpected embedded ZIP archive')
    lower = data.lower()
    # Actual JKS/JCEKS, private PEM or PKCS#12 PFX v3; mentioning a conventional
    # keystore filename in instructions does not disclose a key.
    if (data[:4] in (bytes.fromhex('feedfeed'), bytes.fromhex('cececece')) or
            re.search(br'(?:\xfe\xed\xfe\xed|\xce\xce\xce\xce)\x00\x00\x00[\x01\x02]', data) or
            re.search(br'-----BEGIN [^-]*PRIVATE KEY-----', data) or
            (data.startswith(b'\x30') and b'\x02\x01\x03\x30' in data[:16] and
             bytes.fromhex('06092a864886f70d0107') in data[:40])):
        raise ValueError(f'{name}: signing-key material')
    for prefix, size, digest, what in PRIVATE:
        count = private_count(lower, prefix, size, digest)
        if not count:
            continue
        if binary and what == 'developer home path' and warnings is not None:
            warnings.append(f'{name}: {count} embedded developer build path(s); original bytes retained')
        else:
            raise ValueError(f'{name}: {what}')
    if data[:4] in MAGICS and (not name.startswith('payload/') or name[8:] not in MACHO):
        raise ValueError(f'{name}: unexpected Mach-O')
    if emails is not None:
        for value in (name.encode('utf-8'), data):
            if b'@' in value:
                for address in email_addresses(value):
                    emails.setdefault(address, set()).add(name)


def inspect_macho(name, data):
    kind, install_name, marker = MACHO[name]
    if len(data) < 32 or data[:4] != bytes.fromhex('cffaedfe'):
        raise ValueError('not a thin little-endian 64-bit Mach-O')
    cpu, _, filetype, count, size = struct.unpack_from('<5I', data, 4)
    end = 32 + size
    if cpu != 0x100000c or kind != filetype or end > len(data) or marker not in data:
        raise ValueError('not the expected ioswine arm64 Mach-O implementation')
    offset, ids = 32, []
    for _ in range(count):
        if offset + 8 > end:
            raise ValueError('truncated Mach-O load command')
        cmd, length = struct.unpack_from('<II', data, offset)
        if length < 8 or offset + length > end:
            raise ValueError('invalid Mach-O load command')
        if cmd == 0x0d:  # LC_ID_DYLIB
            if length < 24:
                raise ValueError('invalid LC_ID_DYLIB command')
            start = struct.unpack_from('<I', data, offset + 8)[0]
            if not 24 <= start < length:
                raise ValueError('invalid LC_ID_DYLIB name offset')
            ids.append(data[offset+start:offset+length].split(b'\0', 1)[0])
        offset += length
    if offset != end or ids != ([install_name] if install_name else []):
        raise ValueError('unexpected Mach-O install name or load-command size')


def inspect_elf(data):
    if len(data) < 64 or data[:6] != b'\x7fELF\x02\x01' or data[18:20] != b'\xb7\x00':
        raise ValueError('not an Android arm64 ELF')


def inspect_apk(data, warnings, emails):
    native = {'lib/arm64-v8a/libioswine-' + s + '.so' for s in ('surface', 'storage', 'document-copy')}
    required = native | {'AndroidManifest.xml', 'classes.dex', 'resources.arsc'}
    seen = set()
    with zipfile.ZipFile(io.BytesIO(data)) as archive:
        for entry in archive.infolist():
            name = entry.filename
            if name in seen or stat.S_ISLNK(entry.external_attr >> 16) or entry.file_size > 64 * 1024**2:
                raise ValueError('invalid APK member: ' + name)
            if name not in required and not re.fullmatch(r'META-INF/(?:MANIFEST\.MF|[\w-]+\.(?:SF|RSA|DSA|EC))', name):
                raise ValueError('unexpected APK member: ' + name)
            seen.add(name)
            content = archive.read(entry)
            inspect_bytes('APK/' + name, content, binary=name in native or name == 'classes.dex', warnings=warnings, emails=emails)
            if name in native:
                inspect_elf(content)
        if not required <= seen:
            raise ValueError('incomplete Surface APK')


def inspect_file(name, data, warnings, emails=None):
    binary = name.startswith('payload/') and (data[:4] in MAGICS or data.startswith(b'\x7fELF') or name.endswith('.apk'))
    inspect_bytes(name, data, binary=binary, warnings=warnings, emails=emails)
    if not name.startswith('payload/'):
        data.decode('utf-8')  # Installer and documentation entries must be plain text.
        if b'\0' in data:
            raise ValueError('unexpected binary document or installer')
        return
    name = name[8:]
    if name in MACHO:
        inspect_macho(name, data)
    elif name.endswith('.apk'):
        inspect_apk(data, warnings, emails)
    elif name.startswith('android/') or name == 'ioswine-loader':
        inspect_elf(data)
    elif name.endswith('.plist'):
        plist = plistlib.loads(data)
        expected = 'org.ioswine.metal' if 'IOSwineMetal.bundle/' in name else 'org.ioswine.gles'
        if plist.get('CFBundleIdentifier') != expected or plist.get('CFBundleExecutable') != Path(name).parent.stem:
            raise ValueError('not the ioswine driver bundle plist')
    elif name == TLS:
        header = b'IOSWTLS1' + CACHE_UUID
        if (len(data) < 32 or not data.startswith(header) or
                len(data) != 32 + 8 * struct.unpack_from('<Q', data, 24)[0]):
            raise ValueError('not the generated 23G90 TLS sites table')
    elif name == 'launch.sh' and not data.startswith(b'#!/system/bin/sh\n'):
        raise ValueError('not an Android shell launcher')


def collect_licenses(source, prefix, files, modes, directories):
    if 'vendor-local' in source.resolve().parts or source.is_symlink() or not source.is_dir():
        raise ValueError(f'not a public license directory: {source}')
    source = source.resolve(strict=True)
    directories.add(prefix + '/')
    for path in sorted(source.rglob('*')):
        rel = path.relative_to(source).as_posix()
        name = prefix + '/' + rel
        if path.is_symlink() or not all(c.isprintable() and c != '\\' for c in name):
            raise ValueError('unsafe license path: ' + repr(name))
        inspect_bytes(name, name.encode())
        if path.is_dir():
            directories.add(name + '/')
        else:
            data = regular(source, rel)
            if name in files and files[name] != data:
                raise ValueError('conflicting copies of license file: ' + name)
            files[name], modes[name] = data, 0o644


def source_asset_record(path):
    if path is None:
        return 'Corresponding source asset: not specified at assembly time'
    if (path.is_symlink() or 'vendor-local' in path.resolve().parts or not path.is_file() or
            not path.stat().st_size or not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._+-]*', path.name)):
        raise ValueError('--source-asset must name a nonempty regular file with a release-safe filename')
    inspect_bytes(path.name, path.name.encode())
    digest = hashlib.sha256()
    with path.open('rb') as asset:
        for chunk in iter(lambda: asset.read(1024 * 1024), b''):
            digest.update(chunk)
    return f'Corresponding source asset (external, SHA-256): {digest.hexdigest()}  {path.name}'


def write_zip(path, files, modes, directories):
    entries = {name: b'' for name in directories}
    entries.update(files)
    for name in files:
        for parent in Path(name).parents:
            if parent != Path('.'):
                entries[str(parent) + '/'] = b''
    # STORE is deterministic across zlib versions and the tested payload is
    # well below GitHub's asset size limit. No host paths, times or uid/gid.
    with zipfile.ZipFile(path, 'w', compression=zipfile.ZIP_STORED) as archive:
        for name, data in sorted(entries.items()):
            directory = name.endswith('/')
            mode = (0o700 if name.startswith('payload/') else 0o755) if directory else modes[name]
            info = zipfile.ZipInfo(name, (1980, 1, 1, 0, 0, 0))
            info.create_system = 3
            info.external_attr = ((stat.S_IFDIR if directory else stat.S_IFREG) | mode) << 16
            if directory:
                info.external_attr |= 0x10
            archive.writestr(info, data)
    with zipfile.ZipFile(path) as archive:
        if archive.testzip() is not None:
            raise ValueError('output ZIP failed its CRC check')


def main():
    parser = argparse.ArgumentParser(prog='tools/make-gh-release.sh', description=__doc__)
    parser.add_argument('--version', required=True, help='version to use in the archive filename')
    parser.add_argument('--payload', type=Path, default=REPO / 'build/swarm/base-payload', help='verified candidate directory')
    parser.add_argument('--digest', default=TESTED, help='expected SHA-256 of payload/SHA256SUMS (default: tested 092.5)')
    parser.add_argument('--output-dir', type=Path, default=REPO / 'build/gh-release')
    parser.add_argument('--docs-root', type=Path, default=REPO, help='checkout containing the release documents and optional licenses/ (default: this repository)')
    parser.add_argument('--licenses-dir', type=Path, help='additional audited binary license directory to copy verbatim under licenses/binary/')
    parser.add_argument('--source-asset', type=Path, help='record the name and SHA-256 of a separate GPL corresponding-source asset in RELEASE.txt')
    parser.add_argument('--final', action='store_true', help='require all release documents (default: draft, warn on missing documents)')
    args = parser.parse_args()
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._+-]{0,63}', args.version):
        parser.error('invalid version')
    inspect_bytes('output filename', args.version.encode('ascii'))
    if not re.fullmatch(r'[a-f0-9]{64}', args.digest):
        parser.error('invalid --digest')
    payload = args.payload.resolve(strict=True)
    docs_root = args.docs_root.resolve(strict=True)
    if not docs_root.is_dir():
        raise ValueError('--docs-root must be a directory')
    if any('vendor-local' in path.parts for path in (args.payload.absolute(), payload, args.docs_root.absolute(), docs_root)):
        raise ValueError('refusing input from vendor-local')
    if sha(regular(payload, 'SHA256SUMS')) != args.digest:
        raise ValueError('payload manifest does not match expected digest ' + args.digest)
    files = {name: regular(HERE, name) for name in SCRIPTS}
    modes = dict(SCRIPTS)
    files[GENERATOR], modes[GENERATOR] = regular(REPO, 'gen/tls_sites.py'), 0o644
    pmodes = payload_modes(files['lib/payload-modes'])
    complete = verified_payload(payload, pmodes)
    warnings = []
    inspect_file('payload/' + TLS, complete.pop(TLS), warnings)
    # Keep both inventories checkable: the archive manifest names only shipped
    # bytes; the exact original phone manifest also authenticates the locally
    # regenerated TLS table and preserves the launcher's content address.
    files[DEVICE_SUMS], modes[DEVICE_SUMS] = complete['SHA256SUMS'], 0o644
    complete['SHA256SUMS'] = b''.join(line for line in files[DEVICE_SUMS].splitlines(keepends=True)
                                     if line[66:].rstrip(b'\r\n') != TLS.encode())
    for name, data in complete.items():
        files['payload/' + name] = data
        modes['payload/' + name] = pmodes[name]
    errors = []
    for name in DOCS:
        if not (docs_root / name).exists() and not (docs_root / name).is_symlink():
            if args.final:
                errors.append('missing document: ' + name)
            else:
                print('draft: missing document: ' + name, file=sys.stderr)
        else:
            files[name], modes[name] = regular(docs_root, name), 0o644
    directories = set()
    licenses = docs_root / 'licenses'
    if licenses.exists() or licenses.is_symlink():
        collect_licenses(licenses, 'licenses', files, modes, directories)
    if args.licenses_dir is not None:
        collect_licenses(args.licenses_dir, 'licenses/binary', files, modes, directories)
    if not any(name.startswith('licenses/binary/') for name in files):
        message = 'missing binary license notices (supply --licenses-dir, or licenses/binary/ in --docs-root)'
        if args.final:
            errors.append(message)
        else:
            print('draft: ' + message, file=sys.stderr)
    emails = {}
    for name, data in sorted(files.items()):
        try:
            inspect_file(name, data, warnings, emails)
        except (ValueError, KeyError, zipfile.BadZipFile, plistlib.InvalidFileException) as error:
            message = str(error)
            errors.append(message if message.startswith(name + ':') else f'{name}: {message}')
    for warning in warnings:
        print('warning: ' + warning, file=sys.stderr)
    if errors:
        raise ValueError('refusing to package:\n  ' + '\n  '.join(errors))
    email_info = [f'Email: {address} ({", ".join(sorted(paths))})' for address, paths in sorted(emails.items())]
    for entry in email_info:
        print('info: ' + entry, file=sys.stderr)
    info = [f'ioswine {args.version} — Android arm64', f'Device manifest SHA-256: {args.digest}',
            'The ZIP omits tls_sites.bin. install.sh regenerates it from your iPhone17,3 23G90 cache',
            'and verifies the original table hash before installing. The selected device digest is unchanged.',
            source_asset_record(args.source_asset), *('Build warning: ' + warning for warning in warnings),
            *('Build info: ' + entry for entry in email_info)]
    files['RELEASE.txt'], modes['RELEASE.txt'] = ('\n'.join(info) + '\n').encode(), 0o644
    inspect_bytes('RELEASE.txt', files['RELEASE.txt'])
    sums = ''.join(f'{sha(data)}  {name}\n' for name, data in sorted(files.items())).encode()
    inspect_bytes('SHA256SUMS', sums)
    if set(manifest(sums, '[0-9a-f]{64}', document_names=True)) != set(files):
        raise ValueError('invalid release filename')
    files['SHA256SUMS'] = sums
    modes['SHA256SUMS'] = 0o644
    args.output_dir.mkdir(parents=True, exist_ok=True)
    output = args.output_dir / f'ioswine-{args.version}-android-arm64.zip'
    fd, temp = tempfile.mkstemp(prefix='.ioswine-', suffix='.zip', dir=args.output_dir)
    os.close(fd)
    try:
        write_zip(temp, files, modes, directories)
        os.chmod(temp, 0o644)
        os.replace(temp, output)
    finally:
        if os.path.exists(temp):
            os.unlink(temp)
    print(f'{sha(output.read_bytes())}  {output}')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f'ioswine: {error}')
