"""Worker for qemu-app.sh (runs inside one offline PID/network namespace)."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time

from sheet_motion import evaluate
from qemu_crawl_ui import crawl_steps

TOOLS = Path(__file__).resolve().parent
FLOWS = {
    'OpenCode': ['tap 720 2676', 'wait 18', 'tap 154 420', 'wait 10'],
    'RedditApp': ['swipe 720 2200 720 1100 320', 'wait 3', 'tap 140 210', 'wait 3'],
    # In a fresh offline home the first interactive views are onboarding
    # screens. Positions come from server readbacks, not the phone's feed.
    'YouTube': ['wait 10', 'tap 720 2950', 'wait 5', 'swipe 720 2200 720 1100 320', 'wait 3'],
    'DuckDuckGo': ['wait 12', 'tap 467 1900', 'wait 3', 'swipe 720 2200 720 1100 320', 'wait 3'],
    'SpeedTest': ['wait 15', 'tap 720 2780', 'wait 3', 'tap 720 2780', 'wait 5'],
}


def actions(parser, specs):
    for spec in specs:
        parts = spec.split()
        if parts and parts[0] == 'wait' and len(parts) == 2:
            try:
                seconds = float(parts[1])
            except ValueError:
                parser.error(f'invalid wait: {spec}')
            if 0 <= seconds <= 90:
                yield 'wait', seconds
                continue
        if parts and (parts[0], len(parts)) in {('tap', 3), ('swipe', 6)}:
            if all(p.isascii() and p.isdecimal() for p in parts[1:]):
                values = list(map(int, parts[1:]))
                if all(v < limit for v, limit in zip(values, [1440, 3200, 1440, 3200, 5001])):
                    yield parts[0], ' '.join(parts)
                    continue
        parser.error(f'invalid control command: {spec}')


def pss(pid):
    try:
        with Path(f'/proc/{pid}/smaps_rollup').open() as rollup:
            for line in rollup:
                if line.startswith('Pss:'):
                    return int(line.split()[1])
    except (OSError, ValueError):
        pass
    return 0


def stop(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=7)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2)


def thread_dump(stage):
    # This file and PID namespace are private to the current launch. Even
    # on a race with guest exit, never signal a PID with another socket name.
    try:
        pid = int((stage / 'qemu-qlane.pid').read_text())
        if b'IOSWINE_SURFACE_SOCKET=ioswine-surface-qlane' in Path(f'/proc/{pid}/environ').read_bytes().split(b'\0'):
            os.kill(pid, signal.SIGQUIT)
            time.sleep(1)
    except (OSError, ValueError):
        pass


def cpu_sample(stage, out, k):
    # Per-thread CPU ticks of the guest QEMU process (stall triage: running vs sleeping).
    try:
        pid = int((stage / 'qemu-qlane.pid').read_text())
        rows = []
        for t in sorted(Path(f'/proc/{pid}/task').iterdir(), key=lambda p: int(p.name)):
            f = (t / 'stat').read_text().rsplit(')', 1)[1].split()
            rows.append(f'{t.name} {f[0]} utime={f[11]} stime={f[12]} comm={(t / "comm").read_text().strip()}')
        (out / f'cpu-{k}.txt').write_text('\n'.join(rows) + '\n')
    except (OSError, ValueError):
        pass


def capture(app, out, steps, check_sheet, result):
    rt = Path(os.environ['QEMU_APP_RUNTIME']).resolve()
    apps = Path(os.environ.get('QEMU_APP_BUNDLES', rt.parent / 'apps'))
    bundle = (apps / f'{app}.app').resolve()
    bins = rt / 'bin'
    dsc = rt.parent / '23G90__iPhone17,3/dyld_shared_cache_arm64e'
    binaries = {key: Path(os.environ.get(key, bins / name)).resolve() for key, name in (
        ('QEMU', 'qemu-aarch64-ios'), ('QLOADER', 'ioswine-loader'), ('QHOSTPRESENT', 'hostpresent'),
        ('IOSWINE_LSK', 'libsystem_kernel.dylib'), ('HELPER', 'metal-helper-host'), ('IOSWINE_TLS', 'tls_sites.bin'))}
    for path in [bundle / 'Info.plist', dsc, rt / 'root', *binaries.values()]:
        if not path.exists():
            raise ValueError(f'missing staged input: {path}')
    result['sha256'] = {}
    for key in ('QLOADER', 'IOSWINE_LSK', 'HELPER'):
        with binaries[key].open('rb') as binary:
            result['sha256'][key] = hashlib.file_digest(binary, 'sha256').hexdigest()
    rb = out / 'rb'
    rb.mkdir()
    if shutil.disk_usage(out).free < 512 * 1024 ** 2:
        raise RuntimeError('less than 512 MiB available for this capture')
    start = time.monotonic()
    # The per-job QSTAGE owns qrun's mutable home, logs and FIFO. QID is
    # constant: abstract sockets and pidof checks are private to each slot.
    scratch = Path('/tmp/opencode')
    scratch.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='qapp-', dir=scratch) as tmp:
        stage = Path(tmp)
        (stage / 'dsc').symlink_to(dsc.parent)
        # A long worktree/result path can exceed sockaddr_un.sun_path. Keep
        # this endpoint short independently of the caller's choice of OUT.
        sock = stage / 'metal.sock'
        env = dict(os.environ)
        env.update(binaries)
        env.update(QSTAGE=tmp, QID='lane', QPRESENT='1',
                   IOSWINE_SYSROOT=str(rt / 'root'), IOSWINE_CA_READBACK_DIR=str(rb),
                   IOSWINE_CA_PROFILE='1', IOSWINE_METAL_HELPER_SOCK=str(sock),
                   FEATUREFLAGS_DISABLED='SwiftUI/Solarium', IOSWINE_LIQUID_GLASS='0',
                   QENV='IOSWINE_NO_ANIM=0 IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=readback IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0')
        guest_log = stage / 'q-qlane.log'
        # Keep the live guest log in the result directory even on a timeout.
        guest_log.symlink_to(out / 'q.log')
        (stage / 'hostpresent-qlane.log').symlink_to(out / 'hostpresent.log')
        helper_env = dict(env, LP_NUM_THREADS=os.environ.get('LP_NUM_THREADS', '3'), XDG_RUNTIME_DIR=tmp,
                          IOSWINE_METAL_PROFILE='1', HOME=tmp)
        with (out / 'helper.log').open('wb') as hlog, (out / 'qrun.txt').open('wb') as qlog:
            helper = subprocess.Popen([binaries['HELPER'], sock], cwd=stage, env=helper_env, stdout=hlog, stderr=hlog)
            try:
                deadline = start + 8
                while not sock.is_socket():
                    if helper.poll() is not None or time.monotonic() > deadline:
                        raise RuntimeError('helper did not publish its socket; see helper.log')
                    time.sleep(.05)
                guest = subprocess.Popen([TOOLS / 'qrun', '255', bundle], env=env, stdout=qlog, stderr=qlog)
                try:
                    drive(stage, out, steps, start, guest, helper, result)
                finally:
                    stop(guest)
            finally:
                stop(helper)
                sock.unlink(missing_ok=True)
    if check_sheet:
        for direction in ('present', 'dismiss'):
            if evaluate(out, app, direction):
                raise RuntimeError(f'{direction} sheet motion check failed')


def drive(stage, out, steps, start, guest, helper, result):
    log = out / 'q.log'
    rb = out / 'rb'
    next_sample = 0
    def tick():
        nonlocal next_sample
        elapsed = time.monotonic() - start
        if guest.poll() is not None:
            raise RuntimeError('qrun exited; see guest rc in qrun.txt and the end of q.log')
        if helper.poll() is not None:
            raise RuntimeError(f'metal helper exited {helper.returncode}; see helper.log')
        if elapsed > 242:
            raise RuntimeError('242 s session budget exhausted')
        if elapsed >= next_sample:
            pids = [helper.pid]
            for name in ('qemu', 'hostpresent'):
                try:
                    pids.append(int((stage / f'{name}-qlane.pid').read_text()))
                except (OSError, ValueError):
                    pass
            sample = sum(pss(pid) for pid in pids)
            result['peak_sampled_pss_kib'] = max(result['peak_sampled_pss_kib'], sample)
            next_sample = elapsed + 1
            if sum(p.stat().st_size for p in rb.glob('f*.ppm')) > 384 * 1024 ** 2:
                raise RuntimeError('readback budget exceeded 384 MiB')
        time.sleep(.15)

    while not (rb / 'f000000.ppm').exists():
        tick()
        if time.monotonic() - start > 120:
            thread_dump(stage)
            raise RuntimeError('no readback in 120 s')
    result['first_readback_s'] = round(time.monotonic() - start, 2)
    # Wait until the scene is published and the guest has entered the run loop.
    settle = time.monotonic() + 2
    while time.monotonic() < settle:
        tick()
    for kind, value in steps:
        mark = {'action': value if kind != 'wait' else f'wait {value:g}', 't_s': round(time.monotonic() - start, 2),
                'log_offset': log.stat().st_size, 'frames_before': len(list(rb.glob('f*.ppm')))}
        result['actions'].append(mark)
        if kind == 'wait':
            until = time.monotonic() + value
            while time.monotonic() < until:
                tick()
        else:
            with log.open('rb') as lines:
                lines.seek(mark['log_offset'])
                fd = os.open(stage / 'hostpresent-qlane.ctl', os.O_WRONLY | os.O_NONBLOCK)
                try:
                    os.write(fd, (value + '\n').encode())
                finally:
                    os.close(fd)
                until = time.monotonic() + 20
                tail = b''
                while b'[touch] direct readback phase=3 ' not in tail:
                    if time.monotonic() > until:
                        for k in range(int(os.environ.get('QEMU_APP_DUMPS', '1'))):
                            if k:
                                time.sleep(3)
                            cpu_sample(stage, out, k)
                            thread_dump(stage)
                        raise RuntimeError(f'no guest touch-up for {value}')
                    tick()
                    tail = tail[-80:] + lines.read(1024 * 1024)
                mark['touch_up'] = True
        mark['frames_after'] = len(list(rb.glob('f*.ppm')))
    result['capture_s'] = round(time.monotonic() - start, 2)


def contact_sheet(out, marks):
    files = sorted((out / 'rb').glob('f*.ppm'))
    # Prefer the distro binary: an AppImage 'magick' may require a FUSE
    # mount which isn't permitted inside the unprivileged user namespace.
    command = ['montage'] if shutil.which('montage') else ['magick', 'montage']
    if not files or not shutil.which(command[0]):
        return
    indices = {0, len(files) - 1}
    for mark in marks:
        start = mark['frames_before']
        end = mark.get('frames_after', len(files))
        indices.update([start - 1, start, (start + end) // 2, end - 1])
    selected = [files[i] for i in sorted(indices) if 0 <= i < len(files)]
    # Limit large user-defined flows to 16 thumbnails, preserving endpoints.
    if len(selected) > 16:
        selected = [selected[i * (len(selected) - 1) // 15] for i in range(16)]
    try:
        subprocess.run([*command, *selected, '-tile', '6x', '-geometry', '160x347+2+2',
                        out / 'contact-sheet.png'], timeout=12, check=True)
    except (OSError, subprocess.SubprocessError) as e:
        print(f'contact sheet unavailable: {e}', file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--generic', action='store_true', help='crawl hit-tested UIKit roles in an arbitrary staged app')
    parser.add_argument('app')
    parser.add_argument('out', type=Path, help='new result directory')
    parser.add_argument('actions', nargs='*')
    args = parser.parse_args()
    if not args.app or args.app in ('.', '..') or Path(args.app).name != args.app:
        parser.error('expected a bundle basename')
    if not args.generic and not args.actions and args.app not in FLOWS:
        parser.error('no built-in flow: use --generic or explicit actions')
    if args.generic and args.actions:
        parser.error('use either --generic or explicit actions')
    out = args.out.resolve()
    try:
        out.mkdir(parents=True, exist_ok=False)
    except OSError as e:
        parser.error(str(e))
    result = {'app': args.app, 'actions': [], 'peak_sampled_pss_kib': 0, 'passed': False}
    steps = list(actions(parser, args.actions or FLOWS.get(args.app, [])))
    if args.generic:
        os.environ['IOSWINE_CRAWL_UI'] = '1'
        prelude = steps if args.app == 'OpenCode' else []
        steps = crawl_steps(out, result, prelude)
    start = time.monotonic()
    def interrupted(*_):
        raise RuntimeError('interrupted')
    signal.signal(signal.SIGTERM, interrupted)
    try:
        capture(args.app, out, steps, args.app == 'OpenCode' and not args.actions, result)
        result['passed'] = True
    except (OSError, ValueError, RuntimeError) as e:
        result['error'] = str(e)
    finally:
        result['wall_s'] = round(time.monotonic() - start, 2)
        result['frames'] = len(list((out / 'rb').glob('f*.ppm')))
        result['profile_frames'] = 0
        log = out / 'q.log'
        if log.exists():
            with log.open(errors='replace') as lines:
                for line in lines:
                    if '[ca-prof] t_ms=' in line:
                        result['profile_frames'] += 1
                    if 'fault' not in result and any(s in line for s in (
                            '[lsk CRASH]', '[loader] FATAL', 'Terminating app due to uncaught exception')):
                        result['passed'] = False
                        result['fault'] = line.strip()[:400]
        if result['passed'] and not result['profile_frames']:
            result.update(passed=False, error='missing CA profile')
        helper_log = out / 'helper.log'
        if helper_log.exists():
            with helper_log.open(errors='replace') as lines:
                for line in lines:
                    if line.startswith('IWM1 device: '):
                        result['renderer'] = line.partition(': ')[2].strip()
                        break
        (out / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
        print(json.dumps(result), flush=True)
        contact_sheet(out, result['actions'])
    return 0 if result['passed'] else 1


if __name__ == '__main__':
    sys.exit(main())
