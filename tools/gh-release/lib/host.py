"""PC side of the ioswine release installer. No SDK, NDK or host root required."""

import argparse
import hashlib
import importlib
import io
import os
from pathlib import Path
import re
import shlex
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile


ROOT = Path(__file__).resolve().parents[1]
DEVICE_ROOT = '/data/local/tmp/ioswine'
SCRIPTS = {'install.sh': 0o755, 'uninstall.sh': 0o755, 'lib/host.py': 0o644,
           'lib/device.sh': 0o644, 'lib/layout.sh': 0o644, 'lib/payload-modes': 0o644}
DOCS = ('README.md', 'docs/do-it-yourself.md', 'docs/app-status.md', 'RELEASE_NOTES.md',
        'LICENSE', 'THIRD_PARTY_NOTICES.md')
TLS = 'tls_sites.bin'
DEVICE_SUMS = 'lib/device-SHA256SUMS'
GENERATOR = 'tools/tls_sites.py'
CACHE_UUID = bytes.fromhex('f216d3f470643359884041c1d1a2a72e')


def sha(data):
    return hashlib.sha256(data).hexdigest()


def manifest(data, field, *, document_names=False):
    """Strict sha256sum/mode records with canonical, relative, shell-safe names."""
    entries = {}
    name_pattern = r'[^\\\x00-\x1f\x7f]+' if document_names else r'[A-Za-z0-9._/-]+'
    for line in data.decode('utf-8' if document_names else 'ascii').splitlines():
        match = re.fullmatch('(' + field + ')  (' + name_pattern + ')', line)
        if not match:
            raise ValueError('malformed manifest record: ' + repr(line))
        value, name = match.groups()
        if name in entries or any(part in ('', '.', '..') for part in name.split('/')):
            raise ValueError('duplicate or unsafe manifest name: ' + name)
        entries[name] = value
    if not entries:
        raise ValueError('empty manifest')
    return entries


def regular(root, name):
    path = root / name
    if path.resolve() != path or not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError('expected a regular file, without symlinked components: ' + str(path))
    data = path.read_bytes()
    if not data:
        raise ValueError('empty file: ' + str(path))
    return data


def payload_modes(data):
    return {name: int(mode, 8) for name, mode in manifest(data, '400|444|500|555').items()}


def verified_payload(path, modes):
    # Refuse even unmanifested directories (such as an empty .app), symlinks,
    # FIFOs and device nodes; don't recursively copy a build tree into a release.
    expected = {Path(p) for p in modes}
    expected.update(parent for name in modes for parent in Path(name).parents if parent != Path('.'))
    actual = {p.relative_to(path) for p in path.rglob('*')}
    if actual != expected:
        raise ValueError(f'payload inventory differs: {sorted(map(str, actual ^ expected))}')
    files = {name: regular(path, name) for name in modes}
    hashes = manifest(files['SHA256SUMS'], '[0-9a-f]{64}')
    if set(hashes) != set(modes) - {'SHA256SUMS'}:
        raise ValueError('SHA256SUMS does not name exactly the release payload')
    for name, value in hashes.items():
        if sha(files[name]) != value:
            raise ValueError('payload SHA-256 mismatch: ' + name)
    return files


def verified_release():
    hashes = manifest(regular(ROOT, 'SHA256SUMS'), '[0-9a-f]{64}', document_names=True)
    modes = payload_modes(regular(ROOT, 'lib/payload-modes'))
    shipped = {name: mode for name, mode in modes.items() if name != TLS}
    required = set(SCRIPTS) | {DEVICE_SUMS, GENERATOR, 'RELEASE.txt'} | {'payload/' + name for name in shipped}
    notices = {name for name in hashes if name.startswith('licenses/')}
    if not required <= hashes.keys() or not hashes.keys() <= required | set(DOCS) | notices:
        raise ValueError('unexpected or missing files in release SHA256SUMS')
    files = verified_payload(ROOT / 'payload', shipped)
    for name, value in hashes.items():
        data = files[name[8:]] if name.startswith('payload/') else regular(ROOT, name)
        if sha(data) != value:
            raise ValueError('release SHA-256 mismatch: ' + name)
    # Keep the original manifest byte for byte: its SHA-256 IS the selector.
    # All shipped artifact hashes must also be the ones in this full manifest.
    phone_manifest = regular(ROOT, DEVICE_SUMS)
    phone_hashes = manifest(phone_manifest, '[0-9a-f]{64}')
    shipped_hashes = manifest(files['SHA256SUMS'], '[0-9a-f]{64}')
    if TLS not in phone_hashes or {n: v for n, v in phone_hashes.items() if n != TLS} != shipped_hashes:
        raise ValueError('device manifest and archive payload do not correspond')
    files['SHA256SUMS'] = phone_manifest
    return files, modes, phone_hashes[TLS]


