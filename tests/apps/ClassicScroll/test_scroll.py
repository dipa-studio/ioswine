"""Software controls. Uses real, previously captured Yattee rows; no guest or Android device is launched."""
import argparse
import array
import hashlib
import json
import mmap
import os
from pathlib import Path
import queue
import secrets
import socket
import struct
import subprocess
import sys
import tempfile
from threading import Thread
import time
import unittest
from unittest.mock import patch

import numpy as np
from pixels import offset, read, reference, verify
from prepare import prepare
from verify import NS, workload
from physical import physical

RUN = 'b0ace12345678def'
START = 100 * NS
ROOT = Path(__file__).resolve().parents[3]


def trace(seconds, defect=None, scope='private'):
    # Software scrolling view under the real schedule, at 8 samples/s. This
    # is a workload-analyzer control, not a receipt collected on iOS/Android.
    prefix = f'IWSCROLL/{RUN}/'
    yield f'{prefix}ready/101/{scope}/{seconds}'
    yield f'{prefix}begin/101/{START}/720/1600/1440/3200/27/4/1413/3084'
    yield prefix + ('hit/UISwitch' if defect == 'switch' else 'hit/stream.yattee.app/174/Browsing/collection-cell')
    for i in range(1, (seconds+20)*8+1):
        t = i/8
        if t <= 1:
            y = 500-200*t
        else:
            phase = (t-1) % 2
            y = 300 + 110*min(phase, 2-phase)
        content = -20 + 500 - y
        if defect == 'edge' and 4 <= t <= 8:
            content = min(content, 130)
        if defect == 'repeating':
            content = (i % 2)*110
        if defect == 'hole' and 16 < t < 19:
            continue
        pan = 0 if defect == 'inactive' else 2
        yield f'{prefix}sample/{START + i*(NS//8)}/{int(y*1000)}/{int(content*1000)}/{pan}'
    end = START + (seconds+20)*NS
    yield f'{prefix}up/{end}'
    yield (f'{prefix}stop/navigation-selection-or-switch-after-release' if defect == 'selected'
           else f'{prefix}end/{end+NS//2}/no-selection/same-switch')


def packet(kind, data):
    return struct.pack('<IHHI', 0x49535753, kind, 0, len(data)) + data


def receive(sock, kind):
    for _ in range(5):  # initial READY, INFO and FOCUS may precede an ack
        h = sock.recv(12, socket.MSG_WAITALL)
        magic, op, flags, n = struct.unpack('<IHHI', h)
        assert (magic, flags) == (0x49535753, 0) and n <= 65535
        data = sock.recv(n, socket.MSG_WAITALL)
        if op == kind:
            return data
    raise AssertionError(f'no message type {kind}')


