#!/usr/bin/env python3
"""Standalone qmatrix smoke: stub qexplore, real report parser, no guest or IPA."""

import importlib.util
import json
import os
from pathlib import Path
import plistlib
import runpy
import select
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
STUB = '''#!/usr/bin/env python3
import os, signal, socket, sys
from pathlib import Path
seed, seconds = sys.argv[1:]
exe = Path(os.environ['QEXE'])
assert exe.is_file() and os.environ['QID'] == 'qmatrix' and os.nice(0) >= 10
out = Path(os.environ['QEXPLORE_OUTDIR'])
def log(body, reason, rc):
    (out / (seed+'-1.log')).write_text(body + f'\\n[qexplore] seed={seed} run=1 reason={reason} rc={rc} elapsed=7s frames=999\\n')
if os.getenv('READY'):
    def stop(*args):
        log('', 'interrupted', '?'); sys.exit(143)
    signal.signal(signal.SIGTERM, stop)
    with socket.socket(socket.AF_UNIX) as s: s.connect(os.environ['READY'])
    signal.pause()
elif seed == '7':
    (out / (seed+'-1.log')).write_bytes(Path(os.environ['REPLAY']).read_bytes())
elif seed == '8':
    (out / (seed+'-1.qrun')).write_text('stub failure'); sys.exit(17)
elif exe.name == 'Yattee':
    assert seconds == '30'
    log('[loader] FATAL: Frameworks/libswiftCore.dylib needs @rpath/libswiftCore.dylib (not found)', 'exit', 1)
elif seed == '4': log('', 'budget', '?')
elif seed == '5': log('[carender] frame 1 src=ca', 'stall', '?')
elif seed == '6': log('[carender] frame 1 src=ca', 'budget', '?')
else:
    log('[loader] boot: main 0x100010000\\n[carender] frame 1 src=ca\\n[monkey] row 2\\n[touch] down x=1 y=2\\n[touch] sendEvent: reached with touch count 1\\n[touch] window sendEvent:', 'budget', '?')
'''