def generate_tls(cache, expected):
    cache = Path(cache).expanduser().resolve(strict=True)
    with cache.open('rb') as main:
        header = main.read(0x200)
        if len(header) != 0x200 or not header.startswith(b'dyld_v1') or header[0x58:0x68] != CACHE_UUID:
            raise ValueError('--cache must name the main iPhone17,3 23G90 arm64e cache, beside its 83 subcaches')
        offset, count = struct.unpack_from('<II', header, 0x188)
        if count != 83 or offset + 56 * count > cache.stat().st_size:
            raise ValueError('invalid 23G90 subcache table')
        main.seek(offset)
        seen = set()
        for _ in range(count):
            suffix = main.read(56)[24:].rstrip(b'\0')
            if not re.fullmatch(br'\.[A-Za-z0-9][A-Za-z0-9._-]*', suffix) or suffix in seen:
                raise ValueError('invalid or duplicate 23G90 subcache suffix')
            seen.add(suffix)
            subcache = cache.with_name(cache.name + suffix.decode('ascii'))
            if not subcache.is_file():
                raise ValueError('missing local subcache: ' + str(subcache))
    with tempfile.TemporaryDirectory(prefix='ioswine-tls-') as tmp:
        table = Path(tmp) / TLS
        subprocess.run([sys.executable, '-B', str(ROOT / GENERATOR), str(cache), str(table)], check=True, timeout=1800)
        data = table.read_bytes()
    if sha(data) != expected:
        raise ValueError('the generated TLS table does not match the tested payload; check your 23G90 cache and all 83 subcaches')
    return data


def add_file(archive, name, data, mode):
    info = tarfile.TarInfo(name)
    info.size = len(data)
    info.mode = mode
    archive.addfile(info, io.BytesIO(data))


def transport(out, files, modes, device_script):
    # Construct entries from verified bytes, never tar an extracted directory.
    # tar headers set uid/gid 0 even when run by an ordinary macOS/Linux user.
    with tarfile.open(fileobj=out, mode='w', format=tarfile.USTAR_FORMAT) as archive:
        directories = {p for name in files for p in Path('payload', name).parents if p != Path('.')}
        for path in sorted(directories):
            info = tarfile.TarInfo(str(path))
            info.type, info.mode = tarfile.DIRTYPE, 0o700
            archive.addfile(info)
        for name in sorted(files):
            add_file(archive, 'payload/' + name, files[name], modes[name])
        add_file(archive, 'device.sh', device_script, 0o400)
        add_file(archive, 'payload-modes', regular(ROOT, 'lib/payload-modes'), 0o400)
    out.seek(0)
    digest = hashlib.sha256()
    for chunk in iter(lambda: out.read(1024 * 1024), b''):
        digest.update(chunk)
    out.seek(0)
    return digest.hexdigest()


def output(argv):
    return subprocess.check_output(argv, timeout=30, stdin=subprocess.DEVNULL, text=True).strip()


class Device:
    def __init__(self, serial):
        try:
            self.serial = serial or output(['adb', 'get-serialno'])
        except subprocess.CalledProcessError:
            raise ValueError('connect one authorized device or select it with --serial SERIAL') from None
        if not self.serial or self.serial.startswith('-') or '\n' in self.serial or self.serial == 'unknown':
            raise ValueError('select one authorized device with --serial SERIAL or ANDROID_SERIAL')
        self.adb = ['adb', '-s', self.serial]
        if output(self.adb + ['get-state']) != 'device':
            raise ValueError('adb device is offline or unauthorized: ' + self.serial)
        self.shell = self.adb + ['shell', '-T']  # raw stdin; propagate the remote exit status
        for use_command_option in (True, False):
            self.su_c = use_command_option
            probe = subprocess.run(self.shell + [self.command(['id', '-u'])], capture_output=True,
                                   stdin=subprocess.DEVNULL, timeout=45)
            if probe.returncode == 0 and probe.stdout.strip() == b'0':
                break
        else:
            raise ValueError('grant root to the adb shell; neither su -c nor su 0 returned UID 0')

    def command(self, argv):
        command = ' '.join(map(shlex.quote, argv))
        return 'su -c ' + shlex.quote(command) if self.su_c else 'su 0 ' + command

    def script(self, script, *args):
        command = self.command(['sh', '-s', '--', *args])
        result = subprocess.run(self.shell + [command], input=script, timeout=180)
        if args[0] == 'list' and result.returncode == 3:
            return False  # no installation receipt; nothing to confirm
        result.check_returncode()
        return True

    def install(self, archive, digest, checksum, layout):
        # A binary push directly to a private root shell. No shell-writable
        # upload or unverified executable between adb and the candidate store.
        bootstrap = layout.decode('utf-8') + '''
set -eu
umask 077
export PATH=/system/bin:/system/xbin
root=/data/local/tmp/ioswine
enter_base existing
enter_store create
stage=$(mktemp -d .gh-stage.XXXXXXXX) || exit 1
cleanup() {
    rm -rf "$stage"
    if [ "$new_store" = 1 ] && [ /proc/$$/fd/8/classic-gpu -ef . ]; then rmdir /proc/$$/fd/8/classic-gpu 2>/dev/null || :; fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
cat > "$stage/archive"
(cd "$stage" && printf '%s  archive\\n' "$1" | sha256sum -c - && tar -xpf archive && rm archive)
sh "$stage/device.sh" install "$2" "$stage" "$new_store"
'''
        command = self.command(['sh', '-c', bootstrap, 'ioswine', checksum, digest])
        subprocess.run(self.shell + [command], stdin=archive, check=True, timeout=600)


