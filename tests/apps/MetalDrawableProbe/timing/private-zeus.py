"""Lead-only: record the real classic toolbar on its own 60 Hz virtual display."""
import argparse
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import signal
import subprocess
import sys
import time

from analyze import AHB_OFFER, private_helper_session, private_receiver, private_window, receipt_evidence, require
from record import BASE, DEV, INTERRUPTS, RecordingInterrupted, dev, interrupted, root_script

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
BUNDLE = 'System/Library/Extensions/IOSwineMetal.bundle'
APP = 'ClassicToolbarProbe.app'


def resolve_credits(cli_credits=None, env=None):
    env = os.environ if env is None else env
    raw_credits = env.get('IOSWINE_SCANOUT_CREDITS', '')
    raw_two = env.get('SURFACE_SCANOUT_TWO_CREDITS', '')
    env_credits = None
    if raw_credits != '':
        require(raw_credits in ('1', '2'), 'expected IOSWINE_SCANOUT_CREDITS=1 or 2')
        env_credits = int(raw_credits)
    env_two = None
    if raw_two != '':
        require(raw_two in ('0', '1'), 'expected SURFACE_SCANOUT_TWO_CREDITS=0 or 1')
        env_two = 2 if raw_two == '1' else 1
    if cli_credits is not None:
        require(cli_credits in (1, 2), 'expected --credits 1 or 2')
        require(env_credits is None or env_credits == cli_credits,
                'conflicting --credits and IOSWINE_SCANOUT_CREDITS')
        require(env_two is None or env_two == cli_credits,
                'conflicting --credits and SURFACE_SCANOUT_TWO_CREDITS')
        return cli_credits
    if env_credits is None and env_two is None:
        return 1
    if env_credits == 2 or env_two == 2:
        require(env_credits == 2 and env_two == 2,
                'two-credit env opt-in requires both IOSWINE_SCANOUT_CREDITS=2 and SURFACE_SCANOUT_TWO_CREDITS=1 (or pass --credits 2)')
        return 2
    return 1


def warmup(display_log, helper_log, run, size, credits=1):
    require(credits in (1, 2), 'expected credits 1 or 2')
    receiver = private_receiver(display_log, run, size)
    if not receiver:
        return None
    gen = receiver['generation']
    if credits == 2:
        require('IWC1 two credits declined' not in helper_log,
                'helper downgraded from requested 2 credits to 1 credit')
    helper_log = private_helper_session(helper_log, gen)
    offers = AHB_OFFER.findall(helper_log)
    require(len(offers) <= 1, 'AHB renegotiation: not a single stable run')
    if not offers:
        return None
    require(offers[0][:2] == (str(receiver['guest_pid']), size) and int(offers[0][2]) >= int(size.split('x')[0]), 'wrong AHB, PID or stride')
    buffers = int(offers[0][3])
    negotiated = buffers - 1
    require(not offers[0][4] or int(offers[0][4]) == negotiated, 'conflicting buffer count and credits')
    require(negotiated == credits,
            f'requested {credits} credit(s) (buffers={credits + 1}), negotiated {negotiated} (buffers={buffers})')
    if helper_log.count('\nIWGPU/') < 2:
        return None
    receipts = receipt_evidence(helper_log, run, 'IWGPU')
    last_frame = last_seq = 0
    for (generation, frame), (seq, content) in receipts.items():
        require(generation == gen and frame > last_frame and seq == content > last_seq,
                'IWGPU receipts do not show moving content on the bound receiver generation')
        last_frame, last_seq = frame, seq
    completions = re.findall(r'^IWC1 complete generation=(\d+) frame=(\d+) released=(\d+) '
                             r'latch_ns=[1-9]\d* present_fence=(?:true|false)$', helper_log, re.M)
    if not completions:
        return None
    require(any(f == '1' and prev == '0' for _, f, prev in completions) and
            all(int(g) == int(gen, 16) and int(prev) < int(f) for g, f, prev in completions),
            'IWC1 generation did not match the live content')
    return dict(receiver, credits=negotiated, buffers=buffers, stride_px=int(offers[0][2]),
                first_content=next(iter(receipts.values()))[1])


def stop(process, seconds):
    if process is None or process.poll() is not None:
        return
    try:
        process.wait(timeout=seconds)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(process.pid, signal.SIGTERM)
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.wait()
        except ProcessLookupError:
            process.wait()