def smoke(root):
    tools = root / 'tools'
    tools.mkdir()
    for name in ('qmatrix', 'qexplore-report', 'qhost_lock.py'):
        shutil.copy(REPO / 'tools' / name, tools / name)
    pidof = '''#!/bin/sh
if [ "$1" = -s ]; then [ -n "$STUB_BUSY" ] || exit 1; fi
echo "${TEST_PID:-$$}"
'''
    for name, body in [('qexplore', STUB), ('pidof', pidof)]:
        (tools / name).write_text(body)
        (tools / name).chmod(0o755)
    for name, version, bundle_id in [('Feather', 'feather-2.9.0', 'thewonderofyou.Feather'), ('Yattee', 'yattee-1.5.1', 'stream.yattee.app')]:
        bundle = root / ('override with spaces' if name == 'Feather' else 'vendor-local/apps') / version / 'x/Payload' / (name+'.app')
        bundle.mkdir(parents=True)
        info = dict(CFBundleExecutable=name, CFBundleIdentifier=bundle_id, UILaunchScreen={})
        (bundle / 'Info.plist').write_bytes(plistlib.dumps(info))
        (bundle / name).write_text('fixture only')
        if name == 'Feather':
            feather = str(bundle / name)

    # Give this fixture its own kernel lock name, independent of a real campaign.
    guard = tools / 'qhost_lock.py'
    assert guard.read_text().count('\\0ioswine-qmatrix') == 1
    guard.write_text(guard.read_text().replace('\\0ioswine-qmatrix', '\\0qmatrix-test-'+root.name))
    cmd = [str(tools / 'qmatrix')]
    env = dict(os.environ, PATH=str(tools)+':'+os.environ['PATH'], READY='', STUB_BUSY='')
    def run(args, rc, **extra):
        result = subprocess.run(cmd+args, cwd=root, env={**env, **extra}, capture_output=True, text=True, timeout=10)
        assert result.returncode == rc, result
        if result.stdout.startswith('qmatrix: /'):
            path = Path(result.stdout.splitlines()[0][9:])
            return path, json.loads(path.read_text())

    run([], 2)
    chosen = ['--bundle', 'feather='+feather, '--seed', '3']
    p1, data = run(chosen+['--budget', 'yattee=30', 'aidoku', 'yattee', 'feather'], 1)
    a, y, f = data['jobs']
    assert a['status'] == 'missing-bundle' and a['explorer_rc'] is None
    assert y['attempts'][0]['result'] == 'pre-main-fatal' and y['attempts'][0]['rc'] == '1'
    assert '@rpath/libswiftCore.dylib' in y['attempts'][0]['reason']
    assert f['status'] == 'passed' and f['attempts'][0]['frames'] == 1
    assert f['attempts'][0]['polled_activity'] is None
    p2, data = run(chosen+['--seed','4','--seed','5','--seed','6','--seed','8','feather'], 1)
    assert p1 != p2 and p1.is_file()
    assert [j['attempts'][0]['result'] for j in data['jobs'][:-1]] == ['frames+verified-touches','no-presented-frame','frame-stall','frames-without-verified-touches']
    assert data['jobs'][-1]['explorer_rc'] == 17 and data['jobs'][-1]['unfinished'] == ['8-1.qrun']
    # A partial record and a failed present at an early poll, an exercised
    # window, then 29s without a new frame. Output after the last poll is untimed.
    frame = b'\xff\r\n[snapshot] frame 1 rc=-1\n[carender] frame 2 src=ca\n'
    window = frame + b'[touch] down x=1 y=2\n[touch] sendEvent: reached with touch count 1\n[touch] window sendEvent:\n'
    replay = root / 'replay.log'
    replay.write_bytes(window + b'[snapshot] frame 3 rc=0\n[touch] window sendEvent:\n\n' + (
        f'[qexplore-poll] bytes={len(frame)-1} elapsed_ms=0\n'
        f'[qexplore-poll] bytes={len(frame)} elapsed_ms=1010\n[monkey] row 2\n'
        f'[qexplore-poll] bytes={len(window)} elapsed_ms=3030\n'
        f'[qexplore-poll] bytes={len(window)} elapsed_ms=30030\n'
        '[qexplore] seed=7 run=1 reason=budget rc=? elapsed=31s frames=2 stall_phase=none\n').encode())
    replay_args = ['--seed', '7', '--seconds', '31', '--bundle', 'feather='+feather, 'feather']
    _, data = run(replay_args, 0, REPLAY=str(replay))
    attempt = data['jobs'][0]['attempts'][0]
    assert attempt['result'] == 'frames+verified-touches' and attempt['frames'] == attempt['window_events'] == 2
    assert attempt['polled_activity'] == dict(through_ms=30030, frame_records=1, window_records=1,
        first_frame_ms=1010, first_window_ms=3030, frame_quiet_ms=29020, window_quiet_ms=27000)
    failed = '[snapshot] frame 1 rc=-1\n'
    replay.write_text(f'{failed}[qexplore-poll] bytes={len(failed)} elapsed_ms=30030\n'
                      '[qexplore] seed=7 run=1 reason=budget rc=? elapsed=31s frames=0\n')
    _, data = run(replay_args, 1, REPLAY=str(replay))
    assert data['jobs'][0]['attempts'][0]['polled_activity'] == dict(through_ms=30030, frame_records=0,
        window_records=0, first_frame_ms=None, first_window_ms=None, frame_quiet_ms=None, window_quiet_ms=None)
    one = chosen+['feather']
    _, busy = run(one, 75, STUB_BUSY='1')
    assert busy['jobs'][0]['explorer_rc'] is None
    with socket.socket(socket.AF_UNIX) as ready:
        ready.bind(str(root/'ready')); ready.listen(); ready.settimeout(6)
        with subprocess.Popen(cmd+one, cwd=root, env={**env, 'READY':str(root/'ready')}, stdout=subprocess.PIPE, text=True) as child:
            try:
                ready.accept()[0].close()
                run(one+['--out','other-output'], 75)
            finally:
                child.terminate()
            text, _ = child.communicate(timeout=8)
            result = json.loads(Path(text.splitlines()[0][9:]).read_text())
            assert child.returncode == 143 and result['status'] == 'interrupted' and result['jobs'][0]['explorer_rc'] == 143
    run(one, 0)
    session_smoke(root, env, feather, cmd+one)