def main():
    action = sys.argv[1]
    parser = argparse.ArgumentParser(prog='./' + action + '.sh', description=(
        'Install the verified payload and Surface APK for Android user 0.' if action == 'install' else
        'Remove this release’s recorded components and its Surface APK for Android user 0.'))
    parser.add_argument('--serial', metavar='SERIAL', default=os.environ.get('ANDROID_SERIAL'),
                        help='adb serial (default: ANDROID_SERIAL, otherwise the single attached device)')
    parser.add_argument('--dry-run', action='store_true', help='run the checks without changing the device')
    if action == 'install':
        parser.add_argument('--cache', metavar='PATH', default=os.environ.get('IOSWINE_DSC'),
                            help='main dyld_shared_cache_arm64e on this PC, beside all 83 subcaches (or set IOSWINE_DSC)')
    else:
        parser.add_argument('--yes', action='store_true', help='confirm removal, including Surface app data')
    parser.epilog = ('Requires Python 3, recent adb/platform-tools and an authorized arm64 phone rooted '
                     'with KernelSU (including its BusyBox with flock). Stage your own iPhone17,3 23G90 dsc/, root/ and trustd/ '
                     'under /data/local/tmp/ioswine first (see docs/do-it-yourself.md). Add your own .app '
                     'bundle there to launch it. Installation uses NumPy to generate the TLS table from your own '
                     'cache, also in --dry-run. Uninstall needs no cache and preserves these assets and guest homes.')
    args = parser.parse_args(sys.argv[2:])
    if action == 'install':
        if not args.cache:
            parser.error('supply --cache PATH or set IOSWINE_DSC to your local dyld_shared_cache_arm64e')
        try:
            importlib.import_module('numpy')
        except (ImportError, OSError) as error:
            raise ValueError(f'NumPy is required to generate the TLS table. Install it for {sys.executable} '
                             'or run install.sh in a Python environment with NumPy installed.') from error
    files, modes, expected_tls = verified_release()
    if action == 'install':
        files[TLS] = generate_tls(args.cache, expected_tls)
    digest = sha(files['SHA256SUMS'])
    layout = regular(ROOT, 'lib/layout.sh')
    script = layout + b'\n' + regular(ROOT, 'lib/device.sh') + b'\ndevice_main "$@"\n'
    device = Device(args.serial)
    print(f'{action}: {device.serial}, payload {digest}', flush=True)
    if action == 'uninstall':
        if not device.script(script, 'list', digest) or args.dry_run:
            return
        if not args.yes and (not sys.stdin.isatty() or input('Remove these items? Type yes: ') != 'yes'):
            raise ValueError('nothing removed (use --yes for noninteractive removal)')
        device.script(script, 'uninstall', digest)
        return
    # Root-private archive and extracted payload coexist; PackageInstaller also
    # needs room for its APK copy, native libraries and filesystem overhead.
    size_kib = (2 * sum(map(len, files.values())) + 3 * len(files['android/ioswine-surface.apk'])) // 1024 + 16384
    device.script(script, 'preflight' if args.dry_run else 'prepare', digest, str(size_kib))
    if args.dry_run:
        print(f'Dry run: would stage {DEVICE_ROOT}/classic-gpu/{digest}, install Surface and select this payload.')
        return
    with tempfile.TemporaryFile() as archive:
        checksum = transport(archive, files, modes, script)
        device.install(archive, digest, checksum, layout)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(f'ioswine: {error}')
