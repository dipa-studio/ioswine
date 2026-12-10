"""Lead-only: run identical numeric TCP echo clients under the same phone UID."""
import argparse
import ipaddress
import json
from pathlib import Path
import secrets
import subprocess
import sys

from analyze import summarize

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
DEV = ROOT / 'tools/dev.sh'
BASE = '/data/local/tmp/ioswine'
# RFC 6598 shared address space; individual endpoints come from tailscale status.
TAILNET = ipaddress.IPv4Network((bytes((100, 64, 0, 0)), 10))


def tailnet_endpoints(phone_ip):
    status = json.loads(subprocess.check_output(['tailscale', 'status', '--json'], text=True, timeout=10))
    peer = str(ipaddress.IPv4Address(phone_ip))
    ips = [ip for ip in status['Self']['TailscaleIPs'] if ':' not in ip and ipaddress.IPv4Address(ip) in TAILNET]
    if len(ips) != 1 or ipaddress.IPv4Address(peer) not in TAILNET or not any(
        row.get('Online') and peer in row.get('TailscaleIPs', []) for row in (status.get('Peer') or {}).values()
    ):
        raise ValueError('need this PC’s Tailscale IPv4 and the online phone’s Tailscale IPv4')
    return ips[0], peer


def root(cmd, timeout):
    text = subprocess.check_output([DEV, 'root', cmd], text=True, timeout=timeout)
    if not text.splitlines() or text.splitlines()[-1].strip() != '[exit 0]':
        raise RuntimeError(f'device command failed: {text[-1200:]}')


def run(args):
    paths = {'native': args.bin_dir/'native', 'guest': args.bin_dir/'guest', 'device.sh': HERE/'device.sh'}
    if args.lsk: paths['kernel.dylib'] = args.lsk
    if args.loader: paths['loader'] = args.loader
    for path in [*paths.values(), args.bin_dir/'host']:
        if not path.is_file(): raise ValueError(f'missing {path}; run build.sh first')
    ip, allow = tailnet_endpoints(args.phone_tail_ip) if args.phone_tail_ip else ('127.0.0.1', '127.0.0.1')
    tag = secrets.token_hex(4)
    name = 'net-latency-' + tag
    out = ROOT/'build'/name
    out.mkdir()
    remote = BASE + '/' + name
    print(f'Evidence: {out}', flush=True)
    root(f'su 2000 mkdir -m 700 {remote}', 30)
    for leaf, path in paths.items():
        subprocess.run([DEV, 'push', path, name+'/'+leaf], check=True, timeout=90)
    port = '0'
    peer = None
    try:
        if args.phone_tail_ip:
            peer = subprocess.Popen([args.bin_dir/'host', 'serve', ip, allow, tag], stdout=subprocess.PIPE, text=True)
            ready = peer.stdout.readline().strip().split()
            if len(ready) != 3 or ready[:2] != ['IWRT','port'] or not 1 <= int(ready[2]) <= 65535:
                raise RuntimeError('private echo peer did not bind')
            port = ready[2]
        root(f'cd {remote} && su 2000 sh ./device.sh {ip} {port} {tag}', 600)
        if peer and (peer.wait(timeout=5) or peer.stdout.read().strip() != 'IWRT peer ok 5'):
            raise RuntimeError('private peer did not verify all five streams')
    finally:
        if peer and peer.poll() is None:
            peer.kill(); peer.wait()
        subprocess.run([DEV, 'pull', remote+'/results', out/'results'], check=True, timeout=60)
        report = summarize(out/'results')
        (out/'summary.json').write_text(json.dumps(report, indent=2)+'\n')
        print(json.dumps({k:v for k,v in report.items() if k != 'legs'}, indent=2))
    if not report['complete']: raise RuntimeError('incomplete ABBA: inspect individual logs')
    # Only this invocation's named stage, after results have been pulled and verified.
    root(f'su 2000 rm -r {remote}', 30)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin-dir', type=Path, default=ROOT/'build/net-latency')
    parser.add_argument('--phone-tail-ip', help='opt in to a listener on this PC’s Tailscale IPv4, for this online phone peer only')
    parser.add_argument('--loader', type=Path, help='stage this local loader instead of using the installed one')
    parser.add_argument('--lsk', type=Path, help='stage this local libsystem_kernel.dylib instead of using the installed one')
    try:
        run(parser.parse_args())
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as e:
        sys.exit(f'Latency measurement incomplete: {e}')
