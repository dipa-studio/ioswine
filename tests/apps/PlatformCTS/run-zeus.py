#!/usr/bin/env python3
"""Stage one candidate in a fresh private directory and verify its bounded guest run."""
import argparse
import hashlib
from pathlib import Path
import secrets
import subprocess
import sys
import tarfile

from verify import CHECKS, verify

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT/'tests/apps/MetalDrawableProbe/timing'))
from record import BASE, dev, root_script

PLUGIN = 'System/Library/Extensions/IOSwineMetal.bundle'
# The metal-helper's own self-test library: a metallib IWM1 is known to accept.
# (Telegram's CameraBundle default.metallib fails with Container(BadTag) at 370.)
METALLIB = ROOT/'build/metal-helper-fixture-aarch64-linux-android/colored.metallib'


def run(args):
    app = ROOT/'build/tests/apps/PlatformCTS.app'
    files = {'loader': args.payload/'ioswine-loader', 'kernel': args.payload/'libsystem_kernel.dylib',
             'helper': args.payload/'android/metal-helper', 'hostpresent': args.hostpresent, 'stage.sh': HERE/'stage.sh',
             'PlatformCTS.app/PlatformCTS': app/'PlatformCTS', 'PlatformCTS.app/Info.plist': app/'Info.plist'}
    for leaf in ('Info.plist', 'IOSwineMetal'):
        files[f'root/{PLUGIN}/{leaf}'] = args.payload/PLUGIN/leaf
    files['PlatformCTS.app/Shaders.bundle/Info.plist'] = HERE/'ShadersInfo.plist'
    files['PlatformCTS.app/Shaders.bundle/default.metallib'] = args.metallib

    name = 'platformcts-' + secrets.token_hex(6)
    out = ROOT/'build'/name
    out.mkdir(mode=0o700, parents=True)
    print(f'Evidence: {out}', flush=True)
    sums = out/'SHA256SUMS'
    sums.write_text(''.join(f'{hashlib.sha256(src.read_bytes()).hexdigest()}  {dest}\n' for dest, src in files.items()))
    archive = out/'inputs.tgz'
    try:
        with tarfile.open(archive, 'w:gz', compresslevel=1, dereference=True) as tar:
            for dest, src in files.items():
                tar.add(src, arcname=dest, recursive=False)
            tar.add(sums, arcname=sums.name)
        dev('verify-device')
        stage = f'{BASE}/{name}'
        root_script(f'su 2000 mkdir -m 700 {stage}')
        try:
            dev('push', str(archive), name+'/inputs.tgz', timeout=60)
            live = 1 if args.live_wifi else 2 if args.live else 0
            namespace = '' if live else '/system/bin/unshare -n '
            command = f'''orig=$(readlink /proc/self/ns/net)
exec timeout -k 2 55 {namespace}/data/adb/ksu/bin/busybox setuidgid 2000:2000 /system/bin/env -i PATH=/system/bin /system/bin/sh -c '
  set -eu; cd -P "$1"; test "$PWD" = "$1"; tar -xzf inputs.tgz; exec sh stage.sh "$@"
' _ {stage} "$orig" {live} {args.only or 'all'}'''
            try:
                receipt = root_script(command, timeout=65)
                (out/'run.log').write_text(receipt)
            except (ValueError, subprocess.SubprocessError) as exc:
                (out/'run.log').write_text(str(exc) + '\n')
                raise
            finally:
                for leaf in ('guest.log', 'helper.log', 'present.log'):
                    try:
                        dev('pull', f'{stage}/{leaf}', str(out/leaf), timeout=30)
                    except (ValueError, subprocess.SubprocessError) as exc:
                        print(f'{leaf}: {exc}', file=sys.stderr)
        finally:
            root_script(f'cd {BASE}; test ! -L {name}; test "$(stat -c %u:%a {name})" = 2000:700; su 2000 rm -r {name}')
    finally:
        archive.unlink(missing_ok=True)

    text = (out/'guest.log').read_text(errors='replace')
    for line in text.splitlines():
        if line.startswith('CTS_'):
            print(line)
    status, message = verify(text, args.only)
    print(receipt.strip())
    print(message)
    if status != 2 and f'guest_exit={int(status == 1)}' not in receipt.splitlines():
        print('Unexpected guest exit; see run.log', file=sys.stderr)
        return 2
    return status


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--payload', type=Path, default=ROOT/'build/classic-gpu-Vz9m6FwY/payload')
    parser.add_argument('--hostpresent', type=Path, default=ROOT/'build/081-zeus-picker-bn8soDYU/hostpresent')
    parser.add_argument('--metallib', type=Path, default=METALLIB, help='metallib staged as Shaders.bundle/default.metallib')
    parser.add_argument('--only', choices=CHECKS)
    live = parser.add_mutually_exclusive_group()
    live.add_argument('--live-wifi', action='store_true', help='use device network namespace; require a satisfied Wi-Fi path')
    live.add_argument('--live', action='store_true',
                      help='use device network namespace; require a satisfied Wi-Fi, cellular or wired path')
    try:
        return run(parser.parse_args())
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        print(f'Capture incomplete: {exc}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
