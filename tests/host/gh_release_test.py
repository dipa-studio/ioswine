#!/usr/bin/env python3
"""Offline release self-test. All binaries are fixtures; adb is a recording stub."""

import io
import os
from pathlib import Path
import plistlib
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import zipfile

REPO = Path(__file__).resolve().parents[2]
SOURCE = REPO / 'tools/gh-release'
sys.dont_write_bytecode = True
sys.path.insert(0, str(SOURCE))
import package
from lib.host import manifest, payload_modes, sha


def make_payload(root, modes, nested_marker=b''):
    elf = bytearray(64)
    elf[:6], elf[18:20] = b'\x7fELF\x02\x01', b'\xb7\0'
    for name in sorted(set(modes) - {'SHA256SUMS'}):
        data = bytes(elf)
        if name in package.MACHO:
            kind, ident, marker = package.MACHO[name]
            cmd = struct.pack('<6I', 13, len(ident)+25, 24, 0, 0, 0) + ident + b'\0' if ident else b''
            data = struct.pack('<8I', 0xfeedfacf, 0x100000c, 0, kind, bool(cmd), len(cmd), 0, 0) + cmd + marker
        elif name.endswith('.plist'):
            ident = 'org.ioswine.metal' if 'Metal.bundle' in name else 'org.ioswine.gles'
            data = plistlib.dumps({'CFBundleIdentifier': ident, 'CFBundleExecutable': Path(name).parent.stem})
        elif name.endswith('.apk'):
            buf = io.BytesIO()
            with zipfile.ZipFile(buf, 'w', compression=zipfile.ZIP_DEFLATED) as apk:
                for member in ('AndroidManifest.xml', 'resources.arsc', 'classes.dex'):
                    apk.writestr(member, b'fixture')
                for lib in ('surface', 'storage', 'document-copy'):
                    apk.writestr('lib/arm64-v8a/libioswine-' + lib + '.so', data + (nested_marker if lib == 'storage' else b''))
            data = buf.getvalue()
        elif name == 'tls_sites.bin':
            data = b'IOSWTLS1' + bytes.fromhex('f216d3f470643359884041c1d1a2a72e') + bytes(8)
        elif name == 'launch.sh':
            data = b'#!/system/bin/sh\nBB=/data/adb/ksu/bin/busybox\nexit 0\n'
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    return refresh_manifest(root, modes)


def refresh_manifest(root, modes):
    sums = ''.join(f'{sha((root/n).read_bytes())}  {n}\n' for n in sorted(set(modes) - {'SHA256SUMS'})).encode()
    (root / 'SHA256SUMS').write_bytes(sums)
    return sha(sums)


def make_cache(root):
    # 83 empty mapping lists and no images: exercise the real public scanner
    # with a synthetic cache whose independently known expected table is empty.
    root.mkdir()
    main = root / 'dyld_shared_cache_arm64e'
    header = bytearray(512)
    header[:16] = b'dyld_v1  arm64e'.ljust(16, b'\0')
    header[88:104] = package.CACHE_UUID
    struct.pack_into('<II', header, 392, 512, 83)
    for i in range(1, 84):
        suffix = f'.{i:02}'
        (root / (main.name + suffix)).write_bytes(bytes(512))
        header += bytes(24) + suffix.encode().ljust(32, b'\0')
    main.write_bytes(header)
    return main


FAKE_ADB = '''#!/usr/bin/env python3
import hashlib, io, os, shlex, sys, tarfile
from pathlib import Path
args = sys.argv[1:]
with open(os.environ['ADB_LOG'], 'a') as log:
    print(repr(args), file=log)
if args == ['get-serialno']:
    print('fixture'); sys.exit()
assert args[:2] == ['-s', 'fixture']
if args[2:] == ['get-state']:
    print('device'); sys.exit()
assert args[2:4] == ['shell', '-T']
su = shlex.split(args[4]); assert su[0] == 'su'
if su[1] == '-c' and os.environ.get('SU_ZERO'): sys.exit(1)
cmd = shlex.split(su[2]) if su[1] == '-c' else su[2:]
if cmd == ['id', '-u']: print('0'); sys.exit()
data = sys.stdin.buffer.read()
if cmd[:3] == ['sh', '-s', '--']:
    assert cmd[3] in ('preflight','prepare','list','uninstall') and b'sha256sum -c SHA256SUMS' in data
    sys.exit(int(os.environ.get('BAD_PREFLIGHT','0')))
assert cmd[:2] == ['sh','-c'] and cmd[-2] == hashlib.sha256(data).hexdigest()
with tarfile.open(fileobj=io.BytesIO(data)) as tar:
    modes = tar.extractfile('payload-modes').read().decode().splitlines()
    for line in modes:
        mode, name = line.split('  '); member = tar.getmember('payload/' + name)
        assert member.uid == member.gid == 0 and member.mode == int(mode, 8)
    assert hashlib.sha256(tar.extractfile('payload/SHA256SUMS').read()).hexdigest() == cmd[-1]
'''