def stage(out, name, credits=1):
    require(credits in (1, 2), 'expected credits 1 or 2')
    subprocess.run(['make', 'loader', 'lsk', 'metal-plugin', 'classic-toolbar-probe'], cwd=ROOT, check=True)
    receiver_env = {**os.environ, 'SURFACE_SCANOUT_TWO_CREDITS': '1' if credits == 2 else '0'}
    subprocess.run(['bash', HERE/'build-private.sh', out, name], cwd=ROOT, env=receiver_env, check=True)
    built = ROOT/'build'
    helper = Path(os.environ.get('IOSWINE_METAL_BUILD_DIR', built))/'metal-helper-android'
    inputs = {'loader': built/'ioswine-loader', 'kernel.dylib': Path(os.environ.get('IOSWINE_PROBE_LSK', built/'libsystem_kernel.dylib')),
              'helper': helper, 'probe-device.sh': ROOT/'gpu/metal-helper/probe-device.sh',
              'display.jar': out/'display.jar', 'libscanout-test.so': out/'libscanout-test.so'}
    for file in ('Info.plist', 'IOSwineMetal'):
        inputs[f'sysroot/{BUNDLE}/{file}'] = built/'metal-plugin/IOSwineMetal.bundle'/file
    for file in ('Info.plist', 'ClassicToolbarProbe'):
        inputs[f'{APP}/{file}'] = built/'tests/apps'/APP/file
    for path in inputs.values():
        require(path.is_file(), f'missing {path}; build the Android helper with scene identity support')
    return inputs


def log_prefix(path, limit):
    # A byte-limited read can end halfway through a receipt. Delimit dev.sh's
    # status even then, and pass only complete original log lines to the parser.
    data = root_script(f'if test -f {path}; then su 2000 head -c {limit} {path}; fi\necho')
    payload, status, tail = data.rpartition('\n[exit 0]')
    require(status and not tail.strip(), 'incomplete warmup log read')
    return payload.rpartition('\n')[0] + '\n'