def qrun_argv_smoke(root, env, ui_exe):
    mirror = Path(env['QSTAGE'])
    env = dict(env, READY='', QVSYNC_HZ='30', IOSWINE_LOCAL_KEYBOARD='1')
    env.pop('QID', None)
    literals = ['', 'two words', '*', "'\"\\", '$(echo expanded); $HOME', 'a\nb', '--', '']
    audio = ['AudioRemoteIOProbe', '--restart', *literals]
    manifest = ['-instancesManifest', 'http://127.0.0.1:18780/locations.json',
                '-countryOfPublicInstances', 'Loopback-076', *literals]
    cases = [([], ['Aidoku.app/Aidoku']), (['5'], ['Aidoku.app/Aidoku']), (['5', *audio], audio),
             (['5', ui_exe, *manifest], [ui_exe, '-_UIRemoteKeyboardsEnabled', 'NO', *manifest])]
    for qid in ('', 'argv'):
        sfx = '-q' + qid if qid else ''
        run_env = env.copy()
        presenter_args = []
        if qid:
            run_env['QID'] = qid
            presenter_args = ['--socket', 'ioswine-surface' + sfx, '-c', str(mirror / f'hostpresent{sfx}.ctl'),
                              '-o', str(mirror / f'host-frame{sfx}.png')]
        hp_log = mirror / f'hostpresent{sfx}.log'
        for present in ('0', '1'):
            for cli, expected in cases:
                hp_log.unlink(missing_ok=True)
                result = subprocess.run([root / 'tools/qrun', *cli], cwd=root, env=dict(run_env, QPRESENT=present),
                                        capture_output=True, text=True, timeout=5)
                assert result.returncode == 0 and result.stdout == 'rc=19 frames=0\n', result
                actual = json.loads((mirror / f'q{sfx}.log').read_text())
                assert actual == ['./ioswine-loader', *expected], (cli, actual)
                if present == '1':
                    assert json.loads(hp_log.read_text()) == [*presenter_args, '--vsync-hz', '30']
                else:
                    assert not hp_log.exists()