def test_device_layout(work, unpacked):
    # Run the shipped directory/resource checks against real directories and
    # links. Only Android identities and the BusyBox privilege drop are mocked.
    root = work / 'fake Android' / 'ioswine'
    root.parent.mkdir()
    bin_dir = work / 'layout-tools'; bin_dir.mkdir()

    def stub(name, text):
        path = bin_dir / name
        path.write_text(text)
        path.chmod(0o755)

    stub('stat', '''#!/usr/bin/env python3
import os, stat, sys
from pathlib import Path
fmt, path = sys.argv[2:]; p = Path(path).resolve(); s = p.stat()
base = Path(os.environ['FAKE_BASE']); owner = os.environ.get('FAKE_PRIVATE_OWNER','0:0')
if p == base: owner = os.environ['FAKE_BASE_OWNER']
elif p == base / 'launch.sh': owner = os.environ.get('FAKE_LAUNCH_OWNER','2000:2000')
uid, gid = owner.split(':'); print(fmt.replace('%u',uid).replace('%g',gid).replace('%a',format(stat.S_IMODE(s.st_mode),'o')).replace('%s',str(s.st_size)))
''')
    stub('busybox', '#!/bin/sh\n[ "$1:$2" = setuidgid:2000:2000 ] || exit 1\nshift 2; exec "$@"\n')
    stub('cmd', '#!/bin/sh\n[ "$1:$2:$3" = package:list:packages ]\n')
    stub('sha256sum', '#!/usr/bin/env python3\nimport hashlib,sys\nprint(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest(),sys.argv[1])\n')
    if subprocess.run(['readlink', '-f', '/'], capture_output=True, timeout=5).returncode:
        stub('readlink', '#!/usr/bin/env python3\nimport os,sys\nassert sys.argv[1]=="-f"\nprint(os.path.realpath(sys.argv[2]))\n')

    def check(commands, ok=True, owner='2000:2000', **extra):
        env = {**os.environ, 'PATH': str(bin_dir) + os.pathsep + os.defpath,
               'FAKE_LIB': str(unpacked / 'lib'), 'FAKE_BASE': str(root), 'FAKE_BASE_OWNER': owner, **extra}
        script = '. "$FAKE_LIB/layout.sh"; . "$FAKE_LIB/device.sh"; root=$FAKE_BASE; bb=busybox; ' + commands
        proc = subprocess.run(['/bin/sh', '-c', script], env=env, capture_output=True, text=True, timeout=10)
        assert (proc.returncode == 0) == ok, (commands, proc.stdout, proc.stderr)
        return proc.stdout + proc.stderr

    check('enter_base preflight', False)
    assert not root.exists()
    check('enter_base prepare')
    assert stat.S_IMODE(root.stat().st_mode) == 0o755
    check('enter_base existing', owner='0:0')  # older ZIP install
    root.chmod(0o775)
    check('enter_base existing')
    check('enter_base existing', owner='0:2000')
    check('enter_base existing', False, owner='2000:10001')
    root.chmod(0o777); check('enter_base existing', False)
    root.chmod(0o755)
    check('enter_base existing; enter_store create; test "$new_store" = 1')
    check('enter_base existing; enter_store existing', False, FAKE_PRIVATE_OWNER='2000:2000')
    store = root / 'classic-gpu'; store.chmod(0o777)
    check('enter_base existing; enter_store existing', False)
    store.chmod(0o700); store.rename(root / 'other-store'); store.symlink_to('other-store')
    check('enter_base existing; enter_store existing', False)
    store.unlink(); (root / 'other-store').rename(store)
    launcher = root / 'launch.sh'; launcher.write_bytes(b'manual launch'); launcher.chmod(0o755)
    digest = '0' * 64
    selector = store / 'selected'; selector.write_text(digest + '\n'); selector.chmod(0o600)
    live = ('enter_base existing; enter_store existing; basefd=$root; pkg=org.ioswine.surface; '
            f'digest={digest}; launch_hash={sha(launcher.read_bytes())}; verify_live')
    check(live, FAKE_PRIVATE_OWNER='0:2000')  # root-owned store and selector; live launcher owned by shell
    check(live, FAKE_LAUNCH_OWNER='0:0')
    check(live, False, FAKE_LAUNCH_OWNER='10001:10001')

    library = root / 'root/System/Library'
    (library / 'CoreServices').mkdir(parents=True)
    for folder, framework in [('Frameworks', 'WebKit.framework'), ('PrivateFrameworks', 'WebCore.framework')]:
        (library / folder).mkdir()
        rel = Path('System/Cryptexes/OS/System/Library') / folder / framework
        target = root / 'root' / rel; target.mkdir(parents=True)
        (target / 'Info.plist').write_bytes(b'fixture plist')
        (library / folder / framework).symlink_to(Path('../../..') / rel)
    validate = 'enter_base existing; check_sysroot ' + sha(b'fixture plist')
    check(validate)
    check(validate + 'wrong', False)  # a symlink does not bypass the pinned WebKit hash
    cryptex = root / 'root/System/Cryptexes'; cryptex.rename(cryptex.with_name('volumes')); cryptex.symlink_to('volumes')
    check(validate)  # a second internal link is also legitimate
    outside = root / 'root-backup'; outside.mkdir(); (outside / 'Info.plist').write_bytes(b'fixture plist')
    core = library / 'PrivateFrameworks/WebCore.framework'; core.unlink(); core.symlink_to(outside)
    assert 'outside the guest sysroot' in check(validate, False)
    core.unlink(); core.symlink_to(outside / 'missing/ancestors/WebCore.framework')
    assert 'outside the guest sysroot' in check(validate, False)
    core.unlink(); core.symlink_to('../../../System/Cryptexes/OS/not/yet/staged')
    assert 'WebKit apps also need' in check(validate)
    core.unlink(); core.mkdir(); (core / 'Info.plist').symlink_to(outside / 'Info.plist')
    assert 'outside the guest sysroot' in check(validate, False)
    (core / 'Info.plist').unlink()
    assert 'WebKit apps also need' in check(validate)