class Controls(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='scroll-host-', dir=ROOT / 'build')
        self.addCleanup(self.temp.cleanup)
        self.stage = Path(self.temp.name)

    def log(self, seconds=60, defect=None, scope='private'):
        path = self.stage / 'guest.log'
        path.write_text('\n'.join(trace(seconds, defect, scope)) + '\n')
        return path

    def test_clock_and_window(self):
        for duration in (60, 600):
            with self.subTest(seconds=duration):
                for scope in ('private', 'physical'):
                    path = self.log(duration, scope=scope)
                    meta = dict(run=RUN, seconds=duration, scope='physical', display_id=0, sf_pid=75,
                                start_boot_ns=START+5*NS, size='1080x2400')
                    (self.stage/'record.json').write_text(json.dumps(meta))
                    (self.stage/'guard.txt').write_text('sf 75\nhwc 102 16666667\nuptime 103\ncomplete\n')
                    r = workload(path, RUN, scope, duration, self.stage if scope == 'physical' else None)
                    self.assertEqual(r['samples'], (duration+20)*8)
                    if scope == 'physical':
                        meta['start_boot_ns'] = START + 25*NS
                        (self.stage/'record.json').write_text(json.dumps(meta))
                        (self.stage/'guard.txt').write_text('sf 75\nhwc 102 16666667\nuptime 123\ncomplete\n')
                        with self.assertRaisesRegex(ValueError, 'bracketed'):
                            workload(path, RUN, scope, duration, self.stage)

    def test_rejects_invalid_gestures(self):
        for d in ('edge', 'repeating', 'hole', 'inactive', 'switch', 'selected'):
            with self.subTest(defect=d), self.assertRaises(ValueError):
                workload(self.log(defect=d), RUN, 'private', 60)
        with self.assertRaisesRegex(ValueError, 'mixed run'):
            workload(self.log(), 'f'*16, 'private', 60)
        with self.assertRaisesRegex(ValueError, 'mismatch'):
            workload(self.log(60), RUN, 'private', 600)

    def test_independent_real_references(self):
        ref = reference(EVIDENCE/'071-yattee/pc-after/shot-2.png')
        self.assertEqual(offset(ref, read(EVIDENCE/'071-yattee/after-release/1-browsing.png')), 0)
        before = read(EVIDENCE/'081-yattee-switch-3LJG5NXZ/before.png')
        self.assertEqual(offset(ref, before), 0)
        with self.assertRaisesRegex(ValueError, 'switch changed'):
            offset(ref, read(EVIDENCE/'081-yattee-switch-3LJG5NXZ/cold.png'))
        with self.assertRaisesRegex(ValueError, 'unrecognized'):
            offset(ref, read(EVIDENCE/'071-yattee/after-release/2-player.png'))
        with self.assertRaisesRegex(ValueError, 'repeated frame'):
            verify(ref, before, [before]*9)

    def test_shared_physical_analyzer(self):
        # Use the shared test's real Perfetto wire encoder, SQL and parser;
        # only the input content identity is different from its toolbar case.
        import test_timing as shared
        with patch.object(shared, 'START', START+5*NS):
            (self.stage/'frames.pftrace').write_bytes(shared.synth_trace())
        meta = dict(shared.META, run=RUN, start_boot_ns=START+5*NS)
        (self.stage/'record.json').write_text(json.dumps(meta))
        (self.stage/'guard.txt').write_text('sf 75\nuptime 103\n' +
            ''.join(f'hwc {sec} 16666667\n' for sec in range(103, 167)) + 'complete\n')
        helper = self.stage/'helper.log'
        for mode in ('scroll', 'replay', 'foreign'):
            guest = self.log(scope='physical')
            with guest.open('a') as app, helper.open('w') as gpu:
                print('IWM1 device: Turnip Adreno 730 Vulkan 1.4', file=gpu)
                print('IWM2 AHB negotiated: guest=101 RGBA8 1080x2400 stride=1088 buffers=2', file=gpu)
                print(f'IWC1 complete generation={int(shared.GEN,16)} frame=18 released=0 latch_ns=1 present_fence=false', file=gpu)
                for seq in range(1, 3641):
                    phase = seq%120
                    position = min(phase, 120-phase) if mode == 'scroll' else phase%2
                    content = int.from_bytes(hashlib.blake2b(bytes([position]), digest_size=8).digest(), 'big')
                    print(f'IWSCENE/{RUN}/{seq}/{content}', file=app)
                    observed = content+1 if mode == 'foreign' and seq == 1200 else content
                    print(f'IWGPU/{RUN}/{shared.GEN}/{seq+17}/{seq}/{observed}', file=gpu)
            if mode == 'scroll':
                result = physical(self.stage, guest, helper, PROCESSOR)
                self.assertEqual(result['timing']['distinct'], 3600)
                self.assertEqual(result['timing']['result'], 'PASS physical timing')  # controlled metadata only
                self.assertEqual(result['workload']['isws_canvas'], '720x1600')
            else:
                with self.assertRaisesRegex(ValueError, 'repeated displayed|does not match'):
                    physical(self.stage, guest, helper, PROCESSOR)

    def test_real_isws_presenter(self):
        # The actual test presenter authenticates the peer, imports the memfd,
        # acknowledges PRESENT, and publishes only its own session's frame.
        # Input is a software translation of existing real screenshot pixels.
        run = secrets.token_hex(8)
        name = 'ioswine-scroll-' + run
        stage = self.stage/('scroll-'+run)
        stage.mkdir(mode=0o700)
        (stage/'owner').write_text(f'{run} private 60\n')
        (stage/'guest.log').write_text(f'IWSCROLL/{run}/ready/{os.getpid()}/private/60\n')
        fifo = stage/'hostpresent.ctl'
        log = (stage/'present.log').open('w')
        self.addCleanup(log.close)
        hp = subprocess.Popen([ROOT/'build/classic-scroll/private-host', '--dir', stage, '--socket', name],
                              stdout=log, stderr=log)
        def reap():
            hp.terminate()
            hp.wait(timeout=3)
        self.addCleanup(reap)
        deadline = time.monotonic() + 5
        while not fifo.is_fifo():
            self.assertIsNone(hp.poll())
            self.assertLess(time.monotonic(), deadline)
            time.sleep(.01)
        # Other process, *same UID*, knows the socket and connects before the
        # authorized guest. Its connection must close before any HELLO/memfd.
        code = 'import socket,sys;s=socket.socket(socket.AF_UNIX);s.settimeout(1);s.connect("\\0"+sys.argv[1]);assert not s.recv(1)'
        subprocess.run([sys.executable, '-c', code, name], check=True, timeout=3)
        src = EVIDENCE/'071-yattee/after-release/1-browsing.png'
        ref = reference(EVIDENCE/'071-yattee/pc-after/shot-2.png')
        w, h = 360, 800
        raw = subprocess.check_output(['magick', src, '-filter', 'box', '-resize', f'{w}x{h}!', '-depth', '8', 'bgra:-'])
        original = np.frombuffer(raw, dtype=np.uint8).reshape(h, w, 4)
        fd = os.memfd_create('scroll-software-viewport')
        self.addCleanup(os.close, fd)
        os.ftruncate(fd, 2*w*h*4)
        frames = []
        with mmap.mmap(fd, 2*w*h*4) as buf, socket.socket(socket.AF_UNIX) as sock, fifo.open('w', buffering=1) as ctl:
            sock.settimeout(3)
            sock.connect('\0'+name)
            hello = packet(1, struct.pack('<6I', 1, w, h, w*4, 1, 0))
            sock.sendmsg([hello], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', [fd]))])
            receive(sock, 0x81)
            def post(i, data):
                start = (i % 2)*len(raw)
                buf[start:start+len(data)] = data
                sock.sendall(packet(2, struct.pack('<QII', i, i%2, 0)))
                self.assertEqual(struct.unpack('<QqII', receive(sock, 0x82))[0], i)

            # The real bounded setup controller must NOT tap blind. The software
            # guest changes pages only after receiving the correct ISWS DOWN/UP.
            screens = [EVIDENCE/'071-yattee/presenter/home.png', EVIDENCE/'071-yattee/after-release/settings.png']
            images = [subprocess.check_output(['magick', s, '-filter', 'box', '-resize', '360x800!', '-depth', '8', 'bgra:-'])
                      for s in screens]
            post(1, images[0])
            errors = queue.SimpleQueue()
            def respond():
                try:
                    for i, (x, y, after) in enumerate([(41, 31, images[1]), (307, 143, raw)], 2):
                        for phase in (0, 2):
                            action, ident, count, px, py, _ = struct.unpack('<IIIffq', receive(sock, 0x83))
                            self.assertEqual((action, ident, count, px, py), (phase, 0, 1, x, y))
                        post(i, after)
                except Exception as exc:
                    errors.put(exc)
            responder = Thread(target=respond)
            responder.start()
            try:
                prepare(stage, run, os.getpid(), EVIDENCE)
            finally:
                responder.join(timeout=5)
            self.assertFalse(responder.is_alive())
            if not errors.empty():
                raise errors.get()
            steps = [0, 44, 58, 76, 95, 83, 69, 51, 46, 63, 82, 97, 75]
            for i, shift in enumerate(steps, 4):
                image = original.copy()
                if shift:
                    shift_px = shift*2
                    image[68:h-shift_px] = original[68+shift_px:]
                post(i, image.tobytes())
                target = stage/f'{i}.png'
                ctl.write(f'shot {target}\n')
                deadline = time.monotonic()+3
                while not target.exists():
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.01)
                frames.append(read(target))
        self.assertEqual(verify(ref, frames[0], frames[1:]), steps[1:])
        for mode in ('frozen', 'two pictures'):
            from dataclasses import replace
            stale = [replace(frames[1 if mode == 'frozen' else 1+i%2], frame=30+i) for i in range(10)]
            with self.subTest(mode=mode), self.assertRaisesRegex(ValueError, 'no sustained'):
                verify(ref, frames[0], stale)
        self.assertIn(f'accepted single guest pid={os.getpid()}\n', (stage/'present.log').read_text())


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('evidence', type=Path, help='ioswine/build containing the preserved 071/081 private captures')
    p.add_argument('--trace-processor', default='trace_processor_shell')
    args = p.parse_args()
    EVIDENCE = args.evidence.resolve()
    PROCESSOR = args.trace_processor
    unittest.main(argv=[sys.argv[0]], verbosity=2)
