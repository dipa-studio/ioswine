"""Tap stock UIKit edit-menu labels on the staged PC guest, with an empty private clipboard."""
import argparse
import os
from pathlib import Path
import re
import secrets
import shutil
import socket
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'PasteboardProbe/runtime'))
from pc import Peer, PrivateServer

ROOT = Path(__file__).resolve().parents[3]
STAGE = Path('/data/local/tmp/ioswine')  # PC qrun stage
FRAME = re.compile(rb'^\[snapshot\] frame \d+ .*\brc=0\b', re.M)
PHRASE = b'Mango river stone'


class EditPeer(Peer):
    def reply(self, op, data):
        state = self.server
        with state.lock:
            if op == 2:
                # Only a single, complete write from UIKit can populate this board.
                if data != PHRASE or state.value:
                    state.error = True
                    return 6, 0, int(bool(state.value)), b''
                state.value = data
            if op == 1 and state.value:
                state.reads_after_write += 1
            return (0 if state.value else 1), 0, int(bool(state.value)), state.value if op == 1 else b''


class EditServer(socketserver.ThreadingMixIn, PrivateServer):
    daemon_threads = True

    def verify_request(self, request, address):
        if not super().verify_request(request, address):
            return False
        pid, _, _ = struct.unpack('=iII', request.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
        request.settimeout(180)
        try:
            return self.pidfile.read_text().strip() == str(pid)
        except FileNotFoundError:
            return False


class Screen:
    def __init__(self, process, qid, out):
        self.process, self.out = process, out
        self.log = STAGE / f'q-q{qid}.log'
        self.ctl = STAGE / f'hostpresent-q{qid}.ctl'
        self.since = 0

    def wait(self, pattern, seconds=25, rendered=True):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            rc = self.process.poll()
            if rc is not None:
                raise SystemExit(75 if rc == 75 else f'qrun exited before {pattern!r} (see {self.out})')
            if self.log.exists():
                with self.log.open('rb') as f:
                    f.seek(self.since)
                    data = f.read((4 << 20) + 1)
                if len(data) > 4 << 20:
                    raise RuntimeError(f'excessive guest output while waiting for {pattern!r}')
                match = re.search(pattern + rb'\r?$', data, re.M)
                if match and (not rendered or len(FRAME.findall(data, match.end())) >= 2):
                    return match
            time.sleep(0.1)
        raise TimeoutError(f'No fresh {pattern!r} (see {self.out})')

    def send(self, command):
        fd = os.open(self.ctl, os.O_WRONLY | os.O_NONBLOCK)
        try:
            os.write(fd, (command + '\n').encode())
        finally:
            os.close(fd)

    def tap(self, x, y):
        self.since = self.log.stat().st_size
        self.send(f'tap {x} {y}')

    def shot(self, name):
        path = self.out / (name + '.png')
        self.send(f'shot {path}')
        deadline = time.monotonic() + 5
        while not path.exists():
            if time.monotonic() > deadline:
                raise TimeoutError(f'No fresh {path}')
            time.sleep(0.05)

    def target(self, selection, name, seconds=25):
        match = self.wait(b'^EditTarget: ' + selection + b' target=' + name +
                          rb' point=(0\.\d+),(0\.\d+)', seconds)
        x, y = (float(value) for value in match.groups())
        if not (0 < x < 1 and 0 < y < 1):
            raise ValueError('menu target outside the presenter')
        return round(x * 1440), round(y * 3200)

    def action(self, selection, name):
        # Select All can present the new range's menu itself. Otherwise tap
        # once at the measured caret/selection, after the multi-tap interval.
        anchor = self.target(selection, b'selection')
        try:
            point = self.target(selection, name, 2)
        except TimeoutError:
            self.tap(*anchor)
            point = self.target(selection, name)
        self.shot(name.decode().replace(' ', '-'))
        self.tap(*point)


def actions(ui, verb, peer):
    ui.wait(rb'^\[clipboard\] listener ready=1', 90, rendered=False)
    ui.wait(rb'^\[snapshot\] frame \d+ .*\brc=0\b.*', 90)
    ui.tap(1104, 768)
    caret = b'field=source start=17 length=0'
    original = b'sourceExact=1 sourceEmpty=0 destExact=0 destEmpty=1 sourceEdits=0 destEdits=0'
    baseline = int(ui.wait(b'^EditState: ' + caret + b' ' + original + rb' changeCount=(\d+)')[1])
    ui.action(caret, b'Select All')
    selected = b'field=source start=0 length=17'
    ui.wait(b'^EditState: ' + selected + b' ' + original + b' changeCount=' + str(baseline).encode())
    ui.action(selected, verb.encode())
    # Do not let a cached value, or a stale write from the other phase, pass.
    deadline = time.monotonic() + 25
    while not peer.value:
        if peer.error or ui.process.poll() is not None or time.monotonic() > deadline:
            raise RuntimeError(f'{verb}: missing exact private clipboard write ({ui.out})')
        time.sleep(0.1)
    source = b'sourceExact=1 sourceEmpty=0' if verb == 'Copy' else b'sourceExact=0 sourceEmpty=1'
    edits = b'0' if verb == 'Copy' else b'1'
    if verb == 'Cut':
        ui.wait(b'^EditState: field=source start=0 length=0 ' + source +
                rb' destExact=0 destEmpty=1 sourceEdits=1 destEdits=0 changeCount=\d+')
    ui.tap(240, 1248)
    empty = b'field=destination start=0 length=0'
    count = int(ui.wait(b'^EditState: ' + empty + b' ' + source +
                        b' destExact=0 destEmpty=1 sourceEdits=' + edits + rb' destEdits=0 changeCount=(\d+)')[1])
    if count != baseline + 1:
        raise RuntimeError(f'{verb}: expected one public changeCount increment ({baseline} -> {count})')
    ui.action(empty, b'Paste')
    ui.wait(b'^EditState: field=destination start=17 length=0 ' + source +
            b' destExact=1 destEmpty=0 sourceEdits=' + edits + b' destEdits=1 changeCount=' + str(count).encode())
    ui.shot('pasted')
    if verb == 'Cut':
        ui.tap(928, 384)
        ui.wait(rb'^EditProbe: focus field=secure .*')
        try:
            ui.wait(rb'^EditSecure: selected=1 canCopy=0 canCut=0', 2)
        except TimeoutError:
            ui.tap(928, 384)
            time.sleep(0.10)
            ui.send('tap 928 384')
            ui.wait(rb'^EditSecure: selected=1 canCopy=0 canCut=0')
    return baseline, count


def verify_callbacks(log, verb):
    if b'Secret42' in log:
        raise RuntimeError('secure fixture text leaked into guest output')
    for field, expected in ((b'source', int(verb == 'Cut')), (b'destination', 1)):
        edits = re.findall(rb'^EditProbe: edit field=' + field + rb' ', log, re.M)
        if len(edits) != expected:
            raise RuntimeError(f'{field.decode()}: expected {expected} edits; observed {len(edits)}')
    for line in log.splitlines():
        if line.startswith((b'EditProbeMenu: field=secure ', b'EditSecure: ')):
            offered = line.lower().split(b' offered=')[-1].split(b',')
            if b'canCopy=1' in line or b'canCut=1' in line or {b'copy', b'cut'}.intersection(offered):
                raise RuntimeError('secure control offered an export command')


def guest_env(sysroot, qid, nonce, sock, loader=None):
    loader_path = Path(loader) if loader is not None else ROOT / 'build/ioswine-loader'
    # Fresh qrun home and an allowlist: neither a phone clipboard setting nor
    # inherited QENV/trace settings can redirect or instrument this launch.
    return dict(PATH=os.environ['PATH'], HOME=os.environ['HOME'], QID=qid, QPRESENT='1',
                QLOADER=str(loader_path.resolve()),
                IOSWINE_SYSROOT=str(sysroot.resolve()), IOSWINE_LSK=str(ROOT / 'build/libsystem_kernel.dylib'),
                IOSWINE_TLS=str(STAGE / 'tls_sites.bin'), IOSWINE_CLIPBOARD_BRIDGE='1',
                IOSWINE_CLIPBOARD_UID=str(os.getuid()), IOSWINE_CLIPBOARD_SOCKET='@' + sock, IOSWINE_EDIT_NONCE=nonce)


def run(sysroot, verb):
    out = Path(tempfile.mkdtemp(prefix=f'edit-{verb.lower()}-', dir=ROOT / 'build'))
    qid, nonce = out.name, secrets.token_hex(16)
    sock = 'ioswine-edit-pc.' + nonce
    env = guest_env(sysroot, qid, nonce, sock)
    print(f'{verb}: {out}', flush=True)
    with EditServer('\0' + sock, EditPeer) as peer, (out / 'qrun.log').open('w') as note:
        peer.value, peer.reads_after_write, peer.ops = b'', 0, []
        peer.error, peer.connections, peer.lock = False, 0, threading.Lock()
        peer.pidfile = STAGE / f'qemu-q{qid}.pid'
        thread = threading.Thread(target=peer.serve_forever, daemon=True)
        thread.start()
        try:
            with subprocess.Popen([ROOT / 'tools/qrun', '240', ROOT / 'build/tests/apps/EditProbe.app'],
                                  env=env, stdout=note, stderr=subprocess.STDOUT) as proc:
                ui = Screen(proc, qid, out)
                try:
                    before, after = actions(ui, verb, peer)
                    if proc.poll() is not None:
                        raise RuntimeError('guest exited after the menu actions')
                except (OSError, RuntimeError, ValueError):
                    if proc.poll() is None and ui.ctl.is_fifo():
                        ui.shot('stopped')
                    raise
                finally:
                    if proc.poll() is None:
                        proc.terminate()
                    proc.wait(timeout=12)
                    if ui.log.exists():
                        shutil.copyfile(ui.log, out / 'guest.log')
        finally:
            peer.shutdown()
            thread.join()
        if peer.error or peer.value != PHRASE or peer.ops.count(2) != 1 or not peer.reads_after_write:
            raise SystemExit('Missing one exact SET and subsequent GET from the private peer')
    verify_callbacks((out / 'guest.log').read_bytes(), verb)
    print(f'PASS {verb} -> Paste: public count {before}->{after}, one SET, {peer.reads_after_write} GET(s).')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sysroot', required=True, type=Path)
    parser.add_argument('verb', nargs='?', choices=('Copy', 'Cut'))
    args = parser.parse_args()
    if not (args.sysroot / 'usr/lib/ioswine/pasted.dylib').is_file():
        parser.error('stage the clipboard runtime dylib in the private guest sysroot')
    loader = ROOT / 'build/ioswine-loader'
    if not (loader.is_file() and os.access(loader, os.X_OK)):
        parser.error('build build/ioswine-loader first (make loader)')
    if not (ROOT / 'build/libsystem_kernel.dylib').is_file():
        parser.error('build build/libsystem_kernel.dylib first (make lsk)')
    os.umask(0o077)
    for verb in (args.verb,) if args.verb else ('Copy', 'Cut'):
        run(args.sysroot, verb)
