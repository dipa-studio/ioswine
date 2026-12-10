"""Record timing metadata for an already-running test. Never start an Activity."""
import argparse
from decimal import Decimal
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import signal
import subprocess
import sys

from analyze import layer_generation

HERE = Path(__file__).resolve().parent
DEV = HERE.parents[3] / 'tools/dev.sh'
BASE = '/data/local/tmp/ioswine'
INPUTS = ('record-device.sh', 'config.txt')
OUTPUTS = ('frames.pftrace', 'guard.txt', 'perfetto.log')
INTERRUPTS = {signal.SIGTERM, signal.SIGHUP, signal.SIGINT}


def dev(*args, timeout=12, script=None):
    # adb is a child of dev.sh. Closing both on interruption unblocks the
    # device shell; the device-side duration, cancel flag and trap bound it too.
    with subprocess.Popen([DEV, *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          start_new_session=True, text=True) as process:
        try:
            result = process.communicate(script, timeout=timeout)[0]
        except BaseException:
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            process.wait()
            raise
        if process.returncode:
            raise ValueError(result.strip() or f'dev.sh {args[0]} exited {process.returncode}')
    if args[0] == 'root' and result.rstrip().splitlines()[-1:] != ['[exit 0]']:
        raise ValueError(result.strip() or 'no device command status')
    return result


def root_script(script, timeout=12):
    # stdin is the host's script, not a writable device file. Avoid dev.sh's
    # nested quotes/early expansion of $() in the root command argument.
    return dev('root', 'sh -s', script='set -eu\numask 077\n' + script + '\n', timeout=timeout)


def transfer(output, args, seconds, outputs):
    name = 'iw-timing-' + secrets.token_hex(12)
    stage = f'{BASE}/{name}'
    # Defer TERM only across mkdir + registration of the finally clause. A
    # signal in the middle must not strand a freshly created privileged stage.
    old_mask = signal.pthread_sigmask(signal.SIG_BLOCK, INTERRUPTS)
    pin = None
    try:
        receipt = root_script(f'''mkdir -m 0700 {stage}
cd -P {stage}
test "$(pwd -P)" = {stage}
test "$(stat -c %u:%a .)" = 0:700
chgrp 2000 .
chmod 0710 .
stat -c %d:%i .''').splitlines()
        if len(receipt) != 2 or not re.fullmatch(r'\d+:\d+', receipt[0]):
            raise ValueError(f'missing stage inode: {receipt}')
        # The parent may be shell-owned. Enter and verify the original root
        # directory first; never resolve a privileged file through it again.
        pin = f'''cd -P {stage}
test "$(pwd -P)" = {stage}
test "$(stat -c %d:%i:%u:%g:%a .)" = {receipt[0]}:0:2000:710
'''
        signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)
        root_script(pin + 'mkdir -m 700 work upload\nchown 2000:2000 upload')
        checked_copy = []
        for file in INPUTS:
            path = HERE / file if file == 'record-device.sh' else output / file
            data = path.read_bytes()
            if not 0 < len(data) <= 32768:
                raise ValueError('recorder input out of bounds')
            dev('push', str(path), f'{name}/upload/{file}')
            # Read untrusted paths as *shell*, at most N+1 bytes, into a new
            # root-only inode. Verify the COPY, not an inode shell can rewrite.
            checked_copy.append(f'timeout -k 1 3 su 2000 head -c {len(data)+1} upload/{file} > work/{file}')
            digest = hashlib.sha256(data).hexdigest()
            checked_copy.append(f'echo "{digest}  work/{file}" | sha256sum -c -')
        files = ' '.join(outputs)
        command = ' '.join(map(str, args))  # validated scope/PID/seconds/hex layer, or stage-smoke
        # Android mksh may close fd 9 on exec. Duplicate it to the child's
        # stdin; the shell keeps the same locked open-file description on 9.
        published = root_script(pin + 'exec 9>work/lock\nflock -x 0 <&9\ntest ! -e work/cancel\n' +
                    '\n'.join(checked_copy) + f'''
cd work
timeout -k 3 {seconds+24} sh ./record-device.sh {command}
test ! -e cancel
for f in {files}; do test -f "$f"; test ! -L "$f"; done
chgrp 2000 {files}
chmod 0440 {files}
chgrp 2000 .
chmod 0710 .
sha256sum {files}''', timeout=seconds+40)
        hashes = {file: digest for digest, file in re.findall(r'^([0-9a-f]{64})  ([a-z.-]+)$', published, re.M)}
        if set(hashes) != set(outputs):
            raise ValueError('missing trusted output digests')
        for file in outputs:
            part = output / (file + '.part')
            dev('pull', f'{stage}/work/{file}', str(part), timeout=60)
            with part.open('rb') as stream:
                if hashlib.file_digest(stream, 'sha256').hexdigest() != hashes[file]:
                    raise ValueError(f'partial or replaced device evidence: {file}')
        for file in outputs:
            (output / (file + '.part')).replace(output / file)
    finally:
        signal.pthread_sigmask(signal.SIG_BLOCK, INTERRUPTS)
        try:
            if pin:
                names = ' '.join('work/'+f for f in INPUTS+outputs)
                # Wait for this recorder, never kill an unrelated device PID.
                # Neither upload nor the public parent is a root cleanup cwd.
                root_script(pin + f'''if test -d work; then
  : > work/cancel
  exec 9>work/lock
  timeout 22 flock -x 0 <&9
  rm -f work/cancel work/lock {names}
  rmdir work
fi
if test -d upload; then
  su 2000 rm -f upload/record-device.sh upload/config.txt
  rmdir upload
fi
rmdir {stage}''', timeout=30)
        finally:
            for file in outputs:
                (output / (file + '.part')).unlink(missing_ok=True)
            signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)