def collect(out, name, run, size, seconds, credits=1):
    require(credits in (1, 2), 'expected credits 1 or 2')
    d = f'{BASE}/{name}'
    package = f'iwclassic.{run}'
    scale = 3 if size == '1080x2400' else 4
    command = (f'cd {d} && su 2000 timeout -k 5 {seconds+140} env IOSWINE_SCANOUT_CREDITS={credits} '
               f'sh ./probe-device.sh classic-timing {scale} {seconds}')
    workload = recorder = None
    try:
        with (out/'device.log').open('w') as log:
            workload = subprocess.Popen([DEV, 'root', command], stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        until = time.monotonic() + 45
        meta = None
        while time.monotonic() < until and workload.poll() is None:
            # Read only tiny prefixes of our own files. Never pass their contents
            # into a privileged shell or pull unrelated layer/process names.
            display = log_prefix(f'{d}/display.log', 4096)
            helper = log_prefix(f'{d}/helper.log', 16384)
            meta = warmup(display, helper, run, size, credits)
            if meta:
                break
            time.sleep(.25)
        require(meta is not None, 'no live private receiver and moving completed IWGPU frames within warmup')
        root_script(f'''owner=$(tr '\\000' '\\n' </proc/{meta['pid']}/cmdline | head -n1)
test "$owner" = {package} || {{ echo 'private receiver cmdline differs from run name'; exit 1; }}''')
        # This is a generation selector, not evidence of any SF layer spelling.
        # Some private outputs are absent from --list. Record first and resolve
        # the exact layer only from this receiver's actual SurfaceFrame rows.
        meta.update(package=package, layer_selector='ioswine-metal-'+meta['generation'], seconds=seconds)
        (out/'binding.json').write_text(json.dumps(meta, indent=2) + '\n')
        command = [sys.executable, HERE/'record.py', out/'recording', '--scope', 'private-virtual',
                   '--pid', str(meta['pid']), '--display-id', str(meta['display_id']), '--package', package,
                   '--layer', meta['layer_selector'], '--run', run, '--size', size, '--seconds', str(seconds)]
        with (out/'recorder.log').open('w') as log:
            recorder = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        until = time.monotonic() + seconds + 110
        while recorder.poll() is None:
            require(workload.poll() is None, 'guest/helper/display stopped while recording')
            require(time.monotonic() < until, 'recorder exceeded deadline')
            time.sleep(.25)
        require(recorder.returncode == 0, 'recorder did not finish; see recorder.log')
    finally:
        if recorder is not None and recorder.poll() is None:
            recorder.terminate()  # record.py cancels, flushes/cleans its own private staging
            stop(recorder, 35)
        try:
            dev('root', f'su 2000 touch {d}/timing.stop')
        finally:
            stop(workload, 10)
            for file in ('display.log', 'guest.log', 'helper.log', 'control.log'):
                try:
                    dev('pull', f'{d}/{file}', str(out/file), timeout=50)
                except (OSError, ValueError, subprocess.SubprocessError) as exc:
                    print(f'{file}: {exc}', file=sys.stderr)
    require((out/'device.log').read_text().rstrip().endswith('[exit 0]'), 'private workload did not stop cleanly')
    display = (out/'display.log').read_text()
    final = private_window(display, json.loads((out/'recording/record.json').read_text()))
    require(all(meta[k] == v for k, v in final.items()), 'receiver binding differs from warmup')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('size', choices=['1080x2400', '1440x3200'])
    p.add_argument('seconds', type=int, choices=[60, 600])
    p.add_argument('--credits', type=int, choices=[1, 2], default=None,
                   help='IWC1 transaction credits (1 or 2; defaults to 1 or IOSWINE_SCANOUT_CREDITS=2 + SURFACE_SCANOUT_TWO_CREDITS=1)')
    p.add_argument('--trace-processor', default=os.environ.get('TRACE_PROCESSOR'))
    a = p.parse_args()
    credits = resolve_credits(a.credits)
    if a.trace_processor is None:
        # The official Perfetto launcher caches a versioned binary outside PATH.
        # This version has been tested against the private Android 16 traces.
        cached = Path.home()/'.local/share/perfetto/prebuilts/trace_processor_shell-becb22d3f2c51dc2'
        a.trace_processor = shutil.which('trace_processor_shell') or str(cached)
    require(shutil.which(a.trace_processor),
            'no executable host trace processor; pass --trace-processor /path/to/trace_processor_shell or set TRACE_PROCESSOR')
    # Check the effective configuration before building; verify the handset
    # before the first device operation.
    subprocess.run([ROOT/'tools/dev.sh', 'configured-serial'], cwd=ROOT,
                   stdout=subprocess.DEVNULL, check=True)
    run = secrets.token_hex(6)
    name = 'iwct-'+run
    out = ROOT/'build'/name
    out.mkdir(parents=True, exist_ok=False)
    print(f'Private classic {a.size} {a.seconds}s credits={credits}; evidence: {out}', flush=True)
    inputs = stage(out, name, credits)
    dev('verify-device')
    d = f'{BASE}/{name}'
    old_mask = signal.pthread_sigmask(signal.SIG_BLOCK, INTERRUPTS)
    created = entered_workload = False
    try:
        dev('root', f'test -r {BASE}/turnip-ad07xx-080.so && test -x {BASE}/067-calloc-20261205/hostpresent-071 && '
                    f'su 2000 mkdir -m 700 {d}')
        created = True
        signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)
        dev('root', f'su 2000 mkdir -p {d}/sysroot/{BUNDLE} {d}/{APP}')
        for dest, path in inputs.items():
            dev('push', str(path), f'{name}/{dest}', timeout=70)
        entered_workload = True
        collect(out, name, run, a.size, a.seconds, credits)
    finally:
        # The new stage belongs to shell. Remove it as shell only, never chase
        # a sysroot link or change the installed presenter, user or display 0.
        try:
            signal.pthread_sigmask(signal.SIG_BLOCK, INTERRUPTS)
            if created:
                if entered_workload:
                    # The device runner writes this *after* reaping its PIDs.
                    # Never remove its stop flag from under a disconnected job.
                    dev('root', f'test -f {d}/workload.stopped')
                dev('root', f'su 2000 rm -rf {d}', timeout=25)
        finally:
            signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)
    command = [sys.executable, HERE/'analyze.py', out/'recording', '--guest', out/'guest.log', '--gpu', out/'helper.log',
               '--trace-processor', a.trace_processor, '--observed-private-layer']
    analysis = subprocess.run(command, capture_output=True, text=True, timeout=260)
    (out/'analysis.log').write_text(analysis.stdout+analysis.stderr)
    print(analysis.stdout+analysis.stderr, end='')
    if analysis.stdout.strip():
        result = json.loads(analysis.stdout)
        require(result['result'] == 'PRIVATE VIRTUAL DIAGNOSTIC', 'unexpected physical/timing classification')
        require(result.get('credits') == credits and result.get('buffers') == credits + 1,
                f'analyzed credits/buffers mismatch for credits={credits}')
    return analysis.returncode  # virtual diagnostic/inconclusive = 2; preserve all evidence in either case


if __name__ == '__main__':
    for sig in INTERRUPTS:
        signal.signal(sig, interrupted)
    try:
        sys.exit(main())
    except (OSError, ValueError, KeyError, RecordingInterrupted, subprocess.SubprocessError) as exc:
        print(f'INCONCLUSIVE: {exc}', file=sys.stderr)
        sys.exit(2)