def test(work):
    repo = work / 'repo'
    shutil.copytree(SOURCE, repo / 'tools/gh-release')
    (repo / 'gen').mkdir(); shutil.copy(REPO / 'gen/tls_sites.py', repo / 'gen')
    build = shutil.copy(REPO / 'tools/make-gh-release.sh', repo / 'tools')
    modes = payload_modes((SOURCE / 'lib/payload-modes').read_bytes())
    payload = work / 'source payload'
    digest = make_payload(payload, modes)
    out = work / 'out'
    args = [build, '--version', 'fixture', '--payload', str(payload), '--output-dir', str(out), '--digest']
    env = {**os.environ, 'PATH': os.pathsep.join((str(work), str(Path(sys.executable).parent), os.defpath)),
           'TMPDIR': str(work), 'ADB_LOG': str(work / 'calls')}
    env.pop('ANDROID_SERIAL', None)
    env.pop('IOSWINE_DSC', None)

    def run(argv, success=True, **extra):
        proc = subprocess.run(argv, env={**env, **extra}, capture_output=True, text=True, timeout=30)
        assert (proc.returncode == 0) == success, (argv, proc.stdout, proc.stderr)
        return proc.stdout + proc.stderr

    assert 'missing document' in run(args + [digest, '--final'], False) and not out.exists()
    assert 'draft: missing' in run(args + [digest])
    docs = work / 'release documents'; args = args[:-1] + ['--docs-root', str(docs), '--digest']
    for doc in package.DOCS:
        path = docs / doc; path.parent.mkdir(parents=True, exist_ok=True); path.write_text('fixture\n')
    (docs / 'docs/do-it-yourself.md').write_text('Create your own local debug.keystore.\n')
    notice = work / 'audited notices/Mesa/COPYING (English)'; notice.parent.mkdir(parents=True)
    public_mail = 'upstream-fixture@' + 'gmail.com'
    notice.write_text(f'Fixture maintainer <{public_mail}>\n')
    source_asset = work / 'matching-source.tar'; source_asset.write_bytes(b'separate fixture')
    args = args[:-1] + ['--licenses-dir', str(notice.parents[1]), '--source-asset', str(source_asset), '--digest']
    assert f'info: Email: {public_mail}' in run(args + [digest, '--final'])
    path = out / 'ioswine-fixture-android-arm64.zip'
    first = path.read_bytes()
    os.utime(payload / 'ioswine-loader', (10, 10)); (payload / 'launch.sh').chmod(0o600)
    run(args + [digest, '--final'])
    assert first == path.read_bytes()
    unpacked = work / 'unpacked release'
    with zipfile.ZipFile(path) as archive:
        names = archive.namelist()
        assert archive.testzip() is None and names == sorted(set(names))
        sums = manifest(archive.read('SHA256SUMS'), '[0-9a-f]{64}', document_names=True)
        assert 'licenses/binary/Mesa/COPYING (English)' in sums
        assert f'Build info: Email: {public_mail} (licenses/binary/Mesa/COPYING (English))'.encode() in archive.read('RELEASE.txt')
        assert 'payload/tls_sites.bin' not in names and source_asset.name not in names
        assert source_asset.name.encode() in archive.read('RELEASE.txt') and sha(source_asset.read_bytes()).encode() in archive.read('RELEASE.txt')
        assert archive.read('lib/device-SHA256SUMS') == (payload / 'SHA256SUMS').read_bytes()
        assert b'  tls_sites.bin\n' not in archive.read('payload/SHA256SUMS')
        assert set(sums) == {n for n in names if not n.endswith('/') and n != 'SHA256SUMS'}
        for name, value in sums.items():
            assert sha(archive.read(name)) == value
            info = archive.getinfo(name)
            assert info.date_time == (1980, 1, 1, 0, 0, 0)
            mode = modes[name[8:]] if name.startswith('payload/') else package.SCRIPTS.get(name, 0o644)
            assert stat.S_IMODE(info.external_attr >> 16) == mode
    run(['unzip', '-tq', str(path)])
    run(['unzip', '-q', str(path), '-d', str(unpacked)])
    assert (unpacked / 'install.sh').stat().st_mode & 0o111
    assert stat.S_IMODE((unpacked / 'payload/ioswine-loader').stat().st_mode) == 0o500
    test_device_layout(work, unpacked)
    adb = work / 'adb'; adb.write_text(FAKE_ADB); adb.chmod(0o755)
    install = ['/bin/sh', str(unpacked / 'install.sh')]; uninstall = ['/bin/sh', str(unpacked / 'uninstall.sh')]
    cache = make_cache(work / 'local cache')
    assert '--cache' in run(install, False) and not (work / 'calls').exists()
    no_numpy = work / 'without numpy'; no_numpy.mkdir()
    (no_numpy / 'numpy.py').write_text('raise ImportError("fixture: NumPy unavailable")\n')
    assert 'NumPy is required' in run(install + ['--cache', 'no-such-cache'], False, PYTHONPATH=str(no_numpy))
    assert not (work / 'calls').exists()
    assert 'must name the main' in run(install + ['--cache', str(source_asset)], False) and not (work / 'calls').exists()
    run(install + ['--dry-run', '--serial', 'fixture'], IOSWINE_DSC=str(cache))
    install += ['--cache', str(cache)]
    assert 'mktemp' not in (work / 'calls').read_text()
    run(install, SU_ZERO='1', ANDROID_SERIAL='fixture')
    assert 'mktemp' in (work / 'calls').read_text() and 'su 0' in (work / 'calls').read_text()
    assert 'nothing removed' in run(uninstall, False)
    run(uninstall + ['--dry-run'], PYTHONPATH=str(no_numpy)); run(uninstall + ['--yes'])
    (work / 'calls').write_text(''); run(install, False, BAD_PREFLIGHT='1')
    assert 'mktemp' not in (work / 'calls').read_text()
    (work / 'calls').write_text(''); installed = unpacked / 'payload/ioswine-loader'
    installed.chmod(0o600); installed.write_bytes(b'changed after extraction')
    assert 'SHA-256 mismatch' in run(install, False) and not (work / 'calls').read_text()
    (payload / 'ioswine-loader').write_bytes(b'dyld_v1 fixture')
    assert 'SHA-256 mismatch' in run(args + [digest], False)
    assert 'dyld shared cache' in run(args + [refresh_manifest(payload, modes)], False)
    nested = make_payload(payload, modes, bytes.fromhex('feedfeed00000002'))
    assert 'APK/lib/arm64-v8a/libioswine-storage.so: signing-key' in run(args + [nested], False)
    engine = payload / package.GLES
    engine.write_bytes(engine.read_bytes().replace(b'/Extensions/', b'/Frameworks/'))
    assert 'Mach-O install name' in run(args + [refresh_manifest(payload, modes)], False)
    assert package.email_addresses('Contact: admin@example.org'.encode('utf-16-be')) == {'admin@example.org'}
    (payload / 'foreign.app').mkdir()
    assert 'inventory' in run(args + [refresh_manifest(payload, modes)], False)
    print('PASS: deterministic ZIP, modes, manifests, privacy/inventory rejection and fake-adb install/uninstall')


if __name__ == '__main__':
    scratch = REPO / 'build'; scratch.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch, prefix='gh-release-test-') as tmp:
        test(Path(tmp))