def session_smoke(root, env, feather, matrix):
    """Use the real four launchers, a private mirror and two sleeping stand-ins."""
    tools = root / 'tools'
    mirror = root / 'mirror'
    mirror.mkdir()
    for name in ('qrun', 'qtap', 'qexplore', 'qsession.sh'):
        shutil.copy(REPO / 'tools' / name, tools / name)
    hp = root / 'build/hostpresent'
    hp.write_text('''#!/usr/bin/env python3
import json, os, signal, socket, sys
from pathlib import Path
print(json.dumps(sys.argv[1:]), flush=True)
Path('presenter-pid').write_text(str(os.getpid()))
ctl = sys.argv[sys.argv.index('-c')+1] if '-c' in sys.argv else 'hostpresent.ctl'
os.mkfifo(ctl)
if os.environ.get('QID') == '3':
    with open(ctl) as fifo: assert fifo.readline()
    with socket.socket(socket.AF_UNIX) as s: s.connect(os.environ['READY'] + '-action')
signal.pause()
''')
    hp.chmod(0o755)
    emulator = tools / 'stub-guest'
    emulator.write_text('''#!/usr/bin/env python3
import json, os, signal, socket, sys
assert os.environ['IOSWINE_TOUCH_TAP_HACK'] == os.environ['EXPECT_TAP_HACK']
assert os.environ['PTHREAD_MUTEX_USE_ULOCK'] == os.environ['EXPECT_ULOCK']
if not os.environ['READY']:
    print(json.dumps(sys.argv[1:]))
    sys.exit(19)
frames = ''.join(f'[carender] frame {n} src=ca\\n' for n in range(20))
os.write(1, (frames + '[touch] window sendEvent:\\n').encode())
with socket.socket(socket.AF_UNIX) as s:
    s.connect(os.environ['READY']); s.sendall(str(os.getpid()).encode())
signal.pause()
''')
    emulator.chmod(0o755)
    qrun = [tools/'qrun', '40', feather]
    qtap = [tools/'qtap', 'shots', 'wait 300']
    cases = [('', qrun, signal.SIGINT), ('', qtap, signal.SIGTERM),
             ('3', [tools/'qexplore', '3', '40'], signal.SIGHUP), ('qmatrix', matrix, signal.SIGTERM)]
    env = dict(env, QSTAGE=str(mirror), QEMU=str(emulator), QPRESENT='1', QEXE=feather,
                QENV='', QEXPLORE_OUTDIR=str(root/'explore'),
                EXPECT_TAP_HACK='0', EXPECT_ULOCK='1', IOSWINE_TOUCH_TAP_HACK='', PTHREAD_MUTEX_USE_ULOCK='',
                READY=str(root/'guest-ready'), IOSWINE_QLOCK_FD='1')  # Not a bound socket.
    qrun_argv_smoke(root, env, feather)
    qrun_loader_smoke(root, env)
    with socket.socket(socket.AF_UNIX) as ready, socket.socket(socket.AF_UNIX) as action, subprocess.Popen(['bash', '-c', 'exec -a qemu sleep 90']) as unrelated:
        ready.bind(env['READY']); ready.listen(); ready.settimeout(5)
        action.bind(env['READY']+'-action'); action.listen(); action.settimeout(5)
        try:
            env['TEST_PID'] = str(unrelated.pid)
            legacy_log = mirror / 'q.log'
            legacy_log.write_text('legacy guest\n')
            blocked = subprocess.run(qtap, cwd=root, env=dict(env, QID='', STUB_BUSY='1'), capture_output=True, timeout=3)
            assert blocked.returncode == 75 and legacy_log.read_text() == 'legacy guest\n' and not (root/'shots').exists()
            for qid, command, interrupt in cases:
                sfx = '-q'+qid if qid else ''
                home = mirror / 'home/apps/thewonderofyou.Feather' / ('run-'+qid if qid else 'default')
                home.mkdir(parents=True, exist_ok=True)
                previous = home / 'previous'
                previous.touch()
                if qid:  # A stale diagnostic PID must never select a process to kill.
                    (mirror / f'qemu{sfx}.pid').write_text(str(unrelated.pid))
                args = dict(cwd=root, env=dict(env, QID=qid))
                if command == qtap:  # Explicit A/B settings override the phone defaults.
                    args['env'].update(EXPECT_TAP_HACK='1', EXPECT_ULOCK='0', IOSWINE_TOUCH_TAP_HACK='1', PTHREAD_MUTEX_USE_ULOCK='0')
                child = subprocess.Popen(command, **args, stdout=subprocess.PIPE, text=True)
                try:
                    with ready.accept()[0] as connection:
                        guest = int(connection.recv(32))
                    if command == qtap:  # Interrupt the long wait (signal the parent alone).
                        assert select.select([child.stdout], [], [], 5)[0]
                        assert child.stdout.readline().startswith('booted in ')
                    if qid == '3':  # Wait for the live watchdog to observe the static guest log.
                        action.accept()[0].close()
                    assert previous.exists() == (not qid)
                    previous.touch()
                    log = mirror / f'q{sfx}.log'
                    contents = log.read_bytes()
                    ctl = mirror / f'hostpresent{sfx}.ctl'
                    inode = ctl.stat().st_ino
                    for _, contender, _ in cases:
                        blocked = subprocess.run(contender, **args, capture_output=True, timeout=3)
                        assert blocked.returncode == 75, blocked
                    assert contents == log.read_bytes() and ctl.stat().st_ino == inode and previous.exists()
                finally:
                    child.send_signal(interrupt)
                    child.communicate(timeout=6)
                assert child.returncode == (130 if interrupt == signal.SIGINT else 143), child.returncode
                assert unrelated.poll() is None and not ctl.exists() and not list(mirror.glob('*.pid'))
                if command == qtap:
                    assert (root/'shots/q.log').read_bytes() == contents and 'frames=20' in (root/'shots/qrun.txt').read_text()
                    assert not list((root/'shots').glob('.qtap.*'))
                if qid == '3':
                    record = runpy.run_path(str(tools/'qexplore-report'))['parse_log'](str(root/'explore/3-1.log'))
                    activity = record['polled_activity']
                    assert record['end_reason'] == 'interrupted' and activity['frame_records'] == 20 and activity['window_records'] == 1
                    assert 0 <= activity['first_frame_ms'] <= activity['first_window_ms'] <= activity['through_ms']
                for pid in (guest, int((mirror/'presenter-pid').read_text())):
                    assert not Path(f'/proc/{pid}').exists(), f'child {pid} survived cleanup'
        finally:
            unrelated.terminate()
    result = subprocess.run(qrun, cwd=root, env=dict(env, QID='', QEMU='/bin/true'),
                            capture_output=True, text=True, timeout=5)
    assert result.returncode == 0 and 'rc=0 frames=0' in result.stdout, result