class RecordingInterrupted(Exception):
    pass


def interrupted(signum, frame):
    # InterruptedError means restart a syscall to selectors/poll on some Python
    # versions. Use a distinct exception so communicate actually unwinds.
    raise RecordingInterrupted(f'recording interrupted by {signal.Signals(signum).name}')


def trace_config(package, seconds, scope='physical'):
    # traced rejects direct-to-file output in zeus's private test directory
    # under Enforcing. The CLI can drain the buffer and write the file itself.
    # A 60 s capture used ~2.5 MB. Allow headroom for 600 s; timeline.sql
    # still rejects any overwritten chunks or other loss in either mode.
    private = scope == 'private-virtual'
    buffer_kb = 65536 if private and seconds == 600 else 8192
    config = f'''buffers {{ size_kb: {buffer_kb} fill_policy: RING_BUFFER }}
data_sources {{ config {{ name: "android.surfaceflinger.frametimeline" }} }}
data_sources {{ config {{ name: "linux.ftrace" ftrace_config {{
  ftrace_events: "ftrace/print" atrace_apps: "{package}"
}} }} }}
duration_ms: {(seconds + 12) * 1000}
flush_period_ms: 5000
'''
    if private:
        return config
    return config + '''write_into_file: true
file_write_period_ms: 1000
max_file_size_bytes: 134217728
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path, help='new host directory')
    parser.add_argument('--stage-smoke', action='store_true', help='exercise only staging, digest verification and pull')
    parser.add_argument('--scope', choices=['private-virtual', 'physical'])
    parser.add_argument('--display-id', type=int, help='Android logical display ID')
    parser.add_argument('--pid', type=int, help='owner of the SurfaceFrame / marker')
    parser.add_argument('--package', default='org.ioswine.surface', help='atrace app, exact cmdline')
    parser.add_argument('--layer', help='exact FrameTimeline debug layer name, including suffix')
    parser.add_argument('--run', help='fresh producer run ID, 1–16 letters/digits/-')
    parser.add_argument('--size', choices=['1080x2400', '1440x3200'])
    parser.add_argument('--seconds', type=int, choices=[60, 600])
    a = parser.parse_args()
    if a.stage_smoke:
        a.output.mkdir(parents=True, exist_ok=False)
        (a.output/'config.txt').write_text('ioswine recorder staging control\n')
        transfer(a.output, ('stage-smoke',), 0, ('stage-ok.txt',))
        if (a.output/'stage-ok.txt').read_text() != 'ioswine recorder staging control\n':
            raise ValueError('unexpected staging control output')
        print('PASS staging only; no trace or display access')
        return
    if None in (a.scope, a.display_id, a.pid, a.layer, a.run, a.size, a.seconds):
        parser.error('recording requires --scope, --display-id, --pid, --layer, --run, --size and --seconds')
    if not re.fullmatch(r'[A-Za-z0-9-]{1,16}', a.run) or not 0 < a.pid < 2**31:
        parser.error('invalid run or owner pid')
    if not re.fullmatch(r'[A-Za-z0-9_.:]+', a.package) or not a.layer.strip() or '\n' in a.layer:
        parser.error('invalid process or layer')
    layer = 'ioswine-metal-' + layer_generation(a.layer)
    if a.display_id < 0 or (a.scope == 'physical') != (a.display_id == 0):
        parser.error('physical requires default display 0; private requires an owned non-default display')
    if a.scope == 'physical' and a.package != 'org.ioswine.surface':
        parser.error('physical window guard supports the ioswine presenter only')
    a.output.mkdir(parents=True, exist_ok=False)
    config = a.output / 'config.txt'
    config.write_text(trace_config(a.package, a.seconds, a.scope))
    transfer(a.output, (a.scope, a.pid, a.seconds, layer), a.seconds, OUTPUTS)
    lines = (a.output / 'guard.txt').read_text().splitlines()
    if lines[-1:] != ['complete']:
        raise ValueError('guard did not complete')
    tokens = dict(line.split() for line in lines[:-1] if not line.startswith('hwc '))
    start = int(Decimal(tokens['uptime']) * 10**9) + 2 * 10**9
    meta = {k: v for k, v in vars(a).items() if k not in ('output', 'stage_smoke')}
    meta.update(start_boot_ns=start, sf_pid=int(tokens['sf']))
    (a.output / 'record.json').write_text(json.dumps(meta, indent=2) + '\n')
    print(f'{a.output}: {a.scope} timing metadata collected; no pixels captured')


if __name__ == '__main__':
    for sig in INTERRUPTS:
        signal.signal(sig, interrupted)
    try:
        main()
    except (OSError, ValueError, RecordingInterrupted, subprocess.SubprocessError) as exc:
        sys.exit(f'INCONCLUSIVE: {exc}')
