#!/usr/bin/env python3
"""Exercise phone and qrun guest argv/environment with stand-ins for the loader and emulator."""

import hashlib
from functools import lru_cache
import json
import os
from pathlib import Path
import plistlib
import shlex
import shutil
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import time
import unittest


REPO = Path(__file__).resolve().parents[2]
GATE_FIXTURE = REPO / 'build/tests/host/loader-boot/plain'
# zeus runs launch.sh under mksh (Android /system/bin/sh). Set PHONE_TEST_SH to
# an mksh binary to catch mksh-only pattern and builtin behaviour.
PHONE_SH = os.environ.get('PHONE_TEST_SH', '/bin/sh')
# A reviewed launch.sh copy (e.g. with a pending patch applied) can stand in for tools/launch.sh.
LAUNCH_SH = Path(os.environ.get('PHONE_TEST_LAUNCH_SH', REPO / 'tools/launch.sh'))
KEYBOARD_ARGS = ['-_UIRemoteKeyboardsEnabled', 'NO']
MPV_ARGS = ['-batteryCellularProfile', 'hd720pMPVProfile', '-batteryNonCellularProfile', 'hd720pMPVProfile',
            '-chargingCellularProfile', 'hd1080pMPVProfile', '-chargingNonCellularProfile', 'hd1080pMPVProfile']
PASTED = Path('usr/lib/ioswine/pasted.dylib')
WEBKIT_FILES = {Path('WebKitHelper'): 0o500, Path('usr/lib/ioswine/webkit_bridge.dylib'): 0o400}
WEBKIT_ENV = {'IOSWINE_WEBKIT_HELPER', 'IOSWINE_WEBKIT_HELPER_BIN', 'IOSWINE_WEBKIT_CHILD_FD', 'IOSWINE_LOADER'}
SOLARIUM = 'SwiftUI/Solarium'
OOP = 'UIKit/keyboard_oop'
PREFS = 'UIKit/UIPreferences'
BUNDLE = Path('System/Library/Extensions/IOSwineMetal.bundle')
GLES_BUNDLE = BUNDLE.with_name('IOSwineGLEngine.bundle')
PLAYBACK_FILES = {GLES_BUNDLE / 'Info.plist': 0o400, GLES_BUNDLE / 'IOSwineGLEngine': 0o500,
                  Path('android/gles-helper'): 0o555, Path('android/audio-helper'): 0o555,
                  Path('android/vdec-helper'): 0o555}
TRUST_CANDIDATE_FILES = {Path('android/trust-broker'): 0o500, Path('trustd/daemon.dylib'): 0o400}
CORE_CANDIDATE_FILES = {
    Path('ioswine-loader'): 0o500, Path('launch.sh'): 0o500,
    Path('libsystem_kernel.dylib'): 0o400, Path('tls_sites.bin'): 0o400,
    BUNDLE / 'Info.plist': 0o400, BUNDLE / 'IOSwineMetal': 0o500,
    Path('android/metal-helper'): 0o555, Path('android/turnip.so'): 0o444,
    Path('android/ioswine-surface.apk'): 0o400,
}
PLAYBACK_ENV = {'IOSWINE_GLES_PLUGIN', 'IOSWINE_GLES_HELPER_SOCK', 'IOSWINE_AUDIO_SOCK',
                'IOSWINE_AUDIO_REMOTEIO', 'IOSWINE_VDEC_SOCK'}
TRUST_BUNDLE = Path('System/Library/Security/Certificates.bundle')
TRUST_BUNDLE_FILES = ('Info.plist', 'Anchors.plist', 'certsIndex.data', 'certsTable.data',
                      'valid.sqlite3', 'CertificatePinning.plist', 'TrustedCTLogs.plist')
IWM_HELLO = struct.pack('<6I', 0x314d5749, 1, 1, 0, 0, 0)
TB_PROBE = struct.pack('!8I', 0x54423831, 0, 1, 0x40000000, 0, 0, 0, 0)


def check_guest(root, argv, disabled, enabled, touch):
    assert (root / 'guest-argv').read_text().splitlines() == argv
    assert (root / 'guest-flags').read_text().splitlines() == [disabled, enabled, touch]


def stub(path, body):
    path.write_text('#!/bin/sh\n' + body + '\n')
    path.chmod(0o755)


def host_tool(path, mode):
    command = f'{shlex.quote(sys.executable)} {shlex.quote(str(Path(__file__).resolve()))} {mode} "$@"'
    if mode in ('standin-trust-guest', 'standin-gpu-guest'):
        stub(path, f'if [ "$1" = /dev/null/ioswine-gated-v1 ]; then shift; exec {shlex.quote(str(GATE_FIXTURE))} gate-exec {command}; fi\nexec {command}')
    else:
        stub(path, f'exec {command}')


def standin_dev(action, *args):
    """Local shell/files only; exercise the candidate's real tar, hashes and publication."""
    assert not os.environ.get('FORBID_DEV'), (action, args)
    device = Path(os.environ['FAKE_DEVICE'])
    if action == 'push':
        src, dst = args
        dest = device / dst
        assert dest.parent.stat().st_mode & 0o777 == 0o700
        shutil.copyfile(src, dest)
        if os.environ.get('BAD_UPLOAD'):
            with dest.open('ab') as f:
                f.write(b'bad transfer')
    else:
        assert action == 'root' and 'pm install' not in args[0], args
        command = args[0].replace('/data/local/tmp/ioswine', shlex.quote(str(device)))
        command = command.replace('su 2000 ', '').replace('0:700', f'{os.getuid()}:700')
        command = command.replace('chown -h 282:282 trustd-state', ':')
        command = command.replace('282:282:700', f'{os.getuid()}:{os.getgid()}:700')
        rc = subprocess.run(['/bin/sh', '-c', command]).returncode
        print(f'[exit {rc}]')  # dev.sh root reports remote status in its receipt


def standin_helper(sockpath):
    sockpath = Path(sockpath)
    root = sockpath.parents[2]
    mode = (root / 'helper-mode').read_text()
    assert os.environ['IOSWINE_PRESENTER_UID'] == '1012345'  # user 10, appId 12345
    assert os.environ['IOSWINE_METAL_SCANOUT'] == '1' and os.environ['HOME'] == str(sockpath.parent)
    assert os.environ['IOSWINE_SCANOUT_CREDITS'] in ('1', '2')
    assert not {'IOSWINE_SCANOUT_SOCKET', 'LD_PRELOAD', 'CFFIXED_USER_HOME'} & os.environ.keys()
    digest = (root / 'classic-gpu/selected').read_text().strip()
    cache_dir = root / 'classic-gpu' / f'vk-cache-{digest}-1012345'
    assert Path(os.environ['IOSWINE_METAL_CACHE_DIR']).resolve() == cache_dir
    pipeline = Path(os.environ['IOSWINE_VK_PIPELINE_CACHE'])
    assert pipeline.resolve() == cache_dir / 'pipeline.vkcache'
    assert stat.S_IMODE(cache_dir.stat().st_mode) == 0o700
    if not pipeline.exists():
        pipeline.touch(mode=0o600)
    assert Path(os.environ['IOSWINE_VULKAN_HAL']).read_bytes() == b'Turnip HAL'
    assert stat.S_IMODE(sockpath.parent.stat().st_mode) == 0o700
    (root / 'helper-credits').write_text(os.environ['IOSWINE_SCANOUT_CREDITS'])
    (root / 'helper-trace').write_text(os.environ.get('IOSWINE_CA_SCENE_TRACE', 'unset'))
    (root / 'helper-pid').write_text(str(os.getpid()))
    signal.signal(signal.SIGTERM, signal.SIG_IGN)  # exercise bounded teardown
    if mode == 'exit':
        return 9
    if mode == 'stall':
        signal.pause()
    # AF_UNIX has a short name bound; the host checkout may be much deeper than the phone's DIR.
    os.chdir(sockpath.parent)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
        server.bind(sockpath.name)
        sockpath.chmod(0o600)
        server.listen(1)
        (sockpath.parent / 'metal-cache').mkdir()
        while True:
            conn, _ = server.accept()
            with conn:
                assert conn.recv(len(IWM_HELLO), socket.MSG_WAITALL) == IWM_HELLO
                pid, _, _ = struct.unpack('3i', conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
                conn.sendall(struct.pack('<6I', 0x314d5749, 1, 1, 4, 0, 0) + struct.pack('<I', pid))


def standin_playback_helper(kind, *args):
    root = Path.cwd()
    assert len(args) >= 2 and args[0] == '--serve', args
    sockpath = Path(args[1])
    rest = list(args[2:])
    allow_uid = None
    if rest:
        assert kind in ('audio', 'vdec') and len(rest) == 2 and rest[0] == '--allow-uid', (kind, rest)
        allow_uid = rest[1]
    assert sockpath.is_absolute()
    assert os.environ['HOME'] == os.environ['TMPDIR'] == str(sockpath.parent)
    assert os.environ['TEST_SETUIDGID'] == '1012345:1012345'
    assert not any(key.startswith('IOSWINE_') for key in os.environ)
    assert not {'CFFIXED_USER_HOME', 'LD_PRELOAD', 'FEATUREFLAGS_ENABLED'} & os.environ.keys()
    assert stat.S_IMODE(sockpath.parent.stat().st_mode) == 0o700
    assert sockpath.parent.name == kind and sockpath.parent.parent.name.startswith('.iwm.')
    (root / f'{kind}-pid').write_text(str(os.getpid()))
    if allow_uid is not None:
        (root / f'{kind}-allow-uid').write_text(allow_uid)
    mode_file = root / f'{kind}-mode'
    mode = mode_file.read_text() if mode_file.exists() else 'serve'
    if mode == 'exit':
        return 9
    if mode == 'stall':
        signal.pause()
    os.chdir(sockpath.parent)
    socktype = socket.SOCK_SEQPACKET if kind == 'audio' else socket.SOCK_STREAM
    with socket.socket(socket.AF_UNIX, socktype) as server:
        server.bind(sockpath.name)
        if kind == 'vdec':
            sockpath.chmod(0o600)
        server.listen(1)
        while True:
            conn, _ = server.accept()
            with conn:
                # Echo the guest credentials from the kernel (not a GLES/AAudio/MediaCodec implementation).
                conn.sendall(conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))