def qrun_loader_smoke(root, env):
    """Verify qrun selects build/ioswine-loader / QLOADER and preserves clipboard env."""
    mirror = Path(env['QSTAGE'])
    inspector = root / 'tools/stub-loader-env'
    inspector.write_text('''#!/usr/bin/env python3
import json, os, sys
keys = ('IOSWINE_CLIPBOARD_BRIDGE', 'IOSWINE_CLIPBOARD_UID', 'IOSWINE_CLIPBOARD_SOCKET',
        'IOSWINE_SYSROOT', 'IOSWINE_LSK', 'IOSWINE_EDIT_NONCE')
print(json.dumps({'argv': sys.argv[1:], 'env': {k: os.environ.get(k) for k in keys}}))
sys.exit(19)
''')
    inspector.chmod(0o755)
    base_env = dict(env, QEMU=str(inspector), QPRESENT='0', READY='')
    base_env.pop('QID', None)
    base_env.pop('QLOADER', None)

    def invoke(extra_env, cwd=root):
        res = subprocess.run([root / 'tools/qrun', '5', 'EditProbe.app/EditProbe'],
                             cwd=cwd, env={**base_env, **extra_env},
                             capture_output=True, text=True, timeout=5)
        return res

    # 1. Without build/ioswine-loader or QLOADER, qrun falls back to ./ioswine-loader.
    res = invoke({})
    assert res.returncode == 0 and res.stdout == 'rc=19 frames=0\n', res
    out = json.loads((mirror / 'q.log').read_text())
    assert out['argv'] == ['./ioswine-loader', 'EditProbe.app/EditProbe'], out

    # 2. When build/ioswine-loader is built & executable, qrun prefers it over stale ./ioswine-loader.
    built_loader = root / 'build/ioswine-loader'
    built_loader.write_text('#!/bin/sh\n')
    built_loader.chmod(0o755)
    try:
        res = invoke({})
        assert res.returncode == 0 and res.stdout == 'rc=19 frames=0\n', res
        out = json.loads((mirror / 'q.log').read_text())
        assert out['argv'] == [str(built_loader), 'EditProbe.app/EditProbe'], out

        # 3. Explicit QLOADER overrides build/ioswine-loader (abs with spaces, caller-relative, $D-relative).
        spaced_dir = root / 'loader with spaces'
        spaced_dir.mkdir()
        spaced_loader = spaced_dir / 'custom-loader'
        spaced_loader.write_text('#!/bin/sh\n')
        spaced_loader.chmod(0o755)

        res = invoke({'QLOADER': str(spaced_loader)})
        assert res.returncode == 0, res
        out = json.loads((mirror / 'q.log').read_text())
        assert out['argv'][0] == str(spaced_loader), out

        res = invoke({'QLOADER': 'loader with spaces/custom-loader'}, cwd=root)
        assert res.returncode == 0, res
        out = json.loads((mirror / 'q.log').read_text())
        assert out['argv'][0] == str(spaced_loader.resolve()), out

        staged_loader = mirror / 'ioswine-loader'
        staged_loader.write_text('#!/bin/sh\n')
        staged_loader.chmod(0o755)
        res = invoke({'QLOADER': './ioswine-loader'}, cwd=root)
        assert res.returncode == 0, res
        out = json.loads((mirror / 'q.log').read_text())
        assert out['argv'][0] == './ioswine-loader', out

        # 4. Non-existent or non-executable QLOADER fails fast without launching QEMU.
        nonexec = root / 'nonexec-loader'
        nonexec.write_text('#!/bin/sh\n')
        nonexec.chmod(0o644)
        for bad in (str(root / 'missing-loader'), str(nonexec)):
            res = invoke({'QLOADER': bad})
            assert res.returncode == 1 and 'QLOADER not executable' in res.stderr, (bad, res)

        # 5. EditProbe/replay.py guest_env pins QLOADER + clipboard/sysroot/lsk vars and passes through qrun.
        spec = importlib.util.spec_from_file_location('editprobe_replay', REPO / 'tests/apps/EditProbe/replay.py')
        replay = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(replay)
        sysroot = root / 'private-sysroot'
        (sysroot / 'usr/lib/ioswine').mkdir(parents=True)
        (sysroot / 'usr/lib/ioswine/pasted.dylib').write_bytes(b'stub')
        nonce = '0123456789abcdef0123456789abcdef'
        sock = 'ioswine-edit-pc.' + nonce
        default_env = replay.guest_env(sysroot, 'edit-test', nonce, sock)
        assert default_env['QLOADER'] == str((REPO / 'build/ioswine-loader').resolve()), default_env
        assert default_env['IOSWINE_CLIPBOARD_BRIDGE'] == '1'
        assert default_env['IOSWINE_CLIPBOARD_UID'] == str(os.getuid())
        assert default_env['IOSWINE_CLIPBOARD_SOCKET'] == '@' + sock
        assert default_env['IOSWINE_SYSROOT'] == str(sysroot.resolve())
        assert default_env['IOSWINE_LSK'] == str(REPO / 'build/libsystem_kernel.dylib')
        assert default_env['IOSWINE_EDIT_NONCE'] == nonce

        replay_env = replay.guest_env(sysroot, 'edit-test', nonce, sock, loader=built_loader)
        replay_env.update(QEMU=str(inspector), QPRESENT='0', QSTAGE=str(mirror),
                          PATH=base_env['PATH'], IOSWINE_QLOCK_FD='1')
        res = subprocess.run([root / 'tools/qrun', '5', 'EditProbe.app/EditProbe'],
                             cwd=root, env=replay_env, capture_output=True, text=True, timeout=5)
        assert res.returncode == 0 and res.stdout == 'rc=19 frames=0\n', res
        out = json.loads((mirror / 'q-qedit-test.log').read_text())
        assert out['argv'] == [str(built_loader.resolve()), 'EditProbe.app/EditProbe'], out
        assert out['env'] == {
            'IOSWINE_CLIPBOARD_BRIDGE': '1',
            'IOSWINE_CLIPBOARD_UID': str(os.getuid()),
            'IOSWINE_CLIPBOARD_SOCKET': '@' + sock,
            'IOSWINE_SYSROOT': str(sysroot.resolve()),
            'IOSWINE_LSK': str(REPO / 'build/libsystem_kernel.dylib'),
            'IOSWINE_EDIT_NONCE': nonce,
        }, out
    finally:
        built_loader.unlink(missing_ok=True)


