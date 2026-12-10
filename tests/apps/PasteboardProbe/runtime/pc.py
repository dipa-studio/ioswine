"""PC-only acceptance: stock UIKit client vs. an independent synthetic IWPB peer."""
import argparse
import os
from pathlib import Path
import secrets
import socket
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[4]
OUT = ROOT / 'build/guest-pasteboard'
HDR = struct.Struct('<4sHHHHQI')
CAP = 262144


class Peer(socketserver.StreamRequestHandler):
    def reply(self, op, data):
        state = self.server
        # Never echo what the guest wrote. An unexpected write fails the case
        # without printing its contents.
        if op == 2 and data != state.expected:
            state.error = True
        return 0, state.flags, 2 if op == 2 else 1, state.incoming if op == 1 else b''

    def handle(self):
        state = self.server
        state.connections += 1
        while raw := self.rfile.read(HDR.size):
            if len(raw) != HDR.size:
                state.error = True
                return
            magic, version, op, status, flags, count, size = HDR.unpack(raw)
            if (magic, version, status, flags, count) != (b'IWPB', 1, 0, 0, 0) or op not in (1, 2, 3) or size > CAP or (op != 2 and size):
                state.error = True
                return
            state.ops.append(op)
            data = self.rfile.read(size)
            if len(data) != size:
                state.error = True
                return
            status, flags, revision, payload = self.reply(op, data)
            self.wfile.write(HDR.pack(b'IWPB', 1, op | 0x80, status, flags, revision, len(payload)) + payload)


class PrivateServer(socketserver.UnixStreamServer):
    def verify_request(self, request, address):
        cred = request.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12)
        request.settimeout(10)
        return struct.unpack('=iII', cred)[1] == os.getuid()

    def handle_error(self, request, address):
        # Idle clients may time out. Never print data or exception contents.
        if not isinstance(sys.exc_info()[1], TimeoutError):
            self.error = True


def run_case(args, phase):
    nonce = secrets.token_hex(16)
    canary = secrets.token_hex(16)
    sock = 'ioswine-pb-pc.' + nonce
    temp = OUT / 'pc'
    temp.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=temp) as home, PrivateServer('\0' + sock, Peer) as peer:
        for directory in ('tmp', 'Documents', 'Library/Preferences', 'Library/Caches', 'Library/Application Support'):
            (Path(home) / directory).mkdir(parents=True, exist_ok=True)
        peer.incoming = (('https://incoming.invalid/' if phase == 'url' else 'PC → vendég 🌱\n') + canary).encode()
        peer.expected = (('https://outgoing.invalid/' if phase == 'url' else 'Vendég → PC 🍐\n') + canary).encode()
        peer.flags = {'url': 4, 'sensitive': 16, 'background': 1}.get(phase, 0)
        peer.connections, peer.error, peer.ops = 0, False, []
        thread = threading.Thread(target=peer.serve_forever, daemon=True)
        thread.start()
        # Fresh environment and app home for each launch; forbid inherited
        # defaults/trace flags from redirecting the probe or recording bytes.
        env = dict(PATH=os.environ['PATH'], HOME=home, CFFIXED_USER_HOME=home, TMPDIR=f'{home}/tmp/',
                   IOSWINE_SYSROOT=str(args.sysroot.resolve()), IOSWINE_DSC=str(args.dsc.resolve()),
                   IOSWINE_LSK=str(ROOT / 'build/libsystem_kernel.dylib'), IOSWINE_TLS=str(args.tls.resolve()),
                   QEMU_CPU='max', QEMU=str(args.qemu), IOSWINE_RENDERS_LOCALLY='1', IOSWINE_IOKIT='1',
                   IOSWINE_CLIPBOARD_SOCKET='@' + sock, IOSWINE_TEST_CLIP_NONCE=nonce,
                   IOSWINE_TEST_CLIP_CANARY=canary,
                   IOSWINE_CLIPBOARD_UID=str(os.getuid() + (phase == 'bad-uid')),
                   IOSWINE_TEST_CLIP_MODE='denied' if phase in ('sensitive', 'background', 'bad-uid') else phase)
        if phase != 'off':
            env['IOSWINE_CLIPBOARD_BRIDGE'] = '1'
        cmd = [sys.executable, ROOT / 'tools/qhost_lock.py', args.qemu.resolve(), ROOT / 'build/ioswine-loader',
               OUT / 'ClipboardRuntimeProbe.app']
        try:
            run = subprocess.run(cmd, env=env, cwd=home, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=100)
        finally:
            peer.shutdown()
            thread.join()
        ready = b'[clipboard] listener ready=1' in run.stdout.splitlines()
        passed = run.returncode == 0 and b'ClipboardRuntimeProbe: result=0' in run.stdout.splitlines() and not peer.error
        passed &= ready == (phase != 'off')
        reads, writes, meta = (peer.ops.count(op) for op in (1, 2, 3))
        if phase in ('off', 'named'):
            passed &= peer.connections == 0
        elif phase == 'bad-uid':
            passed &= peer.connections > 0 and not peer.ops
        elif phase in ('sensitive', 'background', 'file'):
            passed &= meta > 0 and reads == writes == 0
        else:
            passed &= reads > 0 and meta > 0 and writes == 1
        # Probe output, including any external framework diagnostics, stays
        # in memory. UIKit may report a board name. The payload canary is
        # independent of that identifier and of the public socket name.
        passed &= canary.encode() not in run.stdout
        print(f'{phase}: rc={run.returncode} ready={int(ready)} peers={peer.connections} '
              f'get_meta={meta} get_text={reads} set_text={writes} pass={int(passed)}', flush=True)
        if not passed:
            raise SystemExit(75 if run.returncode == 75 else 1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sysroot', required=True, type=Path, help='guest root with this build of pasted.dylib staged')
    parser.add_argument('--qemu', type=Path, default=Path.home() / 'bin/qemu-aarch64-ios')
    parser.add_argument('--dsc', type=Path, default=Path('/data/local/tmp/ioswine/dsc/dyld_shared_cache_arm64e'))
    parser.add_argument('--tls', type=Path, default=Path('/data/local/tmp/ioswine/tls_sites.bin'))
    parser.add_argument('phases', nargs='*')
    args = parser.parse_args()
    stages = ('off', 'named', 'bad-uid', 'sensitive', 'background', 'file', 'text', 'url')
    if set(args.phases) - set(stages):
        parser.error('unknown phase')
    if (args.sysroot / 'usr/lib/ioswine/pasted.dylib').read_bytes() != (OUT / 'pasted.dylib').read_bytes():
        parser.error('staged plugin differs from the guest build')
    for phase in args.phases or stages:
        run_case(args, phase)


if __name__ == '__main__':
    main()