def standin_trust_broker(origin, *args):
    run_dir = Path.cwd()
    root = run_dir.parent
    env = os.environ
    # Broker must run with clean env -i from launch.sh.
    assert env['IOSWINE_TRUST_LAUNCH'] == 'declare'
    assert env['IOSWINE_TRUST_BRIDGE_SOCK'] == '/var/run/bridge.sock'
    assert env['IOSWINE_DSC'] == '/dsc/dyld_shared_cache_arm64e'
    assert env['IOSWINE_LSK'] == '/kernel' and env['IOSWINE_TLS'] == '/tls'
    assert env['IOSWINE_SYSROOT'] == '/sysroot'
    assert not {'IOSWINE_TRUST_SOCK', 'IOSWINE_METAL_HELPER_SOCK', 'IOSWINE_CLIPBOARD_BRIDGE', 'IOSWINE_CLIPBOARD_UID',
                'IOSWINE_CLIPBOARD_SOCKET', 'LD_PRELOAD'} & env.keys()
    assert not PLAYBACK_ENV.intersection(env)
    assert not WEBKIT_ENV.intersection(env)
    assert 'IOSWINE_READY_FD' not in env and not Path('/proc/self/fd/8').exists()
    # Parse CLI arguments to verify exact contract.
    opts = {}
    i = 0
    spawn_cmd = None
    while i < len(args):
        if args[i] == '--spawn-daemon':
            spawn_cmd = list(args[i + 1:])
            break
        opts[args[i]] = args[i + 1]
        i += 2
    assert opts['--app-sock'] == 'app.sock'
    assert opts['--daemon-sock'] == 'daemon/var/run/bridge.sock'
    assert opts['--daemon-root'] == 'daemon'
    assert opts['--daemon-uid'] == '282'
    assert opts['--ready-file'] == 'ready'
    assert spawn_cmd == ['/loader', '/usr/libexec/trustd']
    selected = root / 'classic-gpu/selected'
    source = selected.parent / selected.read_text().strip() if selected.is_file() else root
    kernel_src = (source / 'trustd/daemon.dylib') if (
        source != root and '  trustd/daemon.dylib' in (source / 'SHA256SUMS').read_text()
    ) else (root / 'trustd/daemon.dylib')
    mounts = (root / 'trust-mounts.log').read_text()
    for leaf, original, target, mode in (('daemon-loader', source / 'ioswine-loader', 'loader', 0o555),
                                         ('daemon-tls', source / 'tls_sites.bin', 'tls', 0o444),
                                         ('daemon-kernel', kernel_src, 'kernel', 0o444)):
        copy = run_dir / leaf
        assert stat.S_IMODE(copy.stat().st_mode) == mode
        assert copy.read_bytes() == original.read_bytes() and not copy.samefile(original)
        assert f'remount,bind,ro,nosuid {copy} {run_dir}/daemon/{target}' in mounts
    (root / 'trust-broker-origin').write_text(origin)
    app_uid = int(opts['--app-uid'])
    app_pid = int(opts['--app-pid'])
    assert app_uid == int((root / 'expect-webkit-uid').read_text()) if (root / 'expect-webkit-uid').exists() else app_uid == os.getuid()
    assert app_pid > 1
    mode = (root / 'trust-broker-mode').read_text().strip()
    (root / 'trust-broker-pid').write_text(str(os.getpid()))
    if mode == 'exit':
        return 9
    if mode == 'exit-once' and (root / 'trust-broker-exit-once').exists():
        (root / 'trust-broker-exit-once').unlink()
        return 9
    if mode == 'stall-twice':
        # What the real broker logs when the restarted daemon stalls again.
        print('trustd start stalled again; stopping broker', file=sys.stderr, flush=True)
        return 1
    if mode == 'stall':
        signal.pause()
    app_name = (root / 'trust-expected-app').read_text().strip()
    state_sock = root / 'trustd-state' / app_name / 'run' / 'bridge.sock'
    # Bind both the app socket (relative) and the per-app state bridge socket (via chdir).
    app_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    app_srv.bind(opts['--app-sock'])
    app_srv.listen(4)
    daemon_pid = os.getpid() + 100000
    if mode != 'stall-identity':
        print(f'trust-broker: app pid={app_pid} uid={app_uid} daemon pid={daemon_pid} uid=282', file=sys.stderr, flush=True)
    if mode == 'stall-restart':
        print('trustd start stalled; restarting daemon', file=sys.stderr, flush=True)
        time.sleep(.3)
    if mode == 'delayed-bridge':
        # Real broker ready means the app listener exists; the daemon can still
        # be between notifyd handshake and its own listener publication.
        Path(opts['--ready-file']).touch()
        print('[notifyd] handshake ok id=1025', file=sys.stderr, flush=True)
        while not (root / 'allow-bridge').exists():
            time.sleep(.01)
    os.chdir(state_sock.parent)
    daemon_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    daemon_srv.bind(state_sock.name)
    daemon_srv.listen(1)
    os.chdir(run_dir)
    if mode == 'stall-identity':
        Path(opts['--ready-file']).touch()
        signal.pause()
    # The first daemon can retire before launch.sh observes the ready file.
    daemon_pid += 1
    print(f'trust-broker: respawned daemon pid={daemon_pid} uid=282', file=sys.stderr, flush=True)
    Path(opts['--ready-file']).touch()

    def on_term(signum, frame):
        app_srv.close()
        daemon_srv.close()
        try:
            os.unlink(run_dir / opts['--app-sock'])
        except OSError:
            pass
        try:
            os.unlink(run_dir / opts['--ready-file'])
        except OSError:
            pass
        sys.exit(0)

    signal.signal(signal.SIGTERM, on_term)
    signal.signal(signal.SIGINT, on_term)
    while True:
        conn, _ = app_srv.accept()
        with conn:
            pid, uid, _ = struct.unpack('3i', conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
            # The host cannot setuid: a WebKit guest arrives with the test UID standing in for --app-uid.
            peer_uid = os.getuid() if (root / 'expect-webkit-uid').exists() else app_uid
            assert pid == app_pid and uid == peer_uid, (pid, app_pid, uid, app_uid)
            data = conn.recv(len(TB_PROBE), socket.MSG_WAITALL)
            assert data == TB_PROBE
            conn.sendall(struct.pack('!4sI', b'TPI1', daemon_pid) + TB_PROBE)
            conn.shutdown(socket.SHUT_WR)


def standin_trust_guest(*args):
    root = Path.cwd()
    env = os.environ
    sockpath = Path(env['IOSWINE_TRUST_SOCK'])
    assert sockpath.is_absolute() and sockpath.parent.name.startswith('.iwt.')
    assert 'IOSWINE_TRUST_BRIDGE_SOCK' not in env and 'IOSWINE_TRUST_LAUNCH' not in env
    (root / 'trust-guest-started').write_text(str(os.getpid()))
    os.chdir(sockpath.parent)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
        peer.connect(sockpath.name)
        peer.sendall(TB_PROBE)
        peer.shutdown(socket.SHUT_WR)
        reply = peer.recv(8 + len(TB_PROBE), socket.MSG_WAITALL)
    os.chdir(root)
    magic, dpid = struct.unpack_from('!4sI', reply, 0)
    assert magic == b'TPI1' and dpid > 1 and reply[8:] == TB_PROBE
    tmp = root / 'trust-guest-running.tmp'
    tmp.write_text(json.dumps([os.getpid(), str(sockpath), args[0], dpid]))
    tmp.replace(root / 'trust-guest-running')
    if (root / 'hold-trust-guest').exists():
        signal.pause()
    return 19


def standin_webkit_guest(args):
    """Non-root WebKit guest: read-only staged runtime, guest-owned home, reachable helper/trust sockets."""
    env = os.environ
    root = Path.cwd()
    uid = env['IOSWINE_GUEST_UID']
    assert uid in ('2990', '2000') and env['TEST_SETUIDGID'] == f'{uid}:3003', dict(env)
    assert env['IOSWINE_WEBKIT_HELPER'] == '1' and 'IOSWINE_WEBKIT_CHILD_FD' not in env
    assert 'IOSWINE_WEBKIT_REPLY_TRACE' not in env and 'IOSWINE_VM_BACKING_TRACE' not in env
    mask = os.umask(0)
    os.umask(mask)
    assert mask == 0o077
    candidate = root / 'classic-gpu' / (root / 'classic-gpu/selected').read_text().strip()
    ro = Path(env['IOSWINE_LOADER']).parent
    gs = ro.parent
    assert gs.parent == root and gs.name.startswith('.iwg.') and ro.name == 'ro'
    assert stat.S_IMODE(gs.stat().st_mode) == 0o711 and stat.S_IMODE(ro.stat().st_mode) == 0o555
    for key, leaf, source, mode in (('IOSWINE_LOADER', 'ioswine-loader', 'ioswine-loader', 0o555),
                                    ('IOSWINE_LSK', 'kernel', 'libsystem_kernel.dylib', 0o444),
                                    ('IOSWINE_TLS', 'tls', 'tls_sites.bin', 0o444),
                                    ('IOSWINE_WEBKIT_HELPER_BIN', 'WebKitHelper', 'WebKitHelper', 0o555)):
        copy = Path(env[key])
        assert copy == ro / leaf and stat.S_IMODE(copy.stat().st_mode) == mode, (key, oct(copy.stat().st_mode))
        assert copy.read_bytes() == (candidate / source).read_bytes() and not copy.samefile(candidate / source)
    stage = Path(env['IOSWINE_SYSROOT'])
    bridge = stage / 'usr/lib/ioswine/webkit_bridge.dylib'
    assert bridge.read_bytes() == b'packaged webkit bridge' and not bridge.is_symlink()
    published = []
    for top, dirs, files in os.walk(stage):
        for d in dirs:
            if not os.path.islink(os.path.join(top, d)):
                assert stat.S_IMODE(os.stat(os.path.join(top, d)).st_mode) == 0o555, os.path.join(top, d)
        for f in files:
            path = Path(top) / f
            if path.is_symlink():
                continue
            rel = path.relative_to(stage)
            assert stat.S_IMODE(path.stat().st_mode) == 0o444 and not path.samefile(candidate / rel), rel
            assert path.read_bytes() == (candidate / rel).read_bytes()
            published.append(str(rel))
    assert stat.S_IMODE(stage.stat().st_mode) == 0o555
    for name in ('usr/fixture', 'usr/lib/libfixture', 'usr/lib/ioswine/.other', 'System/Test'):
        assert (stage / name).samefile(root / 'root' / name)
    home = Path(env['HOME'])
    stem = Path(args[0]).parent.stem.lower()
    assert home == root / 'home' / (stem if stem in ('aidoku', 'yattee', 'feather') else 'bundle-' + stem)
    assert stat.S_IMODE(home.stat().st_mode) == 0o700
    assert stat.S_IMODE((root / 'home').stat().st_mode) == 0o711
    for other in (root / 'home').iterdir():
        assert other == home or stat.S_IMODE(other.stat().st_mode) & 0o077 == 0, other
    if env['IOSWINE_SNAPSHOT'] == '0':
        assert stage == stage.parent / 'root' and stage.parent.name.startswith('.iwm.')
        assert stat.S_IMODE(stage.parent.stat().st_mode) == 0o711
        sockets = [('IOSWINE_METAL_HELPER_SOCK', socket.SOCK_STREAM, IWM_HELLO)]
        if 'IOSWINE_GLES_HELPER_SOCK' in env:
            sockets.append(('IOSWINE_GLES_HELPER_SOCK', socket.SOCK_STREAM, None))
        if 'IOSWINE_AUDIO_SOCK' in env:
            sockets.append(('IOSWINE_AUDIO_SOCK', socket.SOCK_SEQPACKET, None))
        if 'IOSWINE_VDEC_SOCK' in env:
            sockets.append(('IOSWINE_VDEC_SOCK', socket.SOCK_STREAM, None))
        for key, socktype, hello in sockets:
            sockpath = Path(env[key])
            assert stat.S_IMODE(sockpath.parent.stat().st_mode) == 0o711, key
            os.chdir(sockpath.parent)
            with socket.socket(socket.AF_UNIX, socktype) as peer:
                peer.connect(sockpath.name)
                if hello:
                    peer.sendall(hello)
                    assert peer.recv(28, socket.MSG_WAITALL) == struct.pack('<7I', 0x314d5749, 1, 1, 4, 0, 0, os.getpid())
            os.chdir(root)
    else:
        assert stage == gs / 'root' and env['IOSWINE_SNAPSHOT'] == '1'
        assert not {'IOSWINE_METAL_HELPER_SOCK', 'IOSWINE_CA_LAYERS'} & env.keys()
    trust = env.get('IOSWINE_TRUST_SOCK')
    if trust:
        tsock = Path(trust)
        assert stat.S_IMODE(tsock.parent.stat().st_mode) == 0o711
        assert stat.S_IMODE((tsock.parent / 'trustd.log').stat().st_mode) == 0o600
        os.chdir(tsock.parent)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
            peer.connect(tsock.name)
            peer.sendall(TB_PROBE)
            peer.shutdown(socket.SHUT_WR)
            reply = peer.recv(8 + len(TB_PROBE), socket.MSG_WAITALL)
        os.chdir(root)
        assert reply[:4] == b'TPI1' and reply[8:] == TB_PROBE
    tmp = root / 'webkit-guest.tmp'
    tmp.write_text(json.dumps({'pid': os.getpid(), 'uid': uid, 'exe': args[0], 'gs': str(gs),
                               'sysroot': str(stage), 'published': sorted(published), 'trust': bool(trust),
                               'gles': 'IOSWINE_GLES_HELPER_SOCK' in env,
                               'audio': 'IOSWINE_AUDIO_SOCK' in env,
                               'vdec': 'IOSWINE_VDEC_SOCK' in env}))
    tmp.replace(root / 'webkit-guest')
    if (root / 'hold-guest').exists():
        signal.pause()
    return 19


def standin_gpu_guest(*args):
    if os.environ.get('IOSWINE_WEBKIT_HELPER') == '1':
        return standin_webkit_guest(args)
    assert not WEBKIT_ENV.intersection(os.environ)
    assert 'IOSWINE_GUEST_UID' not in os.environ and 'TEST_SETUIDGID' not in os.environ
    assert all(os.environ.get(key) == '0' for key in ('JavaScriptCoreUseJIT', 'JSC_useJIT', 'GIGACAGE_ENABLED'))
    assert os.environ.get('IOSWINE_ATT_DEFAULT') == 'denied'
    root = Path.cwd()
    env = os.environ
    (root / 'gpu-guest-trace').write_text(json.dumps([
        env.get(k) for k in ('IOSWINE_TOUCH_TRACE', 'IOSWINE_CA_SCENE_TRACE', 'IOSWINE_DEBUG_TRACE')]))
    assert Path(env['IOSWINE_LSK']).read_bytes() == b'candidate kernel' and Path(env['IOSWINE_TLS']).read_bytes() == b'candidate tls'
    if env.get('IOSWINE_SNAPSHOT') == '1':
        assert args[0] in ('Aidoku.app/Aidoku', 'Feather.app/Feather', 'Yattee.app/Yattee', 'OpenCode.app/OpenCode')
        assert env['IOSWINE_SNAPSHOT_SCALE'] == '2' and env['IOSWINE_NO_ANIM'] == '1'
        assert not ({'IOSWINE_CA_LAYERS', 'IOSWINE_CA_LAYER_OUTPUT', 'IOSWINE_METAL_PLUGIN',
                     'IOSWINE_METAL_HELPER_SOCK', 'IOSWINE_METAL_SCANOUT', 'IOSWINE_SCANOUT_CREDITS',
                     'IOSWINE_CLIPBOARD_BRIDGE', 'IOSWINE_CLIPBOARD_UID', 'IOSWINE_CLIPBOARD_SOCKET'}
                    | PLAYBACK_ENV) & env.keys()
        (root / 'guest-argv').write_text('\n'.join(args) + '\n')
        (root / 'guest-renderer').write_text('\n'.join(
            env.get(k, 'unset') for k in ('IOSWINE_SNAPSHOT', 'IOSWINE_CA_LAYERS', 'IOSWINE_METAL_HELPER_SOCK',
                                          'IOSWINE_SCANOUT_CREDITS', 'IOSWINE_TRUST_SOCK',
                                          'IOSWINE_TRUST_BRIDGE_SOCK', 'IOSWINE_TRUST_LAUNCH')) + '\n')
        (root / 'guest-clipboard').write_text('\n'.join(
            env.get(k, 'unset') for k in ('IOSWINE_CLIPBOARD_BRIDGE', 'IOSWINE_CLIPBOARD_UID',
                                          'IOSWINE_CLIPBOARD_SOCKET')) + '\n')
        (root / 'guest-playback').write_text('\n'.join(
            env.get(k, 'unset') for k in ('IOSWINE_GLES_PLUGIN', 'IOSWINE_GLES_HELPER_SOCK',
                                          'IOSWINE_AUDIO_SOCK', 'IOSWINE_AUDIO_REMOTEIO')) + '\n')
        (root / 'guest-settings').write_text('\n'.join(
            env.get(k, 'unset') for k in ('IOSWINE_SCREEN', 'IOSWINE_RENDERER', 'IOSWINE_SNAPSHOT_SCALE')) + '\n')
        (root / 'guest-trace').write_text('\n'.join(
            env.get(k, 'unset') for k in ('IOSWINE_TOUCH_TRACE', 'IOSWINE_CA_SCENE_TRACE',
                                          'IOSWINE_DEBUG_TRACE')) + '\n')
        (root / 'candidate-cpu-used').write_text(json.dumps([args[0], env['IOSWINE_LSK'], env['IOSWINE_TLS']]))
        if 'IOSWINE_TRUST_SOCK' in env:
            tsock = Path(env['IOSWINE_TRUST_SOCK'])
            assert tsock.is_absolute() and tsock.parent.name.startswith('.iwt.')
            assert 'IOSWINE_TRUST_BRIDGE_SOCK' not in env and 'IOSWINE_TRUST_LAUNCH' not in env
            os.chdir(tsock.parent)
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
                peer.connect(tsock.name)
                peer.sendall(TB_PROBE)
                peer.shutdown(socket.SHUT_WR)
                reply = peer.recv(8 + len(TB_PROBE), socket.MSG_WAITALL)
            os.chdir(root)
            magic, dpid = struct.unpack_from('!4sI', reply, 0)
            assert magic == b'TPI1' and dpid > 1 and reply[8:] == TB_PROBE
            tmp = root / 'trust-guest-running.tmp'
            tmp.write_text(json.dumps([os.getpid(), str(tsock), args[0], dpid]))
            tmp.replace(root / 'trust-guest-running')
        return 19
    sockpath = Path(env['IOSWINE_METAL_HELPER_SOCK'])
    stage = Path(env['IOSWINE_SYSROOT'])
    assert args[0] in ('Aidoku.app/Aidoku', 'Feather.app/Feather', 'Yattee.app/Yattee',
                       'OpenCode.app/OpenCode Mobile', 'Telegram.app/Telegram', 'YouTube.app/YouTube', 'NoWeb.app/NoWeb')
    assert list(args[1:]) == KEYBOARD_ARGS + (MPV_ARGS if (root / 'expect-playback').exists() else [])
    assert [env[k] for k in ('IOSWINE_CA_LAYERS', 'IOSWINE_CA_LAYER_OUTPUT', 'IOSWINE_METAL_PLUGIN',
                             'IOSWINE_METAL_SCANOUT', 'IOSWINE_SURFACE_SOCKET')] == ['1', 'scanout', '1', '0', 'ioswine-surface']
    assert [env[k] for k in ('IOSWINE_SNAPSHOT', 'IOSWINE_CARENDER', 'IOSWINE_NO_ANIM', 'IOSWINE_LIQUID_GLASS')] == ['0'] * 4
    assert SOLARIUM not in env['FEATUREFLAGS_ENABLED'].split(':') and env['FEATUREFLAGS_ENABLED'] == f'Test/B:{PREFS}'
    assert env['FEATUREFLAGS_DISABLED'] == f'Test/A:{SOLARIUM}:{OOP}'
    assert 'IOSWINE_PRESENTER_UID' not in env and 'IOSWINE_SNAPSHOT_PNG' not in env and 'IOSWINE_SCANOUT_CREDITS' not in env
    assert not {'IOSWINE_METAL_CACHE_DIR', 'IOSWINE_VK_PIPELINE_CACHE'} & env.keys()
    bundle_stem = Path(args[0]).parent.stem.lower()
    expected_home = bundle_stem if bundle_stem in ('aidoku', 'yattee', 'feather') else 'bundle-' + bundle_stem
    assert Path(env['HOME']) == root / 'home' / expected_home
    if 'IOSWINE_SCREEN' in env:
        assert env['IOSWINE_SNAPSHOT_SCALE'] == env['IOSWINE_SCREEN'].split('@')[1]
    else:
        assert 'IOSWINE_SNAPSHOT_SCALE' not in env
    (root / 'gpu-guest-settings').write_text(json.dumps([
        env.get(k) for k in ('IOSWINE_SCREEN', 'IOSWINE_RENDERER', 'IOSWINE_SNAPSHOT_SCALE')]))
    assert (stage / BUNDLE).resolve() == stage / BUNDLE
    for name in ('Info.plist', 'IOSwineMetal'):
        assert not (stage / BUNDLE / name).is_symlink() and (stage / BUNDLE / name).read_text() == name
    for name in ('usr/fixture', 'usr/lib/libfixture', 'usr/lib/ioswine/.other', 'System/Test', 'System/Library/Fonts/font',
                 'System/Library/Extensions/Other;test/data'):
        assert (stage / name).samefile(root / 'root' / name)
    assert 'IOSWINE_CLIPBOARD_SOCKET' not in env
    if (root / 'expect-clipboard').exists():
        assert env['IOSWINE_CLIPBOARD_BRIDGE'] == '1' and env['IOSWINE_CLIPBOARD_UID'] == '1012345'
        assert (stage / PASTED).resolve() == stage / PASTED
        assert (stage / PASTED).samefile(Path(env['IOSWINE_LSK']).parent / PASTED)
    else:
        assert 'IOSWINE_CLIPBOARD_BRIDGE' not in env and 'IOSWINE_CLIPBOARD_UID' not in env
        assert (stage / 'usr').is_symlink() and (stage / PASTED).samefile(root / 'root' / PASTED)
    candidate = Path(env['IOSWINE_LSK']).parent
    if (root / 'expect-playback').exists():
        assert args[0] == 'Yattee.app/Yattee' and env['IOSWINE_GLES_PLUGIN'] == env['IOSWINE_AUDIO_REMOTEIO'] == '1'
        for name in ('Info.plist', 'IOSwineGLEngine'):
            entry = stage / GLES_BUNDLE / name
            assert entry.resolve() == entry and entry.samefile(candidate / GLES_BUNDLE / name)
        for kind, key, socktype in [('gles', 'IOSWINE_GLES_HELPER_SOCK', socket.SOCK_STREAM),
                                    ('audio', 'IOSWINE_AUDIO_SOCK', socket.SOCK_SEQPACKET),
                                    ('vdec', 'IOSWINE_VDEC_SOCK', socket.SOCK_STREAM)]:
            if kind == 'vdec' and key not in env:
                continue
            path = Path(env[key])
            assert path.parent.parent == sockpath.parent.parent and path.parent.name == kind
            assert (path.parent.parent / f'{kind}-helper').samefile(candidate / f'android/{kind}-helper')
            os.chdir(path.parent)
            with socket.socket(socket.AF_UNIX, socktype) as peer:
                peer.connect(path.name)
                pid, _, _ = struct.unpack('3i', peer.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
                assert pid == int((root / f'{kind}-pid').read_text())
                assert struct.unpack('3i', peer.recv(12, socket.MSG_WAITALL))[0] == os.getpid()
    elif (root / 'expect-gles').exists():
        assert env['IOSWINE_GLES_PLUGIN'] == '1'
        for name in ('Info.plist', 'IOSwineGLEngine'):
            entry = stage / GLES_BUNDLE / name
            assert entry.resolve() == entry and entry.samefile(candidate / GLES_BUNDLE / name)
        path = Path(env['IOSWINE_GLES_HELPER_SOCK'])
        assert path.parent.parent == sockpath.parent.parent and path.parent.name == 'gles'
        assert (path.parent.parent / 'gles-helper').samefile(candidate / 'android/gles-helper')
        os.chdir(path.parent)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
            peer.connect(path.name)
            pid, _, _ = struct.unpack('3i', peer.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
            assert pid == int((root / 'gles-pid').read_text())
    else:
        assert not {'IOSWINE_GLES_PLUGIN', 'IOSWINE_GLES_HELPER_SOCK'} & env.keys()
        assert (stage / GLES_BUNDLE).is_symlink()  # Original installed resource, no bundle overlay.
    if 'IOSWINE_AUDIO_SOCK' in env:
        assert env['IOSWINE_AUDIO_REMOTEIO'] == '1'
        path = Path(env['IOSWINE_AUDIO_SOCK'])
        assert path.parent.parent == sockpath.parent.parent and path.parent.name == 'audio'
        assert (path.parent.parent / 'audio-helper').samefile(candidate / 'android/audio-helper')
        os.chdir(path.parent)
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as peer:
            peer.connect(path.name)
            pid, _, _ = struct.unpack('3i', peer.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
            assert pid == int((root / 'audio-pid').read_text())
            assert struct.unpack('3i', peer.recv(12, socket.MSG_WAITALL))[0] == os.getpid()
    else:
        assert 'IOSWINE_AUDIO_REMOTEIO' not in env
    if 'IOSWINE_VDEC_SOCK' in env:
        path = Path(env['IOSWINE_VDEC_SOCK'])
        assert path.parent.parent == sockpath.parent.parent and path.parent.name == 'vdec'
        assert (path.parent.parent / 'vdec-helper').samefile(candidate / 'android/vdec-helper')
        os.chdir(path.parent)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
            peer.connect(path.name)
            pid, _, _ = struct.unpack('3i', peer.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
            assert pid == int((root / 'vdec-pid').read_text())
            assert struct.unpack('3i', peer.recv(12, socket.MSG_WAITALL))[0] == os.getpid()
    os.chdir(sockpath.parent)
    # Reconnect, as after a declined session; both HELLOs must reach this run's helper from this guest PID.
    for _ in range(2):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
            peer.connect(sockpath.name)
            peer.sendall(IWM_HELLO)
            assert peer.recv(28, socket.MSG_WAITALL) == struct.pack('<7I', 0x314d5749, 1, 1, 4, 0, 0, os.getpid())
    if 'IOSWINE_TRUST_SOCK' in env:
        tsock = Path(env['IOSWINE_TRUST_SOCK'])
        assert tsock.is_absolute() and tsock.parent.name.startswith('.iwt.')
        os.chdir(tsock.parent)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
            peer.connect(tsock.name)
            peer.sendall(TB_PROBE)
            peer.shutdown(socket.SHUT_WR)
            reply = peer.recv(8 + len(TB_PROBE), socket.MSG_WAITALL)
        assert reply[:4] == b'TPI1' and reply[8:] == TB_PROBE
    os.chdir(root)
    tmp = root / 'guest-running.tmp'
    tmp.write_text(json.dumps([os.getpid(), str(sockpath)]))
    tmp.replace(root / 'guest-running')
    if (root / 'hold-guest').exists():
        signal.pause()
    return 19


def smoke(root):
    launcher = LAUNCH_SH.read_text()
    device_dir = 'DIR=/data/local/tmp/ioswine\n'
    assert device_dir in launcher
    script = root / 'launch.sh'
    script.write_text(launcher.replace(device_dir, f'DIR={shlex.quote(str(root))}\n')
                      .replace('STAGE_OWNER=0\n', f'STAGE_OWNER={os.getuid()}\n'))
    bin_dir = root / 'bin'
    bin_dir.mkdir()
    stub(bin_dir / 'pidof', 'echo pidof >> calls; exit 1')
    stub(bin_dir / 'setenforce', 'echo "setenforce $1" >> calls')
    stub(bin_dir / 'sleep', 'exit 0')
    stub(root / 'ioswine-loader', '''set -e
printf '%s' "$JavaScriptCoreUseJIT:$JSC_useJIT:$GIGACAGE_ENABLED" > guest-jsc
printf '%s\\n' "${IOSWINE_ATT_DEFAULT-unset}" > guest-att
printf '%s\\n' "$@" > guest-argv
printf '%s\\n' "${IOSWINE_SWIFT_CACHE-unset}" > guest-swift-cache
printf '%s\\n' "$IOSWINE_DSC" > guest-dsc
printf '%s\\n' "${IOSWINE_DNSSD_UDS-unset}" "${IOSWINE_NO_DNSSD-unset}" > guest-dnssd
printf '%s\\n' "${IOSWINE_SNAPSHOT-unset}" "${IOSWINE_CA_LAYERS-unset}" "${IOSWINE_METAL_HELPER_SOCK-unset}" "${IOSWINE_SCANOUT_CREDITS-unset}" "${IOSWINE_TRUST_SOCK-unset}" "${IOSWINE_TRUST_BRIDGE_SOCK-unset}" "${IOSWINE_TRUST_LAUNCH-unset}" > guest-renderer
printf '%s\\n' "${IOSWINE_SNAPSHOT_NAV_RECOVERY-unset}" > guest-layout-mode
printf '%s\\n' "${IOSWINE_CLIPBOARD_BRIDGE-unset}" "${IOSWINE_CLIPBOARD_UID-unset}" "${IOSWINE_CLIPBOARD_SOCKET-unset}" > guest-clipboard
printf '%s\\n' "${IOSWINE_GLES_PLUGIN-unset}" "${IOSWINE_GLES_HELPER_SOCK-unset}" "${IOSWINE_AUDIO_SOCK-unset}" "${IOSWINE_AUDIO_REMOTEIO-unset}" > guest-playback
printf '%s\\n' "${IOSWINE_SCREEN-unset}" "${IOSWINE_RENDERER-unset}" "${IOSWINE_SNAPSHOT_SCALE-unset}" > guest-settings
printf '%s\\n' "${IOSWINE_TOUCH_TRACE-unset}" "${IOSWINE_CA_SCENE_TRACE-unset}" "${IOSWINE_DEBUG_TRACE-unset}" > guest-trace
printf '%s\\n' "${FEATUREFLAGS_DISABLED-unset}" "${FEATUREFLAGS_ENABLED-unset}" "${IOSWINE_KEYBOARD_LOCAL_TOUCH-unset}" > guest-flags
printf '%s\\n' "$HOME" "$CFFIXED_USER_HOME" "$TMPDIR" "$IPHONE_SHARED_RESOURCES_DIRECTORY" > captured
if [ -f "$HOME/Documents/from host.bin" ]; then
    set -C
    { printf '%s\\n' "$1"; cat "$HOME/Documents/from host.bin"; } > "$HOME/Documents/from guest.bin"
fi
exit 19''')

    def run(args, expected_rc, **extra):
        result = subprocess.run([PHONE_SH, script, *args], cwd=bin_dir, text=True,
                                capture_output=True, env={'PATH': f'{bin_dir}:{os.defpath}', **extra}, timeout=5)
        assert result.returncode == expected_rc, (args, result)
        if expected_rc == 19:
            assert (root / 'guest-jsc').read_text() == '0:0:0'
        return result.stderr

    log = root / 'last-run.log'
    log.write_text('previous run')
    for args in ([''], ['../Aidoku.app'], ['aidoku', 'feather']):
        assert 'usage:' in run(args, 2)
    for name in ('Aidoku', 'Yattee', 'Feather'):
        args = [] if name == 'Aidoku' else [name.lower()]
        bundle = root / f'{name}.app'
        assert str(bundle) in run(args, 1)
        bundle.mkdir()
        (bundle / 'Info.plist').touch()
        assert str(bundle / name) in run(args, 1)
        (bundle / name).touch()
    assert log.read_text() == 'previous run'
    for side_effect in ('home', 'runs', 'calls', 'captured'):
        assert not (root / side_effect).exists(), side_effect

    exe = 'Aidoku.app/Aidoku'
    run([], 19, IOSWINE_LOCAL_KEYBOARD='0', IOSWINE_SWIFT_CACHE='0')
    check_guest(root, [exe], SOLARIUM, 'unset', 'unset')
    assert (root / 'guest-att').read_text().strip() == 'denied'
    assert (root / 'guest-swift-cache').read_text().strip() == '0'
    assert (root / 'guest-dnssd').read_text().splitlines() == ['unset', 'unset']
    cache = root / 'dsc' / 'dyld_shared_cache_arm64e'
    assert (root / 'guest-dsc').read_text().strip() == str(cache)
    prepared = cache.parent / 'ioswine-plain-v1' / cache.name
    prepared.parent.mkdir(parents=True)
    prepared.parent.chmod(0o755)
    cache.touch()
    prepared.hardlink_to(cache)
    run([], 19)
    assert (root / 'guest-dsc').read_text().strip() == str(prepared)
    # A replaced extraction does not inherit the previous cache's selection.
    cache.unlink()
    cache.touch()
    run([], 19)
    assert (root / 'guest-dsc').read_text().strip() == str(cache)
    prepared.unlink()
    prepared.parent.rmdir()
    cache.unlink()
    cache.parent.rmdir()
    run([], 19, IOSWINE_ATT_DEFAULT='prompt')
    assert (root / 'guest-att').read_text().strip() == 'prompt'
    run([], 19, IOSWINE_DNSSD_UDS='0', IOSWINE_NO_DNSSD='1')
    assert (root / 'guest-dnssd').read_text().splitlines() == ['0', '1']
    assert (root / 'guest-trace').read_text().splitlines() == ['unset', 'unset', 'unset']
    run([], 19, IOSWINE_DEBUG_TRACE='1')
    assert (root / 'guest-trace').read_text().splitlines() == ['1', '1', 'unset']
    run([], 19, IOSWINE_TOUCH_TRACE='1')
    assert (root / 'guest-trace').read_text().splitlines() == ['1', 'unset', 'unset']
    run([], 19, IOSWINE_DEBUG_TRACE='1', IOSWINE_TOUCH_TRACE='0')
    assert (root / 'guest-trace').read_text().splitlines() == ['unset', '1', 'unset']
    run([], 19, IOSWINE_LIQUID_GLASS='1', IOSWINE_KEYBOARD_LOCAL_TOUCH='0')
    check_guest(root, [exe, *KEYBOARD_ARGS], OOP, f'{SOLARIUM}:{PREFS}', '0')
    run([], 19, FEATUREFLAGS_DISABLED='Test/A', FEATUREFLAGS_ENABLED=PREFS)
    check_guest(root, [exe, *KEYBOARD_ARGS], f'Test/A:{OOP}', PREFS, '1')

    for args, name in (([], 'Aidoku'), (['feather'], 'Feather'), (['yattee'], 'Yattee')):
        home = root / 'home' / name.lower()
        run(args, 19)  # The loader's exit status is forwarded to the presenter.
        assert (root / 'guest-swift-cache').read_text().strip() == '1'
        assert (root / 'guest-layout-mode').read_text().strip() == {
            'Aidoku': '1', 'Feather': 'sheet', 'Yattee': 'unset'}[name]
        check_guest(root, [f'{name}.app/{name}', *KEYBOARD_ARGS], f'{SOLARIUM}:{OOP}', PREFS, '1')
        assert (root / 'captured').read_text().splitlines() == [
            str(home), str(home), f'{home}/tmp/', f'{home}/Library/SharedResources']
        for directory in ('tmp', 'Documents', 'Library/Application Support', 'Library/Caches',
                          'Library/Preferences', 'Library/SharedResources'):
            assert (home / directory).is_dir(), home / directory
        incoming = home / 'Documents/from host.bin'
        assert not incoming.exists()
        incoming.write_bytes(name.encode() + b'\x00\r\n\xff')

    # Same two leaf names in every home. Each relaunch must observe its own
    # bytes and put the guest-created reply in that same persisted Documents.
    for name in ('Aidoku', 'Yattee', 'Feather'):
        documents = root / 'home' / name.lower() / 'Documents'
        reply = documents / 'from guest.bin'
        assert not reply.exists()
        run([name.lower()], 19)
        payload = name.encode() + b'\x00\r\n\xff'
        assert (documents / 'from host.bin').read_bytes() == payload
        assert reply.read_bytes() == f'{name}.app/{name}\n'.encode() + payload


def stage_candidate(root):
    repo = root / 'builder'
    for directory in ('tools', 'gpu/metal-helper', 'gpu/gles-helper', 'android/surface/src/server', 'build/surface',
                      'build/android', 'build/gles-helper', 'build/gles-plugin/IOSwineGLEngine.bundle', 'build/guest-pasteboard',
                      'build/tools', 'build/guest/webkit',
                      'build/dsc', 'build/080-turnip', 'build/metal-plugin/IOSwineMetal.bundle', 'build/trust-bridge'):
        (repo / directory).mkdir(parents=True)
    shutil.copy(REPO / 'tools/release.sh', repo / 'tools/release.sh')
    shutil.copy(LAUNCH_SH, repo / 'tools/launch.sh')
    host_tool(repo / 'tools/dev.sh', 'standin-dev')
    stub(repo / 'tools/check_lsk.sh', 'printf "%s\\n" "$1" >> build/lsk-checked')
    stub(root / 'bin/make', '''case "$*" in
    "-j2 loader lsk tls-sites metal-plugin gles-plugin audio-helper vdec-helper clipboard-runtime build/ioswine-trust-broker-android"|\
    "-j16 loader lsk tls-sites metal-plugin gles-plugin audio-helper vdec-helper clipboard-runtime build/ioswine-trust-broker-android") ;;
    "-j2 -f Makefile -f tests/apps/NetProbe/trust-bridge/bridge.mk build/trust-bridge/daemon.dylib"|\
    "-j16 -f Makefile -f tests/apps/NetProbe/trust-bridge/bridge.mk build/trust-bridge/daemon.dylib") ;;
    "-j2 build/ioswine-trust-broker-android"|"-j16 build/ioswine-trust-broker-android") ;;
    "-j2 -f guest/webkit/webkit.mk webkit-helper build/guest/webkit/webkit_bridge.dylib"|\
    "-j16 -f guest/webkit/webkit.mk webkit-helper build/guest/webkit/webkit_bridge.dylib") ;;
    *) echo "unexpected make args: $*" >&2; exit 1 ;;
esac
if [ -x /usr/bin/clang ]; then [ "${HOST_CLANG:-}" = /usr/bin/clang ] || exit 1; fi''')
    stub(repo / 'gpu/metal-helper/build.sh', '[ "$1" = --android ]')
    stub(repo / 'gpu/gles-helper/build.sh', '[ "$1" = --android ]')
    stub(repo / 'android/surface/src/server/package.sh', '''set -eu
[ "$1" = apk ] && [ "$SURFACE_SCANOUT" = 1 ] && [ -f "$SURFACE_KEYSTORE" ] || exit 1
printf '%s %s %s\\n' "$SURFACE_SCANOUT" "${SURFACE_SCANOUT_TWO_CREDITS-unset}" "${SURFACE_SCANOUT_TIMING-unset}" > apk-flags
mkdir -p "$SURFACE_OUT_DIR" && echo scanout > "$SURFACE_OUT_DIR/ioswine-surface.apk"''')
    host_tool(repo / 'build/ioswine-loader', 'standin-gpu-guest')
    host_tool(repo / 'build/metal-helper-android', 'standin-helper')
    host_tool(repo / 'build/gles-helper/gles-helper-android', 'standin-playback-helper gles')
    host_tool(repo / 'build/android/audio_helper', 'standin-playback-helper audio')
    host_tool(repo / 'build/android/vdec_helper', 'standin-playback-helper vdec')
    host_tool(repo / 'build/ioswine-trust-broker-android', 'standin-trust-broker candidate')
    for name, data in [('libsystem_kernel.dylib', b'candidate kernel'), ('dsc/tls_sites.bin', b'candidate tls'),
                       ('guest-pasteboard/pasted.dylib', b'packaged clipboard runtime'),
                       ('tools/WebKitHelper', b'packaged webkit helper'),
                       ('guest/webkit/webkit_bridge.dylib', b'packaged webkit bridge'),
                       ('trust-bridge/daemon.dylib', b'candidate daemon-lsk'),
                       ('080-turnip/turnip-ad07xx-080.so', b'Turnip HAL'), ('surface/debug.keystore', b'key')]:
        (repo / 'build' / name).write_bytes(data)
    for name in ('Info.plist', 'IOSwineMetal'):
        (repo / 'build/metal-plugin/IOSwineMetal.bundle' / name).write_text(name)
    for name in ('Info.plist', 'IOSwineGLEngine'):
        (repo / 'build/gles-plugin/IOSwineGLEngine.bundle' / name).write_text(name)

    def run_release(*cli, rc=0, **extra):
        proc = subprocess.run(['bash', repo / 'tools/release.sh', *cli], cwd=repo,
                              env={'PATH': f'{root}/bin:{os.defpath}', 'FAKE_DEVICE': str(root), **extra},
                              capture_output=True, text=True, timeout=15)
        assert proc.returncode == rc, (cli, proc)
        return proc

    def stage(rc=0, **extra):
        proc = run_release('--stage-classic-gpu', rc=rc, **extra)
        assert not list((root / 'classic-gpu').glob('.incoming-*')) and not list(root.glob('classic-gpu-*'))
        return proc

    # Host dry-run verifies manifest + tarball with zero device interaction.
    (repo / 'build/lsk-checked').unlink(missing_ok=True)
    dry = run_release('--stage-classic-gpu', '--dry-run', FORBID_DEV='1')
    assert 'Dry-run classic GPU candidate ' in dry.stdout and not (root / 'classic-gpu').exists()
    assert (repo / 'apk-flags').read_text().strip() == '1 1 1'
    assert (repo / 'build/lsk-checked').read_text().splitlines() == [
        'build/libsystem_kernel.dylib', 'build/trust-bridge/daemon.dylib']
    run_release('--stage-classic-gpu', '--dry-run', FORBID_DEV='1',
                SURFACE_SCANOUT_TWO_CREDITS='0', SURFACE_SCANOUT_TIMING='0')
    assert (repo / 'apk-flags').read_text().strip() == '1 0 0'
    run_release('--stage-classic-gpu', '--dry-run', rc=2, FORBID_DEV='1', SURFACE_SCANOUT_TWO_CREDITS='yes')
    run_release('--stage-classic-gpu', '--dry-run', rc=1, FORBID_DEV='1', SURFACE_KEYSTORE=str(repo / 'no-such.keystore'))
    run_release('--bogus', rc=2, FORBID_DEV='1')

    stage(rc=1, BAD_UPLOAD='1')
    assert not list((root / 'classic-gpu').iterdir())
    stage()
    stage()  # idempotent; prior candidate remains intact
    candidate, = (root / 'classic-gpu').iterdir()
    assert len(candidate.name) == 64 and (candidate / 'launch.sh').read_bytes() == LAUNCH_SH.read_bytes()
    assert stat.S_IMODE((candidate / 'SHA256SUMS').stat().st_mode) == 0o400
    sums = (candidate / 'SHA256SUMS').read_text().splitlines()
    expected_files = {**CORE_CANDIDATE_FILES, **PLAYBACK_FILES, PASTED: 0o500, **TRUST_CANDIDATE_FILES, **WEBKIT_FILES}
    assert len(sums) == len(expected_files), sums
    for file, mode in expected_files.items():
        assert stat.S_IMODE((candidate / file).stat().st_mode) == mode, (file, oct(stat.S_IMODE((candidate / file).stat().st_mode)))
        assert f'{hashlib.sha256((candidate / file).read_bytes()).hexdigest()}  {file}' in sums
    actual_files = {p.relative_to(candidate) for p in candidate.rglob('*') if p.is_file() and p.name != 'SHA256SUMS'}
    assert actual_files == set(expected_files)
    return candidate


def gpu_smoke(root):
    candidate = stage_candidate(root)
    selected = candidate.parent / 'selected'
    bin_dir = root / 'bin'
    script = root / 'launch.sh'
    text = script.read_text().replace('BB=/data/adb/ksu/bin/busybox', 'BB="$DIR/bin/busybox"')
    text = text.replace('CMD=/system/bin/cmd', 'CMD="$DIR/bin/cmd"').replace('STAGE_OWNER=0', f'STAGE_OWNER={os.getuid()}')
    # setuidgid/chown are stand-ins; keep real stat and mode/link checks.
    text = text.replace('= "$presenter_uid:$presenter_uid:', f'= "{os.getuid()}:{os.getgid()}:')
    script.write_text(text.replace('export PATH=/system/bin', f'export PATH={shlex.quote(str(bin_dir) + ":" + os.defpath)}'))
    # No host UID transition. Check that the *only* requested credentials come from package manager.
    stub(bin_dir / 'busybox', '''case "$1" in
    flock) shift; exec /usr/bin/flock "$@" ;;
    awk) shift; exec /usr/bin/awk "$@" ;;
    timeout) shift; exec /usr/bin/timeout "$@" ;;
    setuidgid) [ "$2" = 1012345:1012345 ] || exit 10; export TEST_SETUIDGID="$2"; shift 2; exec "$@" ;;
    *) exit 10 ;;
esac''')
    stub(bin_dir / 'chown', '[ "$1" = 1012345:1012345 ] && [ -d "$2" ]')
    stub(bin_dir / 'chgrp', '[ "$1" = 1012345 ] && [ -d "$2" ]')
    stub(bin_dir / 'cmd', '''if [ "$*" = 'activity get-current-user' ] && [ -n "$CHECK_OVERLAP" ]; then
        while [ ! -f "$CHECK_OVERLAP/hashing" ]; do /bin/sleep .01; done
        touch "$CHECK_OVERLAP/queried"
    fi
    case "$*" in
    'activity get-current-user') echo 10;;
    'package list packages -U --user 10 org.ioswine.surface') cat pm-record;;
    'package path --user 10 org.ioswine.surface') printf 'package:%s/installed/base.apk\\n' "$PWD";;
    *) exit 10;;
esac''')
    stub(bin_dir / 'sleep', 'case "$1" in 1) exit 0;; .05) exec /bin/sleep .02;; *) exec /bin/sleep "$1";; esac')
    installed = root / 'installed/base.apk'
    installed.parent.mkdir()
    shutil.copy(candidate / 'android/ioswine-surface.apk', installed)
    installed.chmod(0o600)
    valid_uid = 'package:org.ioswine.surface uid:1012345\npackage:org.ioswine.surface.other uid:1012346\n'
    records = root / 'pm-record'
    records.write_text(valid_uid)
    for name in ('dsc/dyld_shared_cache_arm64e', 'root/usr/fixture', 'root/System/Test', 'root/System/Library/Fonts/font',
                 'root/usr/lib/libfixture', 'root/usr/lib/ioswine/.other', f'root/{PASTED}',
                 f'root/{BUNDLE}/IOSwineMetal', f'root/{GLES_BUNDLE}/IOSwineGLEngine', 'root/System/Library/Extensions/Other;test/data'):
        f = root / name
        f.parent.mkdir(parents=True, exist_ok=True)
        f.write_text('old data')
    (root / 'helper-mode').write_text('serve')
    env = {'PATH': f'{bin_dir}:{os.defpath}', 'IOSWINE_PRESENTER_UID': '0', 'IOSWINE_METAL_HELPER_SOCK': '/bad', 'IOSWINE_CA_LAYERS': '1',
           'IOSWINE_CLIPBOARD_UID': '0', 'IOSWINE_CLIPBOARD_SOCKET': '@spoof',
           'IOSWINE_WEBKIT_HELPER': '1', 'IOSWINE_WEBKIT_CHILD_FD': '3', 'IOSWINE_WEBKIT_HELPER_BIN': '/bad', 'IOSWINE_LOADER': '/bad',
           'IOSWINE_CA_LAYER_OUTPUT': 'readback', 'IOSWINE_SCANOUT_SOCKET': 'other', 'IOSWINE_VULKAN_HAL': '/bad',
           'IOSWINE_METAL_CACHE_DIR': '/bad', 'IOSWINE_VK_PIPELINE_CACHE': '/bad', 'IOSWINE_LIQUID_GLASS': '1', 'FEATUREFLAGS_DISABLED': 'Test/A',
           'FEATUREFLAGS_ENABLED': f'{SOLARIUM}:Test/B:{SOLARIUM}:{SOLARIUM}', **dict.fromkeys(PLAYBACK_ENV, '/bad'),
           # The AAudio/MediaCodec helpers ship default OFF; these checks exercise them explicitly.
           'IOSWINE_AUDIO': 'auto', 'IOSWINE_VDEC': 'auto'}

    def start(app='feather', **extra):
        return subprocess.Popen([PHONE_SH, script, app], env={**env, **extra}, cwd=root, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def play():
        return start('yattee', IOSWINE_YATTEE_PLAYBACK='1')

    def playback_pids():
        return [int((root / f'{kind}-pid').read_text()) for kind in ('helper', 'gles', 'audio', 'vdec')]

    def finish(proc, rc):
        out, err = proc.communicate(timeout=15)
        assert proc.returncode == rc, (proc.returncode, out, err, (root / 'last-run.log').read_text())
        return err

    def enable(release=candidate):
        selected.write_text(release.name + '\n')
        selected.chmod(0o600)

    def wait_file(name, proc):
        deadline = time.monotonic() + 12
        while not (root / name).is_file():
            assert time.monotonic() < deadline and proc.poll() is None, (name, (root / 'last-run.log').read_text())
            time.sleep(.01)

    def clean(*pids):
        assert not list(root.glob('.iwm.*'))
        assert not any(Path(f'/proc/{p}').exists() for p in pids)
        assert (root / 'root' / BUNDLE / 'IOSwineMetal').read_text() == 'old data'
        assert (root / 'root' / GLES_BUNDLE / 'IOSwineGLEngine').read_text() == 'old data'
        assert (root / 'home/feather/Documents/from host.bin').read_bytes() == b'Feather\x00\r\n\xff'

    # Opt-out: staging alone (even with hostile backend variables) runs the classic loader.
    # Its Documents fixture uses noclobber, so remove only the reply our earlier test created.
    (root / 'home/feather/Documents/from guest.bin').unlink()
    finish(start(IOSWINE_SCANOUT_CREDITS='2', IOSWINE_TRUST_SOCK='/bad',
                 IOSWINE_TRUST_BRIDGE_SOCK='/bad', IOSWINE_TRUST_LAUNCH='declare'), 19)
    assert not (root / 'helper-pid').exists()
    assert (root / 'guest-renderer').read_text().splitlines() == ['1', 'unset', 'unset', 'unset', 'unset', 'unset', 'unset']
    assert (root / 'guest-playback').read_text().splitlines() == ['unset'] * 4
    assert 'requires a selected classic GPU candidate' in finish(start('yattee', IOSWINE_YATTEE_PLAYBACK='1'), 1)
    enable()
    log = (root / 'last-run.log').read_bytes()
    calls = (root / 'calls').read_bytes()
    for bad_setting in ('true', '01', '1;touch INJECTION'):
        assert 'invalid IOSWINE_YATTEE_PLAYBACK' in finish(start('yattee', IOSWINE_YATTEE_PLAYBACK=bad_setting), 1)
    for bad_credits in ('0', '3', 'yes', '2;touch INJECTION'):
        assert 'invalid IOSWINE_SCANOUT_CREDITS' in finish(start(IOSWINE_SCANOUT_CREDITS=bad_credits), 1)
        assert not (root / 'INJECTION').exists()
    selected.write_text('$(touch INJECTION)' + 'x'*46 + '\n')
    assert 'invalid GPU selector' in finish(start(), 1) and not (root / 'INJECTION').exists()
    enable()
    for bad in ('', 'package:org.ioswine.surface.other uid:1012345', valid_uid + valid_uid,
                'package:org.ioswine.surface uid:12345', 'package:org.ioswine.surface uid:0',
                'package:org.ioswine.surface uid:1012345;touch INJECTION'):
        records.write_text(bad)
        err = finish(start(), 1)
        assert 'presenter UID' in err, (bad, err)
    records.write_text(valid_uid)
    installed.write_text('old classic APK')
    # Neither the query nor the manifest check can finish if they are serial.
    # No optional payload or selected APK may be hashed independently.
    stub(bin_dir / 'sha256sum', '''if [ -n "$CHECK_OVERLAP" ]; then
        case "$1" in
            -c) echo pass >> "$CHECK_OVERLAP/hashing"
                timeout 5 sh -c 'while [ ! -f "$CHECK_OVERLAP/queried" ]; do sleep .01; done' || exit 1 ;;
            */installed/base.apk) echo pass >> "$CHECK_OVERLAP/apk-hashes" ;;
            */SHA256SUMS) ;;
            *) exit 1 ;;
        esac
    fi
    exec /usr/bin/sha256sum "$@"''')
    assert 'selected scanout APK' in finish(start('yattee', IOSWINE_YATTEE_PLAYBACK='1', CHECK_OVERLAP=str(root)), 1)
    assert (root / 'queried').exists() and (root / 'hashing').read_text() == 'pass\n'
    assert (root / 'apk-hashes').read_text() == 'pass\n'
    installed.write_bytes((candidate / 'android/ioswine-surface.apk').read_bytes())
    for leaf, mode in WEBKIT_FILES.items():
        artifact = candidate / leaf
        original = artifact.read_bytes()
        artifact.chmod(0o600)
        artifact.write_bytes(b'wrong bytes')
        artifact.chmod(mode)
        assert 'checksum mismatch' in finish(start(), 1)
        artifact.chmod(0o600)
        artifact.write_bytes(original)
        artifact.chmod(mode)
    target = candidate / BUNDLE / 'IOSwineMetal'
    target.rename(target.with_suffix('.original'))
    target.symlink_to(target.with_suffix('.original'))
    assert 'invalid GPU candidate' in finish(start(), 1)
    target.unlink(); target.with_suffix('.original').rename(target)
    target.chmod(0o700); target.write_text('wrong bytes')
    assert 'checksum mismatch' in finish(start(), 1)
    target.write_text('IOSwineMetal'); target.chmod(0o500)
    # Core file writable by group/other or omitted from a recomputed manifest must fail closed.
    lsk = candidate / 'libsystem_kernel.dylib'
    lsk.chmod(0o666)
    assert 'unprotected GPU candidate file: libsystem_kernel.dylib' in finish(start(), 1)
    lsk.chmod(0o400)
    omitted_sums = ''.join(line for line in (candidate / 'SHA256SUMS').read_text().splitlines(keepends=True)
                           if line.split()[1] != 'libsystem_kernel.dylib')
    omitted = candidate.parent / hashlib.sha256(omitted_sums.encode()).hexdigest()
    shutil.copytree(candidate, omitted)
    omitted.chmod(0o700)
    (omitted / 'SHA256SUMS').chmod(0o600)
    (omitted / 'SHA256SUMS').write_text(omitted_sums)
    (omitted / 'SHA256SUMS').chmod(0o400)
    enable(omitted)
    assert 'unverified GPU candidate file: libsystem_kernel.dylib' in finish(start(), 1)
    enable()
    shutil.rmtree(omitted)
    assert (root / 'calls').read_bytes() == calls and (root / 'last-run.log').read_bytes() == log
    clean()

    # A non-launcher loader (e.g. an isolated probe) is never terminated by a GPU launch.
    pidof = bin_dir / 'pidof'
    original_pidof = pidof.read_bytes()
    with subprocess.Popen(['/bin/sleep', '10']) as other:
        try:
            stub(pidof, f'echo {other.pid}')
            assert 'already running' in finish(start(), 1) and other.poll() is None
            assert (root / 'last-run.log').read_bytes() == log
        finally:
            other.terminate()
            pidof.write_bytes(original_pidof)

    sockpaths = set()
    for credits_env, expected_credits in (({}, '2'), ({'IOSWINE_SCANOUT_CREDITS': '1'}, '1')):
        finish(start(**credits_env), 19)
        guest, sockpath = json.loads((root / 'guest-running').read_text())
        sockpaths.add(sockpath)
        assert (root / 'helper-credits').read_text() == expected_credits
        assert f'credits={expected_credits}' in (root / 'last-run.log').read_text()
        clean(guest, int((root / 'helper-pid').read_text()))
    assert len(sockpaths) == 2 and 'scanout requested' in (root / 'last-run.log').read_text()

    # A launcher SIGKILLed before its EXIT trap left session trees and an
    # orphan helper behind. The next exclusive GPU launch kills only that
    # orphan and removes only matching trees; a link is never followed.
    stale_helper = root / '.iwm.Stale123/helper'
    stale_helper.parent.mkdir()
    shutil.copyfile('/bin/sleep', stale_helper)
    stale_helper.chmod(0o755)
    stale_trust = root / '.iwt.OldTrust/daemon'
    (stale_trust / 'private/var').mkdir(parents=True)
    stale_trust.chmod(0o555)
    keep = root / 'keep-outside'
    keep.mkdir()
    (keep / 'data').write_text('keep')
    (root / '.iwg.LinkLink').symlink_to(keep)
    (root / '.iwm.short').mkdir()
    bystander_exe = root / 'not-a-session/helper'
    bystander_exe.parent.mkdir()
    shutil.copyfile('/bin/sleep', bystander_exe)
    bystander_exe.chmod(0o755)
    with subprocess.Popen([stale_helper, '30']) as orphan, subprocess.Popen([bystander_exe, '30']) as bystander:
        try:
            finish(start(), 19)
            assert orphan.wait(timeout=5) == -signal.SIGKILL
            assert bystander.poll() is None
        finally:
            for proc in (orphan, bystander):
                if proc.poll() is None:
                    proc.kill()
    log_text = (root / 'last-run.log').read_text()
    assert f'stale session: killed orphan pids {orphan.pid}; stale session: removed .iwm.Stale123 .iwt.OldTrust\n' in log_text
    assert not stale_helper.parent.exists() and not stale_trust.parent.exists()
    assert (root / '.iwg.LinkLink').is_symlink() and (keep / 'data').read_text() == 'keep'
    assert (root / '.iwm.short').is_dir()
    (root / '.iwg.LinkLink').unlink()
    (root / '.iwm.short').rmdir()
    shutil.rmtree(keep)
    shutil.rmtree(bystander_exe.parent)
    clean(int((root / 'helper-pid').read_text()))
    # Nothing stale: no sweep note.
    finish(start(), 19)
    assert 'stale session' not in (root / 'last-run.log').read_text()
    clean(int((root / 'helper-pid').read_text()))
    cache_dir = candidate.parent / f'vk-cache-{candidate.name}-1012345'
    pipeline = cache_dir / 'pipeline.vkcache'
    assert pipeline.is_file()
    pipeline.chmod(0o644)
    assert 'unprotected Metal cache' in finish(start(), 1)
    pipeline.unlink()
    pipeline.symlink_to(root / 'missing-cache-target')
    assert 'unprotected Metal cache' in finish(start(), 1)
    pipeline.unlink()
    cache_dir.rmdir()
    cache_dir.symlink_to(root)
    assert 'unprotected Metal cache' in finish(start(), 1)
    cache_dir.unlink()

    # An older complete release still launches Yattee normally. A playback request
    # cannot trust extra files simply copied next to that release's original manifest.
    legacy_sums = ''.join(line for line in (candidate / 'SHA256SUMS').read_text().splitlines(keepends=True)
                          if Path(line.split()[1]) not in (*PLAYBACK_FILES, PASTED, *TRUST_CANDIDATE_FILES, *WEBKIT_FILES))
    legacy = candidate.parent / hashlib.sha256(legacy_sums.encode()).hexdigest()
    shutil.copytree(candidate, legacy, ignore=shutil.ignore_patterns(
        GLES_BUNDLE.name, 'gles-helper', 'audio-helper', 'vdec-helper', PASTED.name, 'trust-broker', 'trustd', *(p.name for p in WEBKIT_FILES)))
    legacy.chmod(0o700)
    (legacy / 'SHA256SUMS').chmod(0o600)
    (legacy / 'SHA256SUMS').write_text(legacy_sums)
    (legacy / 'SHA256SUMS').chmod(0o400)
    # Safe candidate switching & rollback: two candidates + rollback dir + all three app homes stay intact.
    rollback_marker = root / 'rollback-081/marker'
    rollback_marker.parent.mkdir(exist_ok=True)
    rollback_marker.write_text('keep-rollback')
    enable(legacy)
    finish(start('yattee'), 19)
    assert rollback_marker.read_text() == 'keep-rollback'
    for app_name in ('Aidoku', 'Yattee', 'Feather'):
        assert (root / 'home' / app_name.lower() / 'Documents/from host.bin').read_bytes() == app_name.encode() + b'\x00\r\n\xff'
    previous_log = (root / 'last-run.log').read_bytes()
    assert 'missing or unprotected Clipboard Sync file' in finish(start(IOSWINE_CLIPBOARD_BRIDGE='1'), 1)
    shutil.copy2(candidate / PASTED, legacy / PASTED)
    assert 'unverified Clipboard Sync file' in finish(start(IOSWINE_CLIPBOARD_BRIDGE='1'), 1)
    assert 'missing or unprotected' in finish(play(), 1)
    shutil.copytree(candidate / GLES_BUNDLE, legacy / GLES_BUNDLE)
    assert 'unverified Yattee playback file' in finish(play(), 1)
    assert (root / 'last-run.log').read_bytes() == previous_log
    enable()
    assert candidate.is_dir() and legacy.is_dir()
    finish(start('feather'), 19)  # Rollback/switch back to full candidate succeeds cleanly.
    assert rollback_marker.read_text() == 'keep-rollback'
    previous_log = (root / 'last-run.log').read_bytes()
    legacy.rename(root / 'legacy-candidate')
    pasted = candidate / PASTED
    pasted.rename(pasted.with_suffix('.original'))
    pasted.symlink_to(pasted.with_suffix('.original'))  # valid bytes via an untrusted link don't qualify
    assert 'missing or unprotected Clipboard Sync file' in finish(start(IOSWINE_CLIPBOARD_BRIDGE='1'), 1)
    pasted.unlink(); pasted.with_suffix('.original').rename(pasted)
    audio = candidate / 'android/audio-helper'
    audio.chmod(0o755)
    assert 'missing or unprotected' in finish(play(), 1)
    assert 'missing or unprotected AAudio file' in finish(start(), 1)
    audio.chmod(0o555)
    vdec = candidate / 'android/vdec-helper'
    vdec.chmod(0o755)
    assert 'missing or unprotected MediaCodec file' in finish(start(), 1)
    vdec.chmod(0o555)
    gles_dir = candidate / GLES_BUNDLE
    gles_dir.rename(gles_dir.with_suffix('.original'))
    gles_dir.symlink_to(gles_dir.with_suffix('.original'))
    assert 'missing or unprotected' in finish(play(), 1)
    gles_dir.unlink(); gles_dir.with_suffix('.original').rename(gles_dir)
    assert (root / 'last-run.log').read_bytes() == previous_log
    finish(start(IOSWINE_YATTEE_PLAYBACK='1'), 19)  # Persistent setting has no effect on another app's GLES.
    assert not (root / 'gles-pid').exists()
    assert (root / 'audio-pid').exists() and (root / 'vdec-pid').exists()

    (root / 'expect-playback').touch()
    (root / 'gles-mode').write_text('serve')
    (root / 'audio-mode').write_text('serve')
    (root / 'vdec-mode').write_text('serve')

    # Guest and four distinct native processes; each launch gets fresh sockets.
    playback_runs = set()
    for _ in range(2):
        finish(play(), 19)
        guest, sockpath = json.loads((root / 'guest-running').read_text())
        playback_runs.add(Path(sockpath).parent.parent)
        pids = playback_pids()
        assert len({guest, *pids}) == 5
        log_text = (root / 'last-run.log').read_text()
        assert 'Yattee playback helpers ready' in log_text and 'MediaCodec helper ready' in log_text
        clean(guest, *pids)
    assert len(playback_runs) == 2
    for kind, mode, label in [('gles', 'exit', 'GLES'), ('audio', 'stall', 'AAudio'), ('vdec', 'exit', 'MediaCodec')]:
        (root / 'guest-running').unlink(missing_ok=True)
        (root / f'{kind}-mode').write_text(mode)
        assert f'{label} helper did not start' in finish(play(), 1)
        assert not (root / 'guest-running').exists()
        clean(*(int((root / f'{k}-pid').read_text()) for k in ('helper', 'gles', 'audio', 'vdec') if (root / f'{k}-pid').exists()))
        (root / f'{kind}-mode').write_text('serve')

    (root / 'hold-guest').touch()
    for victim, rc in [('gles', 1), ('audio', 1), ('vdec', 1), ('guest', 143), ('launcher', -9)]:
        (root / 'guest-running').unlink(missing_ok=True)
        p = play()
        wait_file('guest-running', p)
        guest, _ = json.loads((root / 'guest-running').read_text())
        metal, gles, audio_pid, vdec_pid = playback_pids()
        assert 'another GPU launch' in finish(start(), 1)
        target = {'gles': gles, 'audio': audio_pid, 'vdec': vdec_pid, 'guest': guest, 'launcher': p.pid}[victim]
        os.kill(target, signal.SIGTERM if victim == 'guest' else signal.SIGKILL)
        finish(p, rc)
        if victim in ('gles', 'audio', 'vdec'):
            name = {'gles': 'GLES', 'audio': 'AAudio', 'vdec': 'MediaCodec'}[victim]
            assert f'{name} helper exited' in (root / 'last-run.log').read_text()
        clean(guest, metal, gles, audio_pid, vdec_pid)
    (root / 'hold-guest').unlink()
    (root / 'expect-playback').unlink()
    finish(start('yattee', IOSWINE_YATTEE_PLAYBACK='0'), 19)

    # Opt-in/opt-out validation for GLES, AAudio and MediaCodec; unknown values fail closed.
    assert 'invalid IOSWINE_GLES' in finish(start(IOSWINE_GLES='yes'), 1)
    assert 'invalid IOSWINE_AUDIO' in finish(start(IOSWINE_AUDIO='yes'), 1)
    assert 'invalid IOSWINE_VDEC' in finish(start(IOSWINE_VDEC='yes'), 1)
    for kind in ('gles', 'audio', 'vdec'):
        (root / f'{kind}-pid').unlink(missing_ok=True)
    finish(start(IOSWINE_GLES='0', IOSWINE_AUDIO='0', IOSWINE_VDEC='0'), 19)
    assert not any((root / f'{kind}-pid').exists() for kind in ('gles', 'audio', 'vdec'))
    finish(start(IOSWINE_GLES='auto'), 19)  # auto selects GLES for Telegram.app only; AAudio+MediaCodec auto-enable.
    assert not (root / 'gles-pid').exists() and (root / 'audio-pid').exists() and (root / 'vdec-pid').exists()
    for kind in ('gles', 'audio', 'vdec'):
        (root / f'{kind}-pid').unlink(missing_ok=True)
    (root / 'expect-gles').touch()
    finish(start(IOSWINE_GLES='1', IOSWINE_AUDIO='0', IOSWINE_VDEC='0'), 19)
    guest, _ = json.loads((root / 'guest-running').read_text())
    assert 'GLES helper ready' in (root / 'last-run.log').read_text()
    assert not (root / 'audio-pid').exists() and not (root / 'vdec-pid').exists()
    clean(guest, int((root / 'helper-pid').read_text()), int((root / 'gles-pid').read_text()))
    (root / 'expect-gles').unlink()

    for mode in ('exit', 'stall'):
        (root / 'helper-mode').write_text(mode)
        (root / 'guest-running').unlink(missing_ok=True)
        assert 'did not start' in finish(start(), 1)
        assert not (root / 'guest-running').exists()
        clean(int((root / 'helper-pid').read_text()))
    (root / 'helper-pid').unlink()
    p = start()  # signal during partial startup
    wait_file('helper-pid', p)
    p.send_signal(signal.SIGHUP)
    finish(p, 129)
    clean(int((root / 'helper-pid').read_text()))

    (root / 'helper-mode').write_text('serve')
    (root / 'hold-guest').touch()
    for victim, sig, rc in [('launcher', signal.SIGTERM, 143), ('launcher', signal.SIGINT, 130),
                            ('launcher', signal.SIGQUIT, 131), ('launcher', signal.SIGKILL, -9),
                            ('helper', signal.SIGKILL, 1), ('guest', signal.SIGTERM, 143)]:
        (root / 'guest-running').unlink(missing_ok=True)
        p = start()
        wait_file('guest-running', p)
        guest, _ = json.loads((root / 'guest-running').read_text())
        helper = int((root / 'helper-pid').read_text())
        assert 'another GPU launch' in finish(start(), 1)
        selected.unlink()
        assert 'another GPU launch' in finish(start(), 1)  # Opt-out cannot interrupt someone else's startup.
        enable()
        os.kill({'launcher': p.pid, 'helper': helper, 'guest': guest}[victim], sig)
        finish(p, rc)
        clean(guest, helper)
        archive_rc = 143 if rc == -9 else rc
        assert f'launch exit={archive_rc} ' in (root / 'last-run.log').read_text()
    selected.unlink()
    (root / 'home/feather/Documents/from guest.bin').unlink()
    finish(start(), 19)
    assert 'GPU scanout requested' not in (root / 'last-run.log').read_text()
    clean()


def qrun_smoke(root):
    tools = root / 'tools'
    tools.mkdir()
    shutil.copy(REPO / 'tools/qrun', tools)
    shutil.copy(REPO / 'tools/qsession.sh', tools)
    lock = (REPO / 'tools/qhost_lock.py').read_text()
    (tools / 'qhost_lock.py').write_text(lock.replace('\\0ioswine-qmatrix', '\\0' + root.name))
    stub(root / 'guest', '[ "$1" = ./ioswine-loader ] || exit 1\nexec "$@"')
    stub(root / 'bin/llvm-nm', 'case "$3" in */Programmatic.app/Main) echo _UIApplicationMain ;; esac')
    bundle = root / 'Programmatic.app'
    bundle.mkdir()
    (bundle / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleExecutable': 'Main',
                                                       'CFBundleIdentifier': 'org.example.programmatic'}))
    (bundle / 'Main').touch()
    for name in ('DialogProbe', 'NetProbe', 'NamedListenerProbe'):
        bundle = root / f'{name}.app'
        bundle.mkdir()
        with (REPO / 'tests/apps' / name / 'Info.plist').open('rb') as f:
            (bundle / 'Info.plist').write_bytes(plistlib.dumps(plistlib.load(f), fmt=plistlib.FMT_BINARY))
        (bundle / name).touch()

    def run(exe, **extra):
        env = dict(PATH=f'{root}/bin:{os.defpath}', QEMU='./guest', QSTAGE=str(root), **extra)
        (root / 'guest-argv').unlink(missing_ok=True)
        result = subprocess.run([tools / 'qrun', '5', exe], cwd=root, env=env,
                                text=True, capture_output=True, timeout=10)
        assert result.returncode == 0 and 'rc=19 ' in result.stdout, result

    exe = 'DialogProbe.app/DialogProbe'
    run(exe)
    check_guest(root, [exe, *KEYBOARD_ARGS], f'{SOLARIUM}:{OOP}', PREFS, '1')
    run('DialogProbe.app/', IOSWINE_LIQUID_GLASS='1', IOSWINE_KEYBOARD_LOCAL_TOUCH='0')
    check_guest(root, ['DialogProbe.app/', *KEYBOARD_ARGS], OOP, f'{SOLARIUM}:{PREFS}', '0')
    run(exe, IOSWINE_LOCAL_KEYBOARD='0')
    check_guest(root, [exe], 'unset', 'unset', 'unset')
    run('Programmatic.app/Main')
    check_guest(root, ['Programmatic.app/Main', *KEYBOARD_ARGS], f'{SOLARIUM}:{OOP}', PREFS, '1')
    feather = root / 'Feather.app'
    (feather / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleIdentifier': 'thewonderofyou.Feather',
                                                        'CFBundleExecutable': 'Feather', 'UILaunchScreen': {}}))
    run('Feather.app/Feather')
    assert (root / 'guest-layout-mode').read_text().strip() == 'sheet'
    run('Feather.app/Feather', IOSWINE_SNAPSHOT_NAV_RECOVERY='0')
    assert (root / 'guest-layout-mode').read_text().strip() == '0'
    (root / 'DialogProbe.app/helper').touch()
    (root / 'cli').touch()
    for cli in ('cli', 'DialogProbe.app/helper', 'NetProbe.app', 'NamedListenerProbe.app/NamedListenerProbe'):
        run(cli)
        check_guest(root, [cli], 'unset', 'unset', 'unset')


def trustd_smoke(root):
    bin_dir = root / 'bin'
    script = root / 'launch.sh'
    text = script.read_text()
    text = text.replace('UNSHARE=/system/bin/unshare', 'UNSHARE="$DIR/bin/unshare"')
    text = text.replace('SH_BIN=/system/bin/sh', f'SH_BIN={shlex.quote(PHONE_SH)}')
    text = text.replace('TRUST_STATE_OWNER=282', f'TRUST_STATE_OWNER={os.getuid()}')
    script.write_text(text)

    # Extend busybox and chown stubs to also handle mount + 282:282 ownership checks.
    stub(bin_dir / 'toybox', '[ "${0##*/}" = unshare ] && [ "$1" = -m ] || exit 10; shift; exec "$@"')
    (bin_dir / 'unshare').symlink_to('toybox')
    stub(bin_dir / 'busybox', '''case "$1" in
    flock) shift; exec /usr/bin/flock "$@" ;;
    awk) shift; exec /usr/bin/awk "$@" ;;
    timeout) shift; exec /usr/bin/timeout "$@" ;;
    setuidgid) [ "$2" = 1012345:1012345 ] || exit 10; export TEST_SETUIDGID="$2"; shift 2; exec "$@" ;;
    mount) shift; printf '%s\\n' "$*" >> "$PWD/trust-mounts.log"; exit 0 ;;
    *) exit 10 ;;
esac''')
    stub(bin_dir / 'chown', '''case "$1:$2:$3" in
    1012345:1012345:*) shift; for directory do [ -d "$directory" ] || exit 10; done ;;
    -R:282:282:*) [ -d "$3" ] ;;
    *) exit 10 ;;
esac''')

    # Stage protected trustd tree and trustd-state.
    tdir = root / 'trustd'
    tdir.mkdir(mode=0o700)
    (tdir / 'usr/libexec').mkdir(parents=True)
    bundle = tdir / TRUST_BUNDLE
    (bundle / 'Anchors').mkdir(parents=True)
    host_tool(tdir / 'ioswine-trust-broker-android', 'standin-trust-broker stage')
    (tdir / 'ioswine-trust-broker-android').chmod(0o500)
    (tdir / 'usr/libexec/trustd').write_text('trustd-elf')
    (tdir / 'usr/libexec/trustd').chmod(0o500)
    (tdir / 'daemon.dylib').write_text('daemon-lsk')
    (tdir / 'daemon.dylib').chmod(0o400)
    for bf in TRUST_BUNDLE_FILES:
        f = bundle / bf
        f.write_text(bf)
        f.chmod(0o400)
    (bundle / 'Anchors/anchor.cer').write_bytes(b'DER')
    (bundle / 'Anchors/anchor.cer').chmod(0o400)
    bundle.chmod(0o500)
    tstate = root / 'trustd-state'
    tstate.mkdir(mode=0o700)
    (root / 'tls_sites.bin').write_bytes(b'tls')

    orig_loader = (root / 'ioswine-loader').read_bytes()
    host_tool(root / 'ioswine-loader', 'standin-trust-guest')

    env = {'PATH': f'{bin_dir}:{os.defpath}'}

    def start(app='aidoku', **extra):
        return subprocess.Popen([PHONE_SH, script, app], env={**env, **extra}, cwd=root, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def finish(proc, rc):
        out, err = proc.communicate(timeout=15)
        assert proc.returncode == rc, (proc.returncode, out, err, (root / 'last-run.log').read_text())
        return err

    def wait_file(name, proc):
        deadline = time.monotonic() + 12
        while not (root / name).is_file():
            assert time.monotonic() < deadline and proc.poll() is None, (name, (root / 'last-run.log').read_text())
            time.sleep(.01)

    def clean(*pids):
        assert not list(root.glob('.iwt.*'))
        assert not list(root.glob('.iwm.*'))
        assert not any(Path(f'/proc/{p}').exists() for p in pids)
        for app in ('aidoku', 'feather', 'yattee'):
            assert not (tstate / app / 'run/bridge.sock').exists()

    log_before = (root / 'last-run.log').read_bytes()
    calls_before = (root / 'calls').read_bytes()
    (bin_dir / 'unshare').unlink()
    (bin_dir / 'unshare').symlink_to('busybox')
    assert 'unexpected unshare target' in finish(start(IOSWINE_TRUSTD='1'), 1)
    (bin_dir / 'unshare').unlink()
    (bin_dir / 'unshare').symlink_to('toybox')
    for bad in ('2', 'yes', '1;touch INJECTION'):
        assert 'invalid IOSWINE_TRUSTD' in finish(start(IOSWINE_TRUSTD=bad), 1)
        assert not (root / 'INJECTION').exists()

    # Negative stage checks: wrong mode, missing file, writable bundle -> fail closed without touching log/calls.
    tdir.chmod(0o755)
    assert 'unprotected trustd stage' in finish(start(IOSWINE_TRUSTD='1'), 1)
    tdir.chmod(0o700)
    tstate.chmod(0o755)
    assert 'invalid trustd-state' in finish(start(IOSWINE_TRUSTD='1'), 1)
    tstate.chmod(0o700)
    bundle.chmod(0o700)
    (bundle / 'valid.sqlite3').unlink()
    bundle.chmod(0o500)
    assert 'missing trustd bundle file: valid.sqlite3' in finish(start(IOSWINE_TRUSTD='1'), 1)
    bundle.chmod(0o700)
    (bundle / 'valid.sqlite3').write_text('valid.sqlite3')
    (bundle / 'valid.sqlite3').chmod(0o400)
    bundle.chmod(0o500)
    assert (root / 'last-run.log').read_bytes() == log_before
    assert (root / 'calls').read_bytes() == calls_before

    # Classic + IOSWINE_TRUSTD=1 across two apps (Aidoku, Feather): verify separate trustd-state, ro mounts, SO_PEERCRED, teardown.
    (root / 'trust-broker-mode').write_text('serve')
    sockpaths = set()
    for app, exe in (('aidoku', 'Aidoku.app/Aidoku'), ('feather', 'Feather.app/Feather')):
        (root / 'trust-expected-app').write_text(app)
        (root / 'trust-mounts.log').unlink(missing_ok=True)
        (root / 'trust-guest-running').unlink(missing_ok=True)
        finish(start(app, IOSWINE_TRUSTD='1'), 19)
        gpid, tsock, gexe, dpid = json.loads((root / 'trust-guest-running').read_text())
        bpid = int((root / 'trust-broker-pid').read_text())
        assert gexe == exe and dpid > 1
        sockpaths.add(tsock)
        assert (tstate / app / 'protected/trustd').is_dir()
        mounts = (root / 'trust-mounts.log').read_text()
        assert '-n --make-rprivate /' in mounts
        assert f'-n -o remount,bind,ro,nosuid {bundle} ' in mounts
        assert '/daemon-kernel ' in mounts
        assert f'-n -o remount,bind,ro,nosuid {tdir / "usr/libexec/trustd"} ' in mounts
        assert f'-n -o remount,bind,rw,nosuid,nodev,noexec {tstate / app} ' in mounts
        assert (root / 'trust-broker-origin').read_text() == 'stage'
        log_text = (root / 'last-run.log').read_text()
        assert f'trustd broker active; app={app} daemon_uid=282 daemon_pid={dpid}' in log_text
        assert f'trust-broker: app pid={gpid}' in log_text
        clean(gpid, bpid)
    assert len(sockpaths) == 2

    # Trusted preparation is already running under the exact PID the broker
    # pins, although the daemon hasn't bound its bridge yet.
    for name in ('loader-preparing', 'trust-guest-running', 'trust-broker-pid'):
        (root / name).unlink(missing_ok=True)
    (root / 'trust-expected-app').write_text('aidoku')
    (root / 'trust-broker-mode').write_text('delayed-bridge')
    proc = start('aidoku', IOSWINE_TRUSTD='1')
    try:
        wait_file('loader-preparing', proc)
        wait_file('trust-broker-pid', proc)
        assert not (root / 'trust-guest-running').exists()
    finally:
        (root / 'allow-bridge').touch()
    finish(proc, 19)
    assert int((root / 'loader-preparing').read_text()) == json.loads((root / 'trust-guest-running').read_text())[0]
    (root / 'allow-bridge').unlink()
    (root / 'trust-broker-mode').write_text('serve')

    # A previous release does not consume READY_FD. Its serial fallback must
    # still pass the real exec PID to the broker and never leak the gate.
    loader = root / 'ioswine-loader'
    gated_loader = loader.read_text()
    try:
        legacy_exec = gated_loader.splitlines()[-1]
        stub(loader, '[ -z "${IOSWINE_READY_FD+x}" ] && [ ! -e /proc/self/fd/3 ] || exit 98\n' + legacy_exec)
        finish(start('aidoku', IOSWINE_TRUSTD='1'), 19)
    finally:
        loader.write_text(gated_loader)

    # verified-relay-v1 broker: the guest starts once app.sock is served, its
    # request waits in the broker until the daemon is up, and the launcher
    # finishes its own daemon checks while the guest runs.
    broker_stub = tdir / 'ioswine-trust-broker-android'
    plain_broker = broker_stub.read_text()
    broker_stub.chmod(0o700)
    broker_stub.write_text(plain_broker + '# verified-relay-v1\n')
    broker_stub.chmod(0o500)
    try:
        for name in ('trust-guest-started', 'trust-guest-running', 'trust-broker-pid', 'allow-bridge'):
            (root / name).unlink(missing_ok=True)
        (root / 'trust-broker-mode').write_text('delayed-bridge')
        proc = start('aidoku', IOSWINE_TRUSTD='1')
        try:
            wait_file('trust-guest-started', proc)
            time.sleep(0.3)
            assert not (root / 'trust-guest-running').exists()  # no reply before the daemon
        finally:
            (root / 'allow-bridge').touch()
        finish(proc, 19)
        log_text = (root / 'last-run.log').read_text()
        assert 'requests wait for the verified daemon' in log_text
        (root / 'allow-bridge').unlink()
        # A daemon the launcher never verifies ends the session.
        normal_launch = script.read_text()
        script.write_text(normal_launch.replace('trust_deadline=$(( $(date +%s 2>/dev/null || echo 0) + 30 ))',
                                                'trust_deadline=$(( $(date +%s 2>/dev/null || echo 0) + 2 ))'))
        (root / 'trust-broker-mode').write_text('stall-identity')
        (root / 'trust-guest-running').unlink(missing_ok=True)
        try:
            finish(start('aidoku', IOSWINE_TRUSTD='1'), 1)
        finally:
            script.write_text(normal_launch)
        assert 'was not verified in time' in (root / 'last-run.log').read_text()
        assert not (root / 'trust-guest-running').exists()
        clean(int((root / 'trust-broker-pid').read_text()))
    finally:
        broker_stub.chmod(0o700)
        broker_stub.write_text(plain_broker)
        broker_stub.chmod(0o500)
        (root / 'trust-broker-mode').write_text('serve')

    # Optional trustd stage SHA256SUMS manifest: valid passes, tampered fails closed before touching log/calls.
    trust_manifest_lines = []
    for rel in ('ioswine-trust-broker-android', 'daemon.dylib', 'usr/libexec/trustd',
                *(f'{TRUST_BUNDLE}/{bf}' for bf in TRUST_BUNDLE_FILES), f'{TRUST_BUNDLE}/Anchors/anchor.cer'):
        trust_manifest_lines.append(f'{hashlib.sha256((tdir / rel).read_bytes()).hexdigest()}  {rel}\n')
    tmanifest = tdir / 'SHA256SUMS'
    tmanifest.write_text(''.join(trust_manifest_lines))
    tmanifest.chmod(0o400)
    (root / 'trust-expected-app').write_text('aidoku')
    finish(start('aidoku', IOSWINE_TRUSTD='1'), 19)
    clean(json.loads((root / 'trust-guest-running').read_text())[0], int((root / 'trust-broker-pid').read_text()))
    log_before = (root / 'last-run.log').read_bytes()
    calls_before = (root / 'calls').read_bytes()
    (tdir / 'daemon.dylib').chmod(0o600)
    (tdir / 'daemon.dylib').write_text('tampered-lsk')
    (tdir / 'daemon.dylib').chmod(0o400)
    assert 'trustd stage checksum mismatch' in finish(start('aidoku', IOSWINE_TRUSTD='1'), 1)
    assert (root / 'last-run.log').read_bytes() == log_before and (root / 'calls').read_bytes() == calls_before
    (tdir / 'daemon.dylib').chmod(0o600)
    (tdir / 'daemon.dylib').write_text('daemon-lsk')
    (tdir / 'daemon.dylib').chmod(0o400)
    tmanifest.unlink()

    # Broker startup failure (exit) cleans up cleanly without launching guest.
    (root / 'trust-expected-app').write_text('aidoku')
    (root / 'trust-broker-mode').write_text('exit')
    (root / 'trust-guest-running').unlink(missing_ok=True)
    assert 'trustd broker did not start' in finish(start('aidoku', IOSWINE_TRUSTD='1'), 1)
    assert 'exited before readiness' in (root / 'last-run.log').read_text()
    assert 'retrying once' in (root / 'last-run.log').read_text()  # fast failure retried exactly once
    assert not (root / 'trust-guest-running').exists()
    clean(int((root / 'trust-broker-pid').read_text()))

    # A broker that fails fast once is restarted on the same pinned guest;
    # the presenter's stage line follows the retry and then the app load.
    (root / 'trust-broker-mode').write_text('exit-once')
    (root / 'trust-broker-exit-once').touch()
    finish(start('aidoku', IOSWINE_TRUSTD='1'), 19)
    log_text = (root / 'last-run.log').read_text()
    assert not (root / 'trust-broker-exit-once').exists()
    assert log_text.count('retrying once') == 1 and 'trustd broker active; app=aidoku' in log_text
    stages = [line for line in log_text.splitlines() if line.startswith('[stage] ')]
    assert stages == ['[stage] Restarting Apple trustd…', '[stage] Loading iOS app…'], stages
    clean(json.loads((root / 'trust-guest-running').read_text())[0], int((root / 'trust-broker-pid').read_text()))

    # The broker's own daemon-start watchdog restarted trustd: say so live.
    (root / 'trust-broker-mode').write_text('stall-restart')
    finish(start('aidoku', IOSWINE_TRUSTD='1'), 19)
    log_text = (root / 'last-run.log').read_text()
    assert 'trustd daemon start stalled; broker restarted it' in log_text
    assert '[stage] Restarting Apple trustd (start stalled)…' in log_text and 'trustd broker active' in log_text
    clean(json.loads((root / 'trust-guest-running').read_text())[0], int((root / 'trust-broker-pid').read_text()))

    # A daemon that stalls again ends the launch with a specific reason.
    (root / 'trust-broker-mode').write_text('stall-twice')
    (root / 'trust-guest-running').unlink(missing_ok=True)
    assert 'trustd stalled twice at startup' in finish(start('aidoku', IOSWINE_TRUSTD='1'), 1)
    assert not (root / 'trust-guest-running').exists()
    clean(int((root / 'trust-broker-pid').read_text()))

    # Keep both processes alive without a ready marker. Shorten only the
    # fixture's poll limit so the timeout branch is exercised deterministically.
    normal_launch = script.read_text()
    script.write_text(normal_launch.replace('[ "$attempts" -ge 600 ]', '[ "$attempts" -ge 40 ]'))
    (root / 'trust-broker-mode').write_text('stall')
    try:
        assert 'timed out waiting for broker-marker' in finish(start('aidoku', IOSWINE_TRUSTD='1'), 1)
        assert 'trustd readiness timed out: pending=broker-marker' in (root / 'last-run.log').read_text()
        (root / 'trust-broker-mode').write_text('delayed-bridge')
        assert 'trustd broker did not start' in finish(start('aidoku', IOSWINE_TRUSTD='1'), 1)
        log_text = (root / 'last-run.log').read_text()
        assert 'pending=daemon-bridge' in log_text and 'handshake ok id=1025' in log_text
        assert not (root / 'trust-guest-running').exists()
        (root / 'trust-broker-mode').write_text('stall-identity')
        assert 'trustd broker did not start' in finish(start('aidoku', IOSWINE_TRUSTD='1'), 1)
        assert 'pending=daemon-identity' in (root / 'last-run.log').read_text()
        assert not (root / 'trust-guest-running').exists()
    finally:
        script.write_text(normal_launch)

    # Signals, SIGKILL, broker death, and app switch teardown.
    (root / 'trust-broker-mode').write_text('serve')
    (root / 'hold-trust-guest').touch()
    for victim, sig, rc in [('launcher', signal.SIGTERM, 143), ('launcher', signal.SIGINT, 130),
                            ('launcher', signal.SIGHUP, 129), ('launcher', signal.SIGQUIT, 131),
                            ('launcher', signal.SIGKILL, -9), ('broker', signal.SIGKILL, 1),
                            ('guest', signal.SIGTERM, 143)]:
        (root / 'trust-guest-running').unlink(missing_ok=True)
        p = start('aidoku', IOSWINE_TRUSTD='1')
        wait_file('trust-guest-running', p)
        gpid, _, _, _ = json.loads((root / 'trust-guest-running').read_text())
        bpid = int((root / 'trust-broker-pid').read_text())
        os.kill({'launcher': p.pid, 'broker': bpid, 'guest': gpid}[victim], sig)
        finish(p, rc)
        clean(gpid, bpid)

    # App switch in classic mode: launching Feather stops active Aidoku + its trustd broker cleanly.
    (root / 'trust-guest-running').unlink(missing_ok=True)
    p1 = start('aidoku', IOSWINE_TRUSTD='1')
    wait_file('trust-guest-running', p1)
    g1, _, _, _ = json.loads((root / 'trust-guest-running').read_text())
    b1 = int((root / 'trust-broker-pid').read_text())
    pidof = bin_dir / 'pidof'
    orig_pidof = pidof.read_bytes()
    try:
        (root / 'hold-trust-guest').unlink()
        (root / 'trust-expected-app').write_text('feather')
        stub(pidof, f'if kill -0 {g1} 2>/dev/null; then echo {g1}; else exit 1; fi')
        finish(start('feather', IOSWINE_TRUSTD='1'), 19)
        finish(p1, 143)
        g2, _, gexe2, _ = json.loads((root / 'trust-guest-running').read_text())
        b2 = int((root / 'trust-broker-pid').read_text())
        assert gexe2 == 'Feather.app/Feather'
        clean(g1, b1, g2, b2)
    finally:
        pidof.write_bytes(orig_pidof)

    # Combined GPU + IOSWINE_TRUSTD=1 run uses candidate-bundled trust-broker & daemon.dylib.
    candidate, = (root / 'classic-gpu').glob('[0-9a-f]' * 64)
    selected = root / 'classic-gpu/selected'
    selected.write_text(candidate.name + '\n')
    selected.chmod(0o600)
    (root / 'hold-guest').unlink(missing_ok=True)
    (root / 'helper-mode').write_text('serve')
    (root / 'trust-expected-app').write_text('feather')
    (root / 'guest-running').unlink(missing_ok=True)
    gpu_env = {**env, 'IOSWINE_TRUSTD': '1', 'IOSWINE_LIQUID_GLASS': '1',
               'FEATUREFLAGS_DISABLED': 'Test/A', 'FEATUREFLAGS_ENABLED': f'{SOLARIUM}:Test/B:{SOLARIUM}'}
    p = subprocess.Popen([PHONE_SH, script, 'feather'], env=gpu_env, cwd=root, text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    finish(p, 19)
    gpid, _ = json.loads((root / 'guest-running').read_text())
    hpid = int((root / 'helper-pid').read_text())
    bpid = int((root / 'trust-broker-pid').read_text())
    assert (root / 'trust-broker-origin').read_text() == 'candidate'
    log_text = (root / 'last-run.log').read_text()
    assert 'classic GPU scanout requested' in log_text and 'trustd broker active; app=feather' in log_text
    clean(gpid, hpid, bpid)

    # CPU opt-out + IOSWINE_TRUSTD=1 with a selected classic GPU candidate must still use the
    # verified candidate's loader, kernel, TLS table, trust-broker and daemon.dylib (never stale $DIR/*).
    (root / 'trust-expected-app').write_text('aidoku')
    (root / 'trust-guest-running').unlink(missing_ok=True)
    (root / 'candidate-cpu-used').unlink(missing_ok=True)
    (root / 'helper-pid').unlink(missing_ok=True)
    finish(start('aidoku', IOSWINE_RENDERER='cpu', IOSWINE_TRUSTD='1', IOSWINE_SCREEN='1440x3200@4'), 19)
    gpid, _, gexe, dpid = json.loads((root / 'trust-guest-running').read_text())
    bpid = int((root / 'trust-broker-pid').read_text())
    assert gexe == 'Aidoku.app/Aidoku' and dpid > 1
    assert (root / 'trust-broker-origin').read_text() == 'candidate'
    assert json.loads((root / 'candidate-cpu-used').read_text()) == [
        'Aidoku.app/Aidoku', str(candidate / 'libsystem_kernel.dylib'), str(candidate / 'tls_sites.bin')]
    assert (root / 'guest-settings').read_text().splitlines() == ['1440x3200@4', 'unset', '2']
    assert not (root / 'helper-pid').exists()
    log_text = (root / 'last-run.log').read_text()
    assert 'classic GPU scanout requested' not in log_text
    assert 'settings: renderer=cpu screen=1440x3200@4 credits=- glass=0 trustd=1 playback=0 clipboard=0' in log_text
    assert f'trustd broker active; app=aidoku daemon_uid=282 daemon_pid={dpid}' in log_text
    clean(gpid, bpid)

    # Legacy GPU candidate without bundled trustd runtime falls back cleanly to $TRUST_DIR
    # in both GPU mode and CPU opt-out mode.
    legacy = root / 'legacy-candidate'
    legacy_digest = hashlib.sha256((legacy / 'SHA256SUMS').read_bytes()).hexdigest()
    legacy_in_store = candidate.parent / legacy_digest
    legacy.rename(legacy_in_store)
    selected.write_text(legacy_digest + '\n')
    selected.chmod(0o600)
    (root / 'trust-expected-app').write_text('feather')
    (root / 'guest-running').unlink(missing_ok=True)
    p = subprocess.Popen([PHONE_SH, script, 'feather'], env=gpu_env, cwd=root, text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    finish(p, 19)
    gpid, _ = json.loads((root / 'guest-running').read_text())
    hpid = int((root / 'helper-pid').read_text())
    bpid = int((root / 'trust-broker-pid').read_text())
    assert (root / 'trust-broker-origin').read_text() == 'stage'
    clean(gpid, hpid, bpid)
    (root / 'trust-guest-running').unlink(missing_ok=True)
    (root / 'candidate-cpu-used').unlink(missing_ok=True)
    finish(start('feather', IOSWINE_RENDERER='cpu', IOSWINE_TRUSTD='1'), 19)
    gpid, _, gexe, _ = json.loads((root / 'trust-guest-running').read_text())
    bpid = int((root / 'trust-broker-pid').read_text())
    assert gexe == 'Feather.app/Feather' and (root / 'trust-broker-origin').read_text() == 'stage'
    assert json.loads((root / 'candidate-cpu-used').read_text()) == [
        'Feather.app/Feather', str(legacy_in_store / 'libsystem_kernel.dylib'), str(legacy_in_store / 'tls_sites.bin')]
    clean(gpid, bpid)
    legacy_in_store.rename(legacy)
    selected.write_text(candidate.name + '\n')
    selected.chmod(0o600)

    (root / 'expect-playback').touch()
    (root / 'trust-expected-app').write_text('yattee')
    (root / 'expect-clipboard').touch()
    finish(start('yattee', **gpu_env, IOSWINE_YATTEE_PLAYBACK='1', IOSWINE_CLIPBOARD_BRIDGE='1'), 19)
    gpid, _ = json.loads((root / 'guest-running').read_text())
    assert (root / 'trust-broker-origin').read_text() == 'candidate'
    clean(gpid, *(int((root / f'{kind}-pid').read_text()) for kind in ('helper', 'gles', 'audio', 'trust-broker')))
    (root / 'expect-playback').unlink()
    (root / 'expect-clipboard').unlink()
    selected.unlink()
    bundle.chmod(0o700)
    (root / 'ioswine-loader').write_bytes(orig_loader)


def webkit_smoke(root):
    """WebKit apps run as a non-root guest (2990, fallback 2000) with read-only staged runtime copies."""
    bin_dir = root / 'bin'
    script = root / 'launch.sh'
    normal = script.read_text()
    private = '"$GPU_DIR" "$TRUST_STATE_DIR" </dev/null'
    assert private in normal
    script.write_text(normal.replace(private, '"${TEST_PRIVATE_STORE:-$DIR/no-store}" "$DIR/no-state" </dev/null'))
    saved = {name: (bin_dir / name).read_bytes() for name in ('busybox', 'chown')}
    chown_log = root / 'webkit-chown.log'
    q = shlex.quote
    stub(bin_dir / 'busybox', f'''case "$1" in
    flock) shift; exec /usr/bin/flock "$@" ;;
    awk) shift; exec /usr/bin/awk "$@" ;;
    timeout) shift; exec /usr/bin/timeout "$@" ;;
    mount) shift; printf '%s\\n' "$*" >> "$PWD/trust-mounts.log"; exit 0 ;;
    setuidgid)
        case "$2" in
            1012345:1012345) ;;
            2990:3003|2000:3003)
                [ ! -e {q(str(root))}/deny-uid-"${{2%:*}}" ] || exit 1
                export TEST_UID="${{2%:*}}" TEST_GID=3003 ;;
            *) exit 10 ;;
        esac
        export TEST_SETUIDGID="$2"; shift 2; exec "$@" ;;
    *) exit 10 ;;
esac''')
    stub(bin_dir / 'id', '''case "$1" in
    -u) if [ -n "$TEST_UID" ]; then echo "$TEST_UID"; else exec /usr/bin/id -u; fi ;;
    -g) if [ -n "$TEST_GID" ]; then echo "$TEST_GID"; else exec /usr/bin/id -g; fi ;;
    *) exec /usr/bin/id "$@" ;;
esac''')
    stub(bin_dir / 'chown', f'''printf '%s\\n' "$*" >> {q(str(chown_log))}
case "$1:$2" in
    1012345:1012345:*) shift; for directory do [ -d "$directory" ] || exit 10; done ;;
    -R:282:282) [ -d "$3" ] ;;
    -hR:2990:3003|-hR:2000:3003) [ -d "$3" ] && [ ! -L "$3" ] ;;
    -h:2990|-h:2000) [ -S "$3" ] && [ ! -L "$3" ] ;;
    *) exit 10 ;;
esac''')
    link = b'/System/Library/Frameworks/WebKit.framework/WebKit'
    macho = b'\xcf\xfa\xed\xfe' + bytes(28)

    def bundle(name, exe, frameworks=()):
        app = root / f'{name}.app'
        app.mkdir()
        (app / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleExecutable': name}, fmt=plistlib.FMT_BINARY))
        (app / name).write_bytes(exe)
        (app / name).chmod(0o755)
        for fw, body in frameworks:
            (app / f'Frameworks/{fw}.framework').mkdir(parents=True)
            (app / f'Frameworks/{fw}.framework/{fw}').write_bytes(body)
        return app

    apps = [bundle('YouTube', macho + b'\x0c\0\0\0' + bytes(20) + link + bytes(7)),
            bundle('Discord', macho, [('Core', macho + link + b'\0')]),
            bundle('NoWeb', macho + b'/System/Library/Frameworks/UIKit.framework/UIKit\0')]
    candidate, = (root / 'classic-gpu').glob('[0-9a-f]' * 64)
    selected = root / 'classic-gpu/selected'
    selected.write_text(candidate.name + '\n')
    selected.chmod(0o600)
    for name in ('hold-guest', 'expect-playback', 'expect-gles', 'expect-clipboard'):
        (root / name).unlink(missing_ok=True)
    (root / 'helper-mode').write_text('serve')
    (root / 'trust-broker-mode').write_text('serve')
    env = {'PATH': f'{bin_dir}:{os.defpath}', 'IOSWINE_LIQUID_GLASS': '1', 'FEATUREFLAGS_DISABLED': 'Test/A',
           'FEATUREFLAGS_ENABLED': f'{SOLARIUM}:Test/B:{SOLARIUM}', 'IOSWINE_WEBKIT_REPLY_TRACE': '1'}
    log = root / 'last-run.log'
    modes = {**CORE_CANDIDATE_FILES, **WEBKIT_FILES}

    def start(app, **extra):
        for name in ('webkit-guest', 'guest-running', 'trust-guest-running'):
            (root / name).unlink(missing_ok=True)
        chown_log.unlink(missing_ok=True)
        return subprocess.Popen([PHONE_SH, script, app], env={**env, **extra}, cwd=root, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def finish(proc, rc):
        out, err = proc.communicate(timeout=20)
        assert proc.returncode == rc, (proc.returncode, out, err, log.read_text())
        return err

    def clean(*pids):
        assert not list(root.glob('.iwg.*')) and not list(root.glob('.iwm.*')) and not list(root.glob('.iwt.*'))
        assert not any(Path(f'/proc/{p}').exists() for p in pids)
        for file, mode in modes.items():
            assert stat.S_IMODE((candidate / file).stat().st_mode) == mode, file
        assert (root / 'root' / BUNDLE / 'IOSwineMetal').read_text() == 'old data'

    def enabled(app, uid, rc=19, **extra):
        finish(start(app, **extra), rc)
        report = json.loads((root / 'webkit-guest').read_text())
        assert report['uid'] == str(uid) and not (root / 'guest-running').exists()
        slug = app[:-4].lower() if app.endswith('.app') else app
        home = root / 'home' / (slug if slug in ('aidoku', 'yattee', 'feather') else 'bundle-' + slug)
        text = log.read_text()
        assert f'webkit: enabled uid={uid} gid=3003 app={home.name}\n' in text
        calls = chown_log.read_text().splitlines()
        assert f'-hR {uid}:3003 {home}' in calls, calls
        if 'IOSWINE_RENDERER' not in extra:
            assert any(c.startswith(f'-h {uid} ') and c.endswith('/io/iwm') for c in calls), calls
        clean(report['pid'], *([int((root / 'helper-pid').read_text())] if 'IOSWINE_RENDERER' not in extra else []))
        return report

    def disabled(app, reason, **extra):
        finish(start(app, **extra), 19)
        assert not (root / 'webkit-guest').exists() and (root / 'guest-running').exists()
        text = log.read_text()
        if reason:
            assert f'webkit: disabled reason={reason} ' in text, text
        else:
            assert 'webkit:' not in text
        assert not chown_log.exists() or not [c for c in chown_log.read_text().splitlines() if '3003' in c or c.startswith('-h ')]
        clean(json.loads((root / 'guest-running').read_text())[0])

    # Unknown settings fail before any side effect.
    previous = log.read_bytes()
    for key, bad in [('IOSWINE_WEBKIT', 'yes'), ('IOSWINE_WEBKIT', '2'), ('IOSWINE_WEBKIT', '1;touch INJECTION'),
                     ('IOSWINE_GUEST_UID', '0'), ('IOSWINE_GUEST_UID', '2901'), ('IOSWINE_GUEST_UID', '12345'),
                     ('IOSWINE_GUEST_UID', '282')]:
        assert f'invalid {key}' in finish(start('YouTube.app', **{key: bad}), 1)
    assert log.read_bytes() == previous and not (root / 'INJECTION').exists()

    # Default: a WebKit-linked bundle runs as 2990 with only manifest bytes, copied read-only.
    report = enabled('YouTube.app', 2990)
    assert report['published'] == sorted([str(BUNDLE / 'Info.plist'), str(BUNDLE / 'IOSwineMetal'),
                                          'usr/lib/ioswine/webkit_bridge.dylib'])
    # AAudio/MediaCodec helpers ship default OFF (092.5) ...
    assert not report['trust'] and not report['gles'] and not report['audio'] and not report['vdec']
    # ... and hand their sockets to the WebKit guest uid when enabled.
    report = enabled('YouTube.app', 2990, IOSWINE_AUDIO='auto', IOSWINE_VDEC='auto')
    assert not report['trust'] and not report['gles'] and report['audio'] and report['vdec']
    assert (root / 'audio-allow-uid').read_text() == '2990' and (root / 'vdec-allow-uid').read_text() == '2990'
    assert any(c.startswith('-h 2990 ') and c.endswith('/audio/iswa') for c in chown_log.read_text().splitlines())
    assert any(c.startswith('-h 2990 ') and c.endswith('/vdec/iwvd') for c in chown_log.read_text().splitlines())
    assert 'settings: renderer=gpu ' in log.read_text() and 'classic GPU scanout requested' in log.read_text()
    enabled('Discord.app', 2990)  # Linked from an embedded framework only.
    # 2990 unusable (setuid fails, cannot read the sysroot, or reaches a private store) -> 2000.
    (root / 'deny-uid-2990').touch()
    enabled('YouTube.app', 2000)
    disabled('YouTube.app', 'no-guest-uid', IOSWINE_GUEST_UID='2990')
    (root / 'deny-uid-2990').unlink()
    enabled('YouTube.app', 2000, IOSWINE_GUEST_UID='2000')
    disabled('YouTube.app', 'no-guest-uid', TEST_PRIVATE_STORE=str(candidate.parent))
    (root / 'deny-uid-2990').touch()
    (root / 'deny-uid-2000').touch()
    disabled('YouTube.app', 'no-guest-uid')
    (root / 'deny-uid-2990').unlink()
    (root / 'deny-uid-2000').unlink()
    # Kill switch and non-WebKit bundles keep the unchanged root launch.
    disabled('YouTube.app', 'kill-switch', IOSWINE_WEBKIT='0')
    disabled('NoWeb.app', None)
    disabled('feather', None)
    enabled('feather', 2990, IOSWINE_WEBKIT='1')
    # CPU renderer: private sysroot overlay in the WebKit session.
    report = enabled('YouTube.app', 2990, IOSWINE_RENDERER='cpu')
    assert report['published'] == ['usr/lib/ioswine/webkit_bridge.dylib']
    assert 'settings: renderer=cpu ' in log.read_text()
    # GLES helper socket is handed over like the Metal one.
    report = enabled('YouTube.app', 2990, IOSWINE_GLES='1')
    assert report['gles'] and any(c.startswith('-h 2990 ') and c.endswith('/gles/iwg')
                                  for c in chown_log.read_text().splitlines())
    # trustd: broker pins the guest UID; the guest reaches app.sock through a traverse-only dir.
    (root / 'expect-webkit-uid').write_text('2990')
    (root / 'trust-expected-app').write_text('bundle-youtube')
    report = enabled('YouTube.app', 2990, IOSWINE_TRUSTD='1')
    assert report['trust'] and 'trustd broker active; app=bundle-youtube daemon_uid=282' in log.read_text()
    assert f'trust-broker: app pid={report["pid"]} uid=2990 ' in log.read_text()
    (root / 'expect-webkit-uid').unlink()
    # Teardown on a launcher signal while the non-root guest is running.
    (root / 'hold-guest').touch()
    p = start('YouTube.app')
    deadline = time.monotonic() + 12
    while not (root / 'webkit-guest').is_file():
        assert time.monotonic() < deadline and p.poll() is None, log.read_text()
        time.sleep(.01)
    report = json.loads((root / 'webkit-guest').read_text())
    os.kill(p.pid, signal.SIGTERM)
    finish(p, 143)
    clean(report['pid'], int((root / 'helper-pid').read_text()))
    (root / 'hold-guest').unlink()
    # An older candidate without the WebKit runtime launches the app as before.
    legacy = root / 'legacy-candidate'
    legacy_in_store = candidate.parent / hashlib.sha256((legacy / 'SHA256SUMS').read_bytes()).hexdigest()
    legacy.rename(legacy_in_store)
    try:
        selected.chmod(0o600)
        selected.write_text(legacy_in_store.name + '\n')
        finish(start('YouTube.app'), 19)
        assert 'webkit: disabled reason=legacy-candidate ' in log.read_text()
        clean(json.loads((root / 'guest-running').read_text())[0])
    finally:
        legacy_in_store.rename(legacy)
    selected.unlink()
    for app in apps:
        shutil.rmtree(app)
        home = root / 'home' / f'bundle-{app.stem.lower()}'
        if home.exists():
            shutil.rmtree(home)
    shutil.rmtree(root / 'trustd-state/bundle-youtube', ignore_errors=True)
    for name, data in saved.items():
        (bin_dir / name).write_bytes(data)
    (bin_dir / 'id').unlink()
    script.write_text(normal)


def settings_smoke(root):
    """Presenter Settings: validated before any side effect, applied, and reported in one log line."""
    bin_dir = root / 'bin'
    script = root / 'launch.sh'
    env = {'PATH': f'{bin_dir}:{os.defpath}'}
    log = root / 'last-run.log'
    calls = root / 'calls'
    candidate, = (root / 'classic-gpu').glob('[0-9a-f]' * 64)
    selected = root / 'classic-gpu/selected'

    def run(app, rc, **extra):
        reply = root / 'home' / app / 'Documents/from guest.bin'
        reply.unlink(missing_ok=True)  # the stub guest writes it with noclobber
        result = subprocess.run([PHONE_SH, script, app], cwd=root, env={**env, **extra}, text=True,
                                capture_output=True, timeout=10)
        assert result.returncode == rc, (app, extra, result, log.read_text())
        return result.stderr

    def settings_line():
        lines = [line for line in log.read_text().splitlines() if line.startswith('settings: ')]
        assert len(lines) == 1, log.read_text()
        return lines[0]

    def guest_settings():
        return (root / 'guest-settings').read_text().splitlines()

    log_before, calls_before = log.read_bytes(), calls.read_bytes()
    homes_before = sorted(p.name for p in (root / 'home').iterdir())
    bad = {
        'IOSWINE_RENDERER': ['GPU', 'vulkan', ' cpu', 'cpu;touch INJECTION', '$(touch INJECTION)'],
        'IOSWINE_SCREEN': ['1440x3200@3', '1080x2400', 'default', '1440x3200@4;touch INJECTION', '$(touch INJECTION)'],
        'IOSWINE_LIQUID_GLASS': ['2', 'yes', 'true', '1;touch INJECTION'],
        'IOSWINE_CLIPBOARD_BRIDGE': ['01', 'true', '1;touch INJECTION'],
        'IOSWINE_DEBUG_TRACE': ['2', 'yes', 'true', '1;touch INJECTION'],
        'IOSWINE_TOUCH_TRACE': ['2', 'yes', '1;touch INJECTION'],
        'IOSWINE_CA_SCENE_TRACE': ['2', 'yes', '1;touch INJECTION'],
    }
    for name, values in bad.items():
        for value in values:
            assert f'invalid {name}' in run('aidoku', 1, **{name: value}), (name, value)
            assert not (root / 'INJECTION').exists()
    assert log.read_bytes() == log_before and calls.read_bytes() == calls_before
    assert sorted(p.name for p in (root / 'home').iterdir()) == homes_before

    run('aidoku', 19)
    assert settings_line() == 'settings: renderer=cpu screen=default credits=- glass=0 trustd=0 playback=0 clipboard=0'
    assert guest_settings() == ['unset', 'unset', '2']
    run('feather', 19, IOSWINE_RENDERER='cpu', IOSWINE_SCREEN='1080x2400@3', IOSWINE_SCANOUT_CREDITS='2',
        IOSWINE_LIQUID_GLASS='1', IOSWINE_TRUSTD='0', IOSWINE_YATTEE_PLAYBACK='1', IOSWINE_GLES_PLUGIN='1')
    assert settings_line() == 'settings: renderer=cpu screen=1080x2400@3 credits=- glass=1 trustd=0 playback=0 clipboard=0'
    assert guest_settings() == ['1080x2400@3', 'unset', '2']
    run('feather', 19, IOSWINE_RENDERER='cpu', IOSWINE_SCREEN='1440x3200@4', IOSWINE_SNAPSHOT_SCALE='4')
    assert guest_settings() == ['1440x3200@4', 'unset', '2']
    assert (root / 'guest-renderer').read_text().splitlines()[3] == 'unset'  # CPU strips scanout credits
    assert (root / 'guest-playback').read_text().splitlines() == ['unset'] * 4  # caller GLES never reaches a guest

    # A per-launch CPU opt-out keeps software rendering without changing the GPU selection,
    # while reusing the verified selected candidate's loader, kernel and TLS table.
    selected.write_text(candidate.name + '\n')
    selected.chmod(0o600)
    stamp = selected.stat()
    (root / 'helper-pid').unlink(missing_ok=True)
    (root / 'candidate-cpu-used').unlink(missing_ok=True)
    run('feather', 19, IOSWINE_RENDERER='cpu', IOSWINE_SCANOUT_CREDITS='2', IOSWINE_CLIPBOARD_UID='0', IOSWINE_CLIPBOARD_SOCKET='@spoof')
    assert (root / 'guest-clipboard').read_text().splitlines() == ['unset'] * 3
    assert settings_line() == 'settings: renderer=cpu screen=default credits=- glass=0 trustd=0 playback=0 clipboard=0'
    assert not (root / 'helper-pid').exists() and 'GPU scanout requested' not in log.read_text()
    assert (root / 'guest-renderer').read_text().splitlines()[:4] == ['1', 'unset', 'unset', 'unset']
    assert json.loads((root / 'candidate-cpu-used').read_text()) == [
        'Feather.app/Feather', str(candidate / 'libsystem_kernel.dylib'), str(candidate / 'tls_sites.bin')]
    assert selected.read_text() == candidate.name + '\n' and selected.stat().st_mtime_ns == stamp.st_mtime_ns
    log_before = log.read_bytes()
    selected.write_text('z' * 64 + '\n')
    assert 'invalid GPU selector' in run('feather', 1, IOSWINE_RENDERER='cpu')
    assert log.read_bytes() == log_before
    selected.write_text(candidate.name + '\n')
    selected.chmod(0o600)
    assert 'Yattee playback requires a selected classic GPU candidate' in run(
        'yattee', 1, IOSWINE_RENDERER='cpu', IOSWINE_YATTEE_PLAYBACK='1')
    assert log.read_bytes() == log_before

    assert 'Clipboard Sync requires' in run('aidoku', 1, IOSWINE_RENDERER='cpu', IOSWINE_CLIPBOARD_BRIDGE='1')
    assert log.read_bytes() == log_before

    gpu_env = {'FEATUREFLAGS_DISABLED': 'Test/A', 'FEATUREFLAGS_ENABLED': f'{SOLARIUM}:Test/B:{SOLARIUM}'}
    (root / 'helper-mode').write_text('serve')
    for renderer in ('gpu', 'auto', ''):
        (root / 'guest-running').unlink(missing_ok=True)
        run('feather', 19, IOSWINE_RENDERER=renderer, IOSWINE_SCANOUT_CREDITS='2', IOSWINE_LIQUID_GLASS='1',
            IOSWINE_SCREEN='1440x3200@4', IOSWINE_YATTEE_PLAYBACK='1', **gpu_env)
        assert settings_line() == 'settings: renderer=gpu screen=1440x3200@4 credits=2 glass=0 trustd=0 playback=0 clipboard=0'
        assert json.loads((root / 'gpu-guest-settings').read_text()) == ['1440x3200@4', None, '4']
        assert json.loads((root / 'gpu-guest-trace').read_text()) == [None, None, None]
        assert (root / 'helper-trace').read_text() == 'unset'
        log_text = log.read_text()
        assert '=== ioswine launch start=' in log_text and '=== ioswine launch exit=19 ' in log_text
        assert 'classic GPU scanout requested' in log_text
    # IOSWINE_DEBUG_TRACE=1 turns on both touch and CA scene traces (including metal-helper)
    # without disturbing any sysinfo.c metadata lines.
    (root / 'guest-running').unlink(missing_ok=True)
    run('feather', 19, IOSWINE_RENDERER='gpu', IOSWINE_DEBUG_TRACE='1', **gpu_env)
    assert json.loads((root / 'gpu-guest-trace').read_text()) == ['1', '1', None]
    assert (root / 'helper-trace').read_text() == '1'
    log_text = log.read_text()
    assert settings_line() == 'settings: renderer=gpu screen=default credits=2 glass=0 trustd=0 playback=0 clipboard=0'
    assert '=== ioswine launch start=' in log_text and '=== ioswine launch exit=19 ' in log_text
    assert 'classic GPU scanout requested' in log_text
    # Explicit IOSWINE_CA_SCENE_TRACE=1 turns on scene tracing only.
    (root / 'guest-running').unlink(missing_ok=True)
    run('feather', 19, IOSWINE_RENDERER='gpu', IOSWINE_CA_SCENE_TRACE='1', **gpu_env)
    assert json.loads((root / 'gpu-guest-trace').read_text()) == [None, '1', None]
    assert (root / 'helper-trace').read_text() == '1'
    # Both supported screen specs propagate exact IOSWINE_SNAPSHOT_SCALE; unset strips caller scale.
    (root / 'guest-running').unlink(missing_ok=True)
    run('feather', 19, IOSWINE_RENDERER='gpu', IOSWINE_SCREEN='1080x2400@3', IOSWINE_SNAPSHOT_SCALE='1', **gpu_env)
    assert settings_line() == 'settings: renderer=gpu screen=1080x2400@3 credits=2 glass=0 trustd=0 playback=0 clipboard=0'
    assert json.loads((root / 'gpu-guest-settings').read_text()) == ['1080x2400@3', None, '3']
    (root / 'guest-running').unlink(missing_ok=True)
    run('feather', 19, IOSWINE_RENDERER='gpu', IOSWINE_SNAPSHOT_SCALE='1', **gpu_env)
    assert settings_line() == 'settings: renderer=gpu screen=default credits=2 glass=0 trustd=0 playback=0 clipboard=0'
    assert json.loads((root / 'gpu-guest-settings').read_text()) == [None, None, None]
    (root / 'expect-playback').touch()
    for kind in ('gles', 'audio'):
        (root / f'{kind}-mode').write_text('serve')
    (root / 'expect-clipboard').touch()
    run('yattee', 19, IOSWINE_RENDERER='gpu', IOSWINE_YATTEE_PLAYBACK='1', IOSWINE_CLIPBOARD_BRIDGE='1',
        IOSWINE_CLIPBOARD_SOCKET='@spoof', IOSWINE_CLIPBOARD_UID='2000', **gpu_env)
    assert settings_line() == 'settings: renderer=gpu screen=default credits=2 glass=0 trustd=0 playback=1 clipboard=1'
    guest, _ = json.loads((root / 'guest-running').read_text())
    assert f'Clipboard Sync guest pid={guest}' in log.read_text().splitlines()
    assert (root / 'root' / PASTED).read_text() == 'old data'
    (root / 'expect-clipboard').unlink()
    assert 'Yattee playback helpers ready' in log.read_text()
    (root / 'expect-playback').unlink()

    # While a GPU guest holds the store lock, the CPU opt-out is refused like any other launch.
    (root / 'hold-guest').touch()
    (root / 'guest-running').unlink(missing_ok=True)
    p = subprocess.Popen([PHONE_SH, script, 'feather'], env={**env, **gpu_env}, cwd=root, text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        deadline = time.monotonic() + 10
        while not (root / 'guest-running').is_file():
            assert time.monotonic() < deadline and p.poll() is None, log.read_text()
            time.sleep(.01)
        assert 'another GPU launch' in run('aidoku', 1, IOSWINE_RENDERER='cpu')
    finally:
        # Never leave a held GPU launch behind the temporary directory.
        if p.poll() is None:
            p.send_signal(signal.SIGTERM)
        p.communicate(timeout=6)
    assert p.returncode == 143
    (root / 'hold-guest').unlink()
    selected.unlink()
    assert not list(root.glob('.iwm.*'))


def release_trustd_smoke(root):
    """Exercise release.sh --stage-trustd (--dry-run and staged swap) without touching homes or rollback dirs."""
    repo = root / 'builder'
    assets = repo / 'vendor-local/trust-launch-23G90'
    (assets / 'usr/libexec').mkdir(parents=True)
    bundle = assets / TRUST_BUNDLE
    (bundle / 'Anchors').mkdir(parents=True)
    trustd_bytes = b'synthetic-trustd-binary'
    (assets / 'usr/libexec/trustd').write_bytes(trustd_bytes)
    trustd_sha = hashlib.sha256(trustd_bytes).hexdigest()
    for bf in TRUST_BUNDLE_FILES:
        (bundle / bf).write_text(bf)
    # 7 required files + 12 extra plist/data files + 290 Anchors/*.cer = 309 total files.
    for i in range(12):
        (bundle / f'extra-{i:02d}.plist').write_text(f'extra-{i}')
    for i in range(290):
        (bundle / f'Anchors/a{i:03d}.cer').write_bytes(f'DER-{i}'.encode())

    def run(*cli, rc=0, **extra):
        proc = subprocess.run(['bash', repo / 'tools/release.sh', *cli], cwd=repo,
                              env={'PATH': f'{root}/bin:{os.defpath}', 'FAKE_DEVICE': str(root), **extra},
                              capture_output=True, text=True, timeout=20)
        assert proc.returncode == rc, (cli, proc)
        return proc

    # Pinned 23G90 SHA-256 check rejects synthetic binary by default; invalid override rejected.
    assert 'pinned 23G90 trustd SHA-256 mismatch' in run('--stage-trustd', '--dry-run', rc=1, FORBID_DEV='1').stderr
    assert 'invalid IOSWINE_TRUSTD_SHA256' in run('--stage-trustd', '--dry-run', rc=2,
                                                  FORBID_DEV='1', IOSWINE_TRUSTD_SHA256='not-hex').stderr

    # Wrong anchor count fails closed.
    extra_cer = bundle / 'Anchors/a290.cer'
    extra_cer.write_bytes(b'EXTRA')
    assert 'expected 290 anchor' in run('--stage-trustd', '--dry-run', rc=1,
                                        FORBID_DEV='1', IOSWINE_TRUSTD_SHA256=trustd_sha).stderr
    extra_cer.unlink()

    # Dry-run succeeds with ZERO dev.sh calls and verifies all 312 entries (broker + daemon + trustd + 309 bundle files).
    dry = run('--stage-trustd', '--dry-run', FORBID_DEV='1', IOSWINE_TRUSTD_SHA256=trustd_sha)
    assert 'Dry-run trustd stage ' in dry.stdout

    # Preserve existing trustd-state marker, homes, and classic-gpu candidates across failed & successful installs.
    state_marker = root / 'trustd-state/aidoku/marker'
    state_marker.parent.mkdir(parents=True, exist_ok=True)
    state_marker.write_text('keep-trustd-state')
    candidates_before = sorted(p.name for p in (root / 'classic-gpu').iterdir())
    run('--stage-trustd', rc=1, BAD_UPLOAD='1', IOSWINE_TRUSTD_SHA256=trustd_sha)
    assert state_marker.read_text() == 'keep-trustd-state'
    assert not list(root.glob('.incoming-trustd-stage-*')) and not list(root.glob('trustd-stage-*'))

    # Clean swap (both initial/existing replace and repeat upgrade) verifies manifest & modes.
    for _ in range(2):
        out = run('--stage-trustd', IOSWINE_TRUSTD_SHA256=trustd_sha)
        assert 'Staged trustd jail ' in out.stdout
        assert not list(root.glob('.incoming-trustd-stage-*')) and not list(root.glob('.trustd-prev-*'))
        assert not list(root.glob('trustd-stage-*'))
    tdir = root / 'trustd'
    assert stat.S_IMODE(tdir.stat().st_mode) == 0o700
    assert stat.S_IMODE((tdir / 'ioswine-trust-broker-android').stat().st_mode) == 0o555
    assert stat.S_IMODE((tdir / 'daemon.dylib').stat().st_mode) == 0o444
    assert stat.S_IMODE((tdir / 'usr/libexec/trustd').stat().st_mode) == 0o555
    assert stat.S_IMODE((tdir / 'SHA256SUMS').stat().st_mode) == 0o444
    lines = (tdir / 'SHA256SUMS').read_text().splitlines()
    assert len(lines) == 312, len(lines)
    assert state_marker.read_text() == 'keep-trustd-state'
    assert sorted(p.name for p in (root / 'classic-gpu').iterdir()) == candidates_before
    for app_name in ('Aidoku', 'Yattee', 'Feather'):
        assert (root / 'home' / app_name.lower() / 'Documents/from host.bin').read_bytes() == app_name.encode() + b'\x00\r\n\xff'
    # Restore write bits on 0555 dirs so TemporaryDirectory cleanup can remove them.
    for path in (tdir / 'System', tdir / 'usr'):
        for d in sorted(path.rglob('*'), reverse=True):
            if d.is_dir():
                d.chmod(0o755)
        path.chmod(0o755)


def package_smoke(root):
    """Exercise android/surface/src/server/package.sh keystore, NDK/ABI, 16K PT_LOAD and DT_NEEDED gates."""
    tree = root / 'pkg-tree'
    srv = tree / 'android/surface/src/server'
    (srv / 'res/values').mkdir(parents=True)
    (tree / 'android/surface/src/common').mkdir(parents=True)
    (tree / 'build/surface').mkdir(parents=True)
    (tree / 'tests/apps/MetalDrawableProbe/timing').mkdir(parents=True)
    (tree / 'tests/apps/MetalDrawableProbe/timing/frame_marker.h').write_text('/* marker */\n')
    shutil.copy(REPO / 'android/surface/src/server/package.sh', srv / 'package.sh')
    (srv / 'AndroidManifest.xml').write_text('<manifest/>')
    (srv / 'Dummy.java').write_text('package org.ioswine.surface; class Dummy {}')

    # Fake NDK & SDK with controllable readelf output to test every ELF/ABI gate.
    ndk = root / 'fake-ndk'
    ndk_bin = ndk / 'toolchains/llvm/prebuilt/linux-x86_64/bin'
    ndk_bin.mkdir(parents=True)
    stub(ndk_bin / 'clang', '''out=
while [ $# -gt 0 ]; do
    if [ "$1" = -o ]; then out=$2; shift 2; else shift; fi
done
printf 'ELF' > "$out"''')
    stub(ndk_bin / 'aarch64-linux-android29-clang', 'exit 0')
    stub(ndk_bin / 'aarch64-linux-android34-clang', 'exit 0')
    stub(ndk_bin / 'llvm-strip', 'exit 0')
    stub(ndk_bin / 'llvm-readelf', '''mode=$1; file=$2
case "$mode" in
    -h) printf '  Machine:                           %s\\n' "${FAKE_ARCH:-AArch64}" ;;
    -lW) printf '  LOAD 0x0 0x0 0x0 0x10 0x10 R %s\\n' "${FAKE_ALIGN:-0x4000}" ;;
    -d)
        printf ' 0x0 (NEEDED) Shared library: [libc.so]\\n'
        [ -z "${FAKE_EXTRA_NEEDED:-}" ] || printf ' 0x0 (NEEDED) Shared library: [%s]\\n' "$FAKE_EXTRA_NEEDED"
        ;;
esac''')

    sdk = root / 'fake-sdk'
    bt = sdk / 'build-tools/34.0.0'
    bt.mkdir(parents=True)
    (sdk / 'platforms/android-34').mkdir(parents=True)
    (sdk / 'platforms/android-34/android.jar').write_bytes(b'jar')
    stub(bt / 'aapt2', '''cmd=$1; shift
out=
while [ $# -gt 0 ]; do
    if [ "$1" = -o ]; then out=$2; shift 2; else shift; fi
done
printf 'AAPT2' > "$out"''')
    stub(bt / 'd8', '''out=
while [ $# -gt 0 ]; do
    if [ "$1" = --output ]; then out=$2; shift 2; else shift; fi
done
printf 'DEX' > "$out/classes.dex"''')
    stub(bt / 'zipalign', '''if [ "$1" = -c ]; then
    [ "$2" = -p ] && [ "$3" = 4 ] && [ -f "$4" ]
else
    cp "$4" "$5"
fi''')
    stub(bt / 'apksigner', '''cmd=$1; shift
if [ "$cmd" = sign ]; then
    ks=; out=; inp=
    while [ $# -gt 0 ]; do
        case "$1" in
            --ks) ks=$2; shift 2 ;;
            --out) out=$2; shift 2 ;;
            --ks-pass|--key-pass|--ks-key-alias) shift 2 ;;
            *) inp=$1; shift ;;
        esac
    done
    printf '%s\\n' "$ks" > "${out%/*}/used-keystore"
    cp "$inp" "$out"
elif [ "$cmd" = verify ]; then
    echo "Verifies"
fi''')

    tool_bin = root / 'pkg-tools'
    tool_bin.mkdir()
    stub(tool_bin / 'javac', '''d=
while [ $# -gt 0 ]; do
    if [ "$1" = -d ]; then d=$2; shift 2; else shift; fi
done
mkdir -p "$d/org/ioswine/surface"
printf 'CLASS' > "$d/org/ioswine/surface/Dummy.class"''')
    stub(tool_bin / 'keytool', '''if [ "$1" = -list ]; then
    ks=
    while [ $# -gt 0 ]; do
        if [ "$1" = -keystore ]; then ks=$2; shift 2; else shift; fi
    done
    [ -s "$ks" ]
else
    ks=
    while [ $# -gt 0 ]; do
        if [ "$1" = -keystore ]; then ks=$2; shift 2; else shift; fi
    done
    printf 'NEWKEY' > "$ks"
fi''')
    stub(tool_bin / 'zip', 'exit 0')
    stub(tool_bin / 'cmake', 'exit 1')  # exercise non-cmake fallback path too

    repo_ks = tree / 'build/surface/debug.keystore'
    repo_ks.write_bytes(b'repo-keystore-bytes')
    out_dir = root / 'pkg-out'

    def run_pkg(rc=0, **extra):
        env = {'PATH': f'{tool_bin}:/usr/bin:/bin', 'ANDROID_NDK_HOME': str(ndk),
               'ANDROID_SDK_ROOT': str(sdk), 'SURFACE_OUT_DIR': str(out_dir), **extra}
        proc = subprocess.run(['bash', srv / 'package.sh', 'apk'], cwd=tree, env=env,
                              capture_output=True, text=True, timeout=15)
        assert proc.returncode == rc, (extra, proc)
        return proc

    # Boolean validation & feature dependency gates.
    for key, bad_val in (('SURFACE_SCANOUT', 'true'), ('SURFACE_SCANOUT_TWO_CREDITS', '2'), ('SURFACE_SCANOUT_TIMING', 'yes')):
        assert f'invalid {key}' in run_pkg(rc=2, **{key: bad_val}).stderr
    assert 'two credits require SURFACE_SCANOUT=1' in run_pkg(rc=1, SURFACE_SCANOUT_TWO_CREDITS='1').stderr
    assert 'timing requires SURFACE_SCANOUT=1' in run_pkg(rc=1, SURFACE_SCANOUT_TIMING='1').stderr

    # Explicit nonexistent SURFACE_KEYSTORE fails closed without creating a new keystore.
    missing_ks = root / 'should-not-be-created.keystore'
    assert 'explicit SURFACE_KEYSTORE does not exist' in run_pkg(rc=1, SURFACE_KEYSTORE=str(missing_ks)).stderr
    assert not missing_ks.exists()

    # Missing target API clang wrapper in NDK fails closed.
    (ndk_bin / 'aarch64-linux-android29-clang').unlink()
    assert 'lacks aarch64-linux-android29-clang' in run_pkg(rc=1, SURFACE_SCANOUT='1').stderr
    stub(ndk_bin / 'aarch64-linux-android29-clang', 'exit 0')

    # ELF/ABI/16K/DT_NEEDED verification gates.
    assert 'not an AArch64 ELF' in run_pkg(rc=1, SURFACE_SCANOUT='1', FAKE_ARCH='Advanced Micro Devices X86-64').stderr
    assert '16 KiB (0x4000)' in run_pkg(rc=1, SURFACE_SCANOUT='1', FAKE_ALIGN='0x1000').stderr
    assert 'unexpected DT_NEEDED' in run_pkg(rc=1, SURFACE_SCANOUT='1', FAKE_EXTRA_NEEDED='libc++_shared.so').stderr

    # Default signing reuses repo build/surface/debug.keystore even with separate SURFACE_OUT_DIR.
    run_pkg(SURFACE_SCANOUT='1', SURFACE_SCANOUT_TWO_CREDITS='1', SURFACE_SCANOUT_TIMING='1')
    assert Path((out_dir / 'used-keystore').read_text().strip()).samefile(repo_ks)
    assert (out_dir / 'ioswine-surface.apk').is_file()


def dynamic_bundles_smoke(root):
    """Exercise launching arbitrary staged <Name>.app bundles and fail-closed validation."""
    bin_dir = root / 'bin'
    script = root / 'launch.sh'
    env = {'PATH': f'{bin_dir}:{os.defpath}'}
    log = root / 'last-run.log'
    calls = root / 'calls'
    candidate, = (root / 'classic-gpu').glob('[0-9a-f]' * 64)
    selected = root / 'classic-gpu/selected'

    def run(args, rc, **extra):
        result = subprocess.run([PHONE_SH, script, *args], cwd=root, env={**env, **extra}, text=True,
                                capture_output=True, timeout=10)
        assert result.returncode == rc, (args, extra, result, log.read_text())
        return result.stderr

    # Stage OpenCode.app with a binary plist (bplist00) and executable stem binary.
    opencode = root / 'OpenCode.app'
    opencode.mkdir()
    (opencode / 'Info.plist').write_bytes(plistlib.dumps(
        {'CFBundleExecutable': 'OpenCode', 'CFBundleIdentifier': 'ai.opencode.app'},
        fmt=plistlib.FMT_BINARY))
    (opencode / 'OpenCode').write_bytes(b'\xcf\xfa\xed\xfe')
    (opencode / 'OpenCode').chmod(0o755)

    # Stage CustomXml.app with XML plist naming a distinct CFBundleExecutable.
    custom_xml = root / 'CustomXml.app'
    custom_xml.mkdir()
    (custom_xml / 'Info.plist').write_text('<plist><dict><key>Plugin</key><dict>'
        '<key>CFBundleExecutable</key><string>Wrong</string></dict>'
        '<key>CFBundleExecutable</key><string>CustomMain</string></dict></plist>')
    (custom_xml / 'CustomMain').write_bytes(b'\xcf\xfa\xed\xfe')
    (custom_xml / 'CustomMain').chmod(0o755)

    # Negative fixtures: symlinked .app, symlinked Info.plist, missing/non-exec/symlinked executable,
    # and malicious XML CFBundleExecutable entries.
    (root / 'Link.app').symlink_to(opencode)
    sym_plist = root / 'SymPlist.app'
    sym_plist.mkdir()
    (sym_plist / 'Info.plist').symlink_to(opencode / 'Info.plist')
    (sym_plist / 'SymPlist').write_bytes(b'\xcf\xfa\xed\xfe')
    (sym_plist / 'SymPlist').chmod(0o755)
    missing_exe = root / 'MissingExe.app'
    missing_exe.mkdir()
    no_exe = plistlib.dumps({}, fmt=plistlib.FMT_BINARY)
    (missing_exe / 'Info.plist').write_bytes(no_exe)
    non_exec = root / 'NonExec.app'
    non_exec.mkdir()
    (non_exec / 'Info.plist').write_bytes(no_exe)
    (non_exec / 'NonExec').write_bytes(b'\xcf\xfa\xed\xfe')
    (non_exec / 'NonExec').chmod(0o644)
    sym_exe = root / 'SymExe.app'
    sym_exe.mkdir()
    (sym_exe / 'Info.plist').write_bytes(no_exe)
    (sym_exe / 'SymExe').symlink_to(opencode / 'OpenCode')

    log_before, calls_before = log.read_bytes(), calls.read_bytes()
    homes_before = sorted(p.name for p in (root / 'home').iterdir())

    for bad_name in ('../Evil.app', 'a/b.app', '.Hidden.app', '-Dash.app', 'Foo..Bar.app', '.app'):
        assert 'usage:' in run([bad_name], 2), bad_name
        assert 'invalid bundle name' in run(['--bundle', bad_name], 1), bad_name
    assert 'invalid bundle name' in run(['--bundle', 'OpenCode'], 1)
    assert 'usage:' in run(['--bundle'], 2)
    assert 'usage:' in run(['--bundle', 'OpenCode.app', 'extra'], 2)
    assert 'missing or symlinked app bundle' in run(['Link.app'], 1)
    assert 'missing or symlinked app bundle' in run(['--bundle', 'Link.app'], 1)
    assert 'missing or symlinked Info.plist' in run(['SymPlist.app'], 1)
    assert 'missing or non-executable bundle binary' in run(['MissingExe.app'], 1)
    assert 'missing or non-executable bundle binary' in run(['NonExec.app'], 1)
    assert 'missing or non-executable bundle binary' in run(['SymExe.app'], 1)

    evil_xml = root / 'EvilXml.app'
    evil_xml.mkdir()
    (evil_xml / 'EvilXml').write_bytes(b'\xcf\xfa\xed\xfe')
    (evil_xml / 'EvilXml').chmod(0o755)
    for bad_exec in ('../Evil', 'sub/Bin', '.hidden', '-flag', 'foo..bar', 'bin;touch INJECTION'):
        (evil_xml / 'Info.plist').write_bytes(plistlib.dumps(
            {'CFBundleExecutable': bad_exec}, fmt=plistlib.FMT_XML))
        assert 'invalid CFBundleExecutable' in run(['EvilXml.app'], 1), bad_exec
        assert not (root / 'INJECTION').exists()
    (evil_xml / 'Info.plist').write_text('<plist><dict><key>CFBundleExecutable</key></dict></plist>\n')
    assert 'invalid CFBundleExecutable' in run(['EvilXml.app'], 1)
    (evil_xml / 'Info.plist').write_bytes(plistlib.dumps(
        {'CFBundleExecutable': 'NotPresent'}, fmt=plistlib.FMT_XML))
    assert 'missing or symlinked bundle executable' in run(['EvilXml.app'], 1)

    plist = evil_xml / 'Info.plist'
    for bad in ('../Evil', 'sub/Bin', 'exec\n', 'bad\0name', '.hidden', '-flag', '', 12):
        plist.write_bytes(plistlib.dumps({'CFBundleExecutable': bad}, fmt=plistlib.FMT_BINARY))
        assert 'invalid CFBundleExecutable' in run(['EvilXml.app'], 1), bad
    plist.write_bytes(b'bplist00' + bytes(32))
    assert 'invalid CFBundleExecutable' in run(['EvilXml.app'], 1)
    (evil_xml / 'SymBin').symlink_to(opencode / 'OpenCode')
    (evil_xml / 'Info.plist').write_bytes(plistlib.dumps(
        {'CFBundleExecutable': 'SymBin'}, fmt=plistlib.FMT_XML))
    assert 'missing or symlinked bundle executable' in run(['EvilXml.app'], 1)

    assert log.read_bytes() == log_before and calls.read_bytes() == calls_before
    assert sorted(p.name for p in (root / 'home').iterdir()) == homes_before

    # Positive classic CPU launches: positional OpenCode.app and --bundle OpenCode.app.
    oc_home = root / 'home/bundle-opencode'
    for args in (['OpenCode.app'], ['--bundle', 'OpenCode.app']):
        run(args, 19)
        assert (root / 'guest-jsc').read_text() == '0:0:0'
        assert (root / 'guest-argv').read_text().splitlines() == ['OpenCode.app/OpenCode', *KEYBOARD_ARGS]
        assert (root / 'captured').read_text().splitlines() == [
            str(oc_home), str(oc_home), f'{oc_home}/tmp/', f'{oc_home}/Library/SharedResources']
        for directory in ('tmp', 'Documents', 'Library/Application Support', 'Library/Caches',
                          'Library/Preferences', 'Library/SharedResources'):
            assert (oc_home / directory).is_dir(), oc_home / directory
        assert 'app=bundle-opencode ===' in log.read_text()

    # Positive XML custom CFBundleExecutable launch.
    run(['--bundle', 'CustomXml.app'], 19)
    assert (root / 'guest-argv').read_text().splitlines() == ['CustomXml.app/CustomMain', *KEYBOARD_ARGS]
    cx_home = root / 'home/bundle-customxml'
    assert (root / 'captured').read_text().splitlines()[0] == str(cx_home)
    assert 'app=bundle-customxml ===' in log.read_text()

    # Launching --bundle Aidoku.app uses home/bundle-aidoku without colliding with home/aidoku.
    (root / 'Aidoku.app/Info.plist').write_bytes(plistlib.dumps(
        {'CFBundleExecutable': 'Aidoku'}, fmt=plistlib.FMT_XML))
    run(['--bundle', 'Aidoku.app'], 19)
    assert (root / 'captured').read_text().splitlines()[0] == str(root / 'home/bundle-aidoku')
    assert (root / 'home/aidoku/Documents/from host.bin').read_bytes() == b'Aidoku\x00\r\n\xff'

    # Positive GPU launch of staged OpenCode.app.
    executable = 'OpenCode Mobile'
    (opencode / 'OpenCode').rename(opencode / executable)
    # Mach-O is opened by the guest loader. Several actual unzipped store
    # bundles have 0644 binaries; an explicit regular-file entry is sufficient.
    (opencode / executable).chmod(0o644)
    (opencode / 'Info.plist').write_bytes(plistlib.dumps({
        'A': {'CFBundleExecutable': 'Decoy'}, 'CFBundleExecutable': executable,
        'Strings': [f'entry{i}' for i in range(300)]}, fmt=plistlib.FMT_BINARY))
    # A missing key falls back only to a real executable with the bundle stem.
    (non_exec / 'NonExec').chmod(0o755)
    run(['NonExec.app'], 19)
    assert (root / 'guest-argv').read_text().splitlines()[0] == 'NonExec.app/NonExec'
    selected.write_text(candidate.name + '\n')
    selected.chmod(0o600)
    (root / 'helper-mode').write_text('serve')
    (root / 'guest-running').unlink(missing_ok=True)
    gpu_env = {'FEATUREFLAGS_DISABLED': 'Test/A', 'FEATUREFLAGS_ENABLED': f'{SOLARIUM}:Test/B:{SOLARIUM}'}
    run(['OpenCode.app'], 19, JSC_useJIT='1', JavaScriptCoreUseJIT='1', GIGACAGE_ENABLED='1', **gpu_env)
    assert json.loads((root / 'gpu-guest-trace').read_text()) == [None, None, None]
    assert (root / 'helper-trace').read_text() == 'unset'
    log_text = log.read_text()
    assert 'app=bundle-opencode ===' in log_text and 'classic GPU scanout requested' in log_text
    selected.unlink()
    assert not list(root.glob('.iwm.*'))

    # All 8 newly staged App Store bundles: realistic XML vs bplist00 plists, 0644 vs 0755 Mach-O
    # binaries, distinct per-app homes, JSC JIT off, and ATT denied by default.
    staged_specs = [
        ('AIDA64.app', 'AIDA64', plistlib.FMT_XML, 0o644),
        ('Claude.app', 'Claude', plistlib.FMT_XML, 0o755),
        ('Telegram.app', 'Telegram', plistlib.FMT_BINARY, 0o755),
        ('SpeedTest.app', 'SpeedTest', plistlib.FMT_XML, 0o644),
        ('ChatGPT.app', 'ChatGPT', plistlib.FMT_XML, 0o644),
        ('YouTube.app', 'YouTube', plistlib.FMT_XML, 0o755),
        ('RedditApp.app', 'RedditApp', plistlib.FMT_XML, 0o755),
    ]
    seen_homes = {str(oc_home)}
    for bname, exe_name, fmt, mode in staged_specs:
        bdir = root / bname
        bdir.mkdir()
        (bdir / 'Info.plist').write_bytes(plistlib.dumps(
            {'CFBundleExecutable': exe_name, 'CFBundleIdentifier': f'org.test.{exe_name.lower()}'}, fmt=fmt))
        (bdir / exe_name).write_bytes(b'\xcf\xfa\xed\xfe')
        (bdir / exe_name).chmod(mode)
        run(['--bundle', bname], 19)
        assert (root / 'guest-jsc').read_text() == '0:0:0'
        assert (root / 'guest-att').read_text().strip() == 'denied'
        assert (root / 'guest-argv').read_text().splitlines() == [f'{bname}/{exe_name}', *KEYBOARD_ARGS]
        expected_slug = bname[:-4].lower()
        expected_home = str(root / 'home' / f'bundle-{expected_slug}')
        assert (root / 'captured').read_text().splitlines()[0] == expected_home
        assert expected_home not in seen_homes
        seen_homes.add(expected_home)
        assert f'app=bundle-{expected_slug} ===' in log.read_text()

    # IOSWINE_GLES=auto (and unset) automatically enables GLES for Telegram.app on GPU candidates.
    selected.write_text(candidate.name + '\n')
    selected.chmod(0o600)
    (root / 'gles-mode').write_text('serve')
    for extra_gles in ({}, {'IOSWINE_GLES': 'auto'}):
        for kind in ('gles', 'audio', 'vdec'):
            (root / f'{kind}-pid').unlink(missing_ok=True)
        (root / 'expect-gles').touch()
        (root / 'guest-running').unlink(missing_ok=True)
        run(['--bundle', 'Telegram.app'], 19, **gpu_env, **extra_gles)
        assert 'GLES helper ready' in log.read_text()
        assert 'app=bundle-telegram ===' in log.read_text()
        # AAudio/MediaCodec helpers are default OFF in 092.5 (IOSWINE_AUDIO/IOSWINE_VDEC=auto opts in).
        assert (root / 'gles-pid').is_file() and not (root / 'audio-pid').is_file() and not (root / 'vdec-pid').is_file()
        (root / 'expect-gles').unlink()
    # Explicit IOSWINE_GLES=0 disables GLES even for Telegram.app.
    (root / 'gles-pid').unlink(missing_ok=True)
    run(['--bundle', 'Telegram.app'], 19, IOSWINE_GLES='0', **gpu_env)
    assert not (root / 'gles-pid').exists()
    # Legacy GPU candidate without GLES/audio/vdec still launches Telegram.app cleanly under auto.
    legacy = root / 'legacy-candidate'
    legacy_digest = hashlib.sha256((legacy / 'SHA256SUMS').read_bytes()).hexdigest()
    legacy_in_store = candidate.parent / legacy_digest
    legacy.rename(legacy_in_store)
    selected.write_text(legacy_digest + '\n')
    selected.chmod(0o600)
    for kind in ('gles', 'audio', 'vdec'):
        (root / f'{kind}-pid').unlink(missing_ok=True)
    run(['--bundle', 'Telegram.app'], 19, **gpu_env)
    assert not any((root / f'{kind}-pid').exists() for kind in ('gles', 'audio', 'vdec'))
    legacy_in_store.rename(legacy)
    selected.unlink()
    assert not list(root.glob('.iwm.*'))


def dynamic_storage_smoke(root):
    """Use the APK's actual read-only storage helper, including both plist readers."""
    mirror = root / 'storage-fixture'
    base = mirror / 'ioswine'
    base.mkdir(parents=True)
    helper = mirror / 'storage'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O2', '-DISWS_STORAGE_HELPER',
                    REPO / 'android/surface/src/server/sysinfo.c', '-o', helper], check=True)
    for i in range(12):
        stem = f'Staged{i:02d}'
        bundle = base / (stem + '.app')
        bundle.mkdir()
        display, identifier = f'Reader {i} 本', f'org.example.reader{i}'
        (bundle / 'Info.plist').write_bytes(plistlib.dumps({
            'CFBundleDisplayName': display, 'CFBundleIdentifier': identifier,
            'Nested': {'CFBundleDisplayName': 'wrong'}}, fmt=(plistlib.FMT_BINARY, plistlib.FMT_XML)[i % 2]))
        home = base / 'home' / ('bundle-' + stem.lower())
        docs = home / 'Documents'
        cache = home / 'tmp'
        docs.mkdir(parents=True)
        cache.mkdir()
        (docs / 'book').write_bytes(b'd' * ((i + 1) * 4096))
        (cache / 'thumbnail').write_bytes(b't' * 8192)
        text = subprocess.check_output([helper, bundle.name], cwd=mirror, text=True)
        fields = dict(line.split('=', 1) for line in text.splitlines())
        assert fields['NAME'] == display and fields['ID'] == identifier, fields
        for field, directory in [('BUNDLE_KB', bundle), ('PRIVATE_KB', docs), ('PURGEABLE_KB', cache)]:
            blocks = directory.stat().st_blocks + sum(f.stat().st_blocks for f in directory.iterdir())
            assert int(fields[field]) == (blocks + 1) // 2, fields
    (base / 'Link.app').symlink_to(bundle)
    assert 'NAME=' not in subprocess.check_output([helper, 'Link.app'], cwd=mirror, text=True)
    assert subprocess.run([helper, '../Staged00.app'], cwd=mirror).returncode == 2

    # Exercise the actual su probe's glob, filesystem checks and record parser.
    # Only its fixed device root is substituted, inside the fake su process.
    (base / 'NotADirectory.app').touch()
    for bad in ('Bad..Stem.app', 'Bad\nName.app', 'Bad;Name.app'):
        (base / bad).mkdir()
        (base / bad / 'Info.plist').touch()
    (base / 'LinkedPlist.app').mkdir()
    (base / 'LinkedPlist.app/Info.plist').symlink_to(bundle / 'Info.plist')
    stub(mirror / 'pm', f'''[ "$1" = path ] && [ "$2" = org.ioswine.surface ] || exit 2
printf 'package:%s/base.apk\\n' "{mirror}"''')
    (mirror / 'lib/arm64').mkdir(parents=True)
    stub(mirror / 'lib/arm64/libioswine-storage.so', '[ "$1" = --session-status ] || exit 2')
    stub(mirror / 'su', '''[ "$1" = -c ] || exit 2
case "$2" in 'D=/data/local/tmp/ioswine; '*) exec sh -c "D=ioswine; ${2#*; }";; *) exit 2;; esac''')
    driver = mirror / 'probe.c'
    driver.write_text('''#include "sysinfo.h"
#include <stdio.h>
int main(void) {
    isws_sysinfo_t sys;
    isws_sysinfo_collect(&sys, ISWS_APP_COUNT);
    for (unsigned i = 0; i < sys.staged_count; ++i) puts(sys.staged[i]);
    return !sys.root_available;
}
''')
    src = REPO / 'android/surface/src/server'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-I', src, driver, src / 'sysinfo.c',
                    '-o', mirror / 'probe'], check=True)
    names = subprocess.check_output([mirror / 'probe'], cwd=mirror, text=True,
                                    env={**os.environ, 'PATH': f'{mirror}:{os.defpath}'})
    assert names.splitlines() == [f'Staged{i:02d}.app' for i in range(12)], names


@lru_cache(maxsize=1)
def build_gate_fixture():
    subprocess.run(['sh', 'tests/host/loader_boot_test.sh', '--build-gate-fixture'], cwd=REPO, check=True)


class LoaderGateTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build_gate_fixture()

    def test_blocks_until_go_and_removes_fd_and_environment(self):
        subprocess.run([GATE_FIXTURE, 'gate-go'], cwd=REPO, timeout=5, check=True)

    def test_eof_before_guest_initializer(self):
        subprocess.run([GATE_FIXTURE, 'gate-eof'], cwd=REPO, timeout=5, check=True)

    def test_bad_byte_before_guest_initializer(self):
        subprocess.run([GATE_FIXTURE, 'gate-bad'], cwd=REPO, timeout=5, check=True)


def test_launch():
    build_gate_fixture()
    scratch = REPO / 'build'
    scratch.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch, prefix='phone launch ') as temp:
        smoke(Path(temp))
        qrun_smoke(Path(temp))
        gpu_smoke(Path(temp))
        trustd_smoke(Path(temp))
        webkit_smoke(Path(temp))
        settings_smoke(Path(temp))
        dynamic_bundles_smoke(Path(temp))
        dynamic_storage_smoke(Path(temp))
        release_trustd_smoke(Path(temp))
        package_smoke(Path(temp))


def test_serve_metal_cache():
    """Two helper lifetimes and private sockets share one verified cache cwd."""
    source = LAUNCH_SH.read_text()
    serve = 'serve_metal() {' + source.split('\nserve_metal() {', 1)[1].split('\n}', 1)[0] + '\n}'
    scratch = REPO / 'build'
    scratch.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as tmp:
        root = Path(tmp)
        store = root / 'store'
        cache = store / 'verified-cache'
        cache.mkdir(parents=True, mode=0o700)
        bb = root / 'busybox'
        stub(bb, '[ "$1:$2" = setuidgid:10123:10123 ] || exit 1; shift 2; exec "$@"')
        for trace in ('0', '1'):
            run = root / f'run-{trace}'
            run.mkdir()
            stub(run / 'helper', '''set -eu
[ ! -e /proc/self/fd/9 ]
[ "$IOSWINE_METAL_CACHE_DIR" = . ]
[ "$IOSWINE_VK_PIPELINE_CACHE" = ./pipeline.vkcache ]
echo "${IOSWINE_CA_SCENE_TRACE-unset}" >> "$IOSWINE_VK_PIPELINE_CACHE"''')
            env = dict(os.environ, store=str(store), run=str(run), BB=str(bb), cache_leaf=cache.name,
                       presenter_uid='10123', ca_scene_trace=trace, scanout_credits='1',
                       IOSWINE_METAL_HELPER_SOCK=str(run / 'io/iwm'), IOSWINE_VK_PIPELINE_CACHE='/bad')
            # Cgroup placement needs root on the phone; it is best effort and untested here.
            subprocess.run([PHONE_SH, '-ec', 'place_top_app_self() { :; }\n' + serve + '\nexec 9<"$store"\nserve_metal'],
                           env=env, check=True)
        assert (cache / 'pipeline.vkcache').read_text().splitlines() == ['unset', '1']


def test_mksh_patterns():
    """zeus runs launch.sh under mksh, where | inside a ${var#pattern} or
    ${var%pattern} is alternation: ${x##*|} expands to the empty string."""
    import re as _re
    for n, line in enumerate(LAUNCH_SH.read_text().splitlines(), 1):
        code = line.split('#', 1)[0] if line.lstrip().startswith('#') else line
        for m in _re.finditer(r'\$\{[A-Za-z_][A-Za-z0-9_]*(##|#|%%|%)([^}]*)\}', code):
            assert '|' not in m.group(2), f'launch.sh:{n}: | in an mksh pattern expansion: {m.group(0)}'


def load_tests(loader, tests, pattern):
    tests.addTest(unittest.FunctionTestCase(test_mksh_patterns))
    tests.addTest(unittest.FunctionTestCase(test_serve_metal_cache))
    tests.addTest(unittest.FunctionTestCase(test_launch))
    return tests


if __name__ == '__main__':
    if len(sys.argv) > 1:
        entry = {
            'standin-dev': standin_dev,
            'standin-helper': standin_helper,
            'standin-playback-helper': standin_playback_helper,
            'standin-gpu-guest': standin_gpu_guest,
            'standin-trust-broker': standin_trust_broker,
            'standin-trust-guest': standin_trust_guest,
        }
        sys.exit(entry[sys.argv[1]](*sys.argv[2:]))
    test_launch()
    print('phone launch passed: classic apps, old and playback GPU candidates, opt-in GLES/AAudio, clipboard and trustd, authenticated selection and rollback, release dry-run/trustd/package checks, qrun argv, validated presenter settings, non-root WebKit guests')