class QMatrixTest(unittest.TestCase):
    def test_qmatrix_and_qrun_smoke(self):
        scratch = REPO / 'build'
        scratch.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=scratch) as tmp:
            smoke(Path(tmp))

    def test_editprobe_replay_requires_built_loader(self):
        scratch = REPO / 'build'
        scratch.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=scratch) as tmp:
            fake_root = Path(tmp)
            app_dir = fake_root / 'tests/apps/EditProbe'
            pb_dir = fake_root / 'tests/apps/PasteboardProbe/runtime'
            app_dir.mkdir(parents=True)
            pb_dir.mkdir(parents=True)
            shutil.copy(REPO / 'tests/apps/EditProbe/replay.py', app_dir / 'replay.py')
            shutil.copy(REPO / 'tests/apps/PasteboardProbe/runtime/pc.py', pb_dir / 'pc.py')
            sysroot = fake_root / 'sysroot'
            (sysroot / 'usr/lib/ioswine').mkdir(parents=True)
            (sysroot / 'usr/lib/ioswine/pasted.dylib').write_bytes(b'stub')
            res = subprocess.run([sys.executable, str(app_dir / 'replay.py'), '--sysroot', str(sysroot)],
                                 capture_output=True, text=True, timeout=5)
            self.assertEqual(res.returncode, 2)
            self.assertIn('build/ioswine-loader', res.stderr)


if __name__ == '__main__':
    scratch = REPO / 'build'
    scratch.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as tmp:
        smoke(Path(tmp))
    print('qmatrix stub smoke passed (selection, bundles, outcomes, guest/presenter argv, loader/clipboard env, four-way exclusion, homes, interrupt cleanup)')
