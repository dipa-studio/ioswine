#!/usr/bin/env python3
"""Send one rightward content swipe to an open SignalBook reader and wait for a settled page."""

import argparse
from dataclasses import dataclass
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import time

from make_book import PAGES
from swipe_trace import reader_hit, report, samples
from verify import NotMet, page_shape


@dataclass
class Shot:
    width: int
    height: int
    session: int
    frame: int
    page: int | None
    row: bytes


def read_shot(path):
    # Keep the native centre scanline: it crosses all three digits. The small
    # copy is for the existing position, scale, colour and numeral checks.
    result = subprocess.run([
        'magick', '-regard-warnings', '-limit', 'width', '4096', '-limit', 'height', '4096',
        'png:' + str(path), '-depth', '8', '-format', '%w %h %[ioswine.present]\n', '-write', 'info:-',
        '(', '+clone', '-gravity', 'center', '-crop', 'x1+0+0', '+repage', '-write', 'rgba:-', '+delete', ')',
        '-sample', '96x', 'rgba:-',
    ], capture_output=True, timeout=15)
    header, _, pixels = result.stdout.partition(b'\n')
    match = re.fullmatch(rb'(\d+) (\d+) ([1-9]\d{0,19}):(\d{1,20})', header)
    if result.returncode or not match:
        raise ValueError(f'{path}: expected a hostpresent PNG tagged with session:frame')
    width, height, session, frame = map(int, match.groups())
    row, sample = pixels[:4*width], pixels[4*width:]
    h = (96 * height + width // 2) // width
    if width < 320 or not 144 <= h <= 288 or len(sample) != h * 96 * 4:
        raise ValueError(f'{path}: expected a portrait reader shot')
    # A near-complete turn can pass coarse digit sampling with a sliver of
    # the previous page still visible. Require fixture background at both edges.
    for number, (bg, _, _) in enumerate(PAGES, 1):
        color = bytes.fromhex(bg) + b'\xff'
        if row.startswith(color) and row.endswith(color) and page_shape(sample, h, number):
            return Shot(width, height, session, frame, number, row)
    return Shot(width, height, session, frame, None, row)


def send(fd, command):
    line = os.fsencode(command + '\n')
    if b'\n' in line[:-1] or b'\r' in line or len(line) >= 512:
        raise ValueError('hostpresent command too long or contains newline')
    if os.write(fd, line) != len(line):
        raise OSError('short write to presenter FIFO')


def capture(fd, path, deadline):
    # The new directory belongs to this pass. hostpresent publishes by atomic
    # rename. Preserve the last good sample if a later request times out.
    pending = path.with_suffix('.pending.png')
    send(fd, f'shot {pending}')
    while not pending.exists():
        if time.monotonic() >= deadline:
            raise TimeoutError(f'presenter did not publish {pending}')
        time.sleep(0.05)
    pending.replace(path)
    return read_shot(path)


def swipe_command(log, shot):
    pattern = rf'client HELLO (\d+)x(\d+) stride=\d+ -> INFO (\d+)x(\d+) scale=[\d.]+ session={shot.session}$'
    match = re.search(pattern, log.read_text(), re.MULTILINE)
    if not match:
        raise ValueError('no matching HELLO for starting presenter session')
    w, h, screen_w, screen_h = map(int, match.groups())
    if (w, h) != (shot.width, shot.height):
        raise ValueError('presenter HELLO and PNG geometry differ')
    scale = min(screen_w / w, screen_h / h)
    left, top = (screen_w - w * scale) / 2, (screen_h - h * scale) / 2
    x1 = round(left + w * scale * 320 / 1440)
    x2 = round(left + w * scale * 1110 / 1440)
    y = round(top + h * scale * 1560 / 3200)
    return f'swipe {x1} {y} {x2} {y} 350'


def wait_for_release(guest, deadline):
    # Only the appended section for this action is eligible. Wait for the
    # post-send marker, not the FIFO write, wire UP, or pre-send phase readback.
    trace = b''
    while time.monotonic() < deadline:
        trace += guest.read()
        if trace.count(b'[touch] down x=') > 1:
            raise NotMet('more than one contact in the swipe interval')
        if b'[touch] direct phase=3 setters=' in trace:
            if not reader_hit(trace):
                raise NotMet('released contact did not hit the paged reader content')
            data = samples(trace)
            if any(s.y != data[0].y for s in data) or data[-1].x <= data[0].x:
                raise NotMet('dispatched contact was not a rightward horizontal drag')
            report(data)
            return
        time.sleep(0.05)
    raise NotMet('no completed direct release in guest.log; enable IOSWINE_TOUCH_TRACE=1')


def replay(fd, run, out, page, timeout):
    before = capture(fd, out / 'before.png', time.monotonic() + 5)
    if before.page != page:
        raise NotMet(f'expected full starting page {page}, observed {before.page}; no swipe sent')
    command = swipe_command(run / 'present.log', before)
    print(f'before {before.session}:{before.frame} page {page}; {command}', flush=True)
    with (run / 'guest.log').open('rb') as guest:
        guest.seek(0, os.SEEK_END)
        start = time.monotonic()
        deadline = start + timeout
        send(fd, command)
        wait_for_release(guest, deadline)
        candidate = None
        previous = before.frame
        last_path = out / 'last.png'
        extra_input = b''
        while time.monotonic() < deadline:
            request = time.monotonic()
            shot = capture(fd, last_path, deadline)
            extra_input += guest.read()
            if b'[touch] down x=' in extra_input:
                raise NotMet('another contact occurred during the settling interval')
            if shot.session != before.session or shot.frame < previous:
                raise NotMet('presenter session changed or frame ID went backwards')
            if shot.frame > previous:
                print(f'+{request - start:.2f}s frame {shot.session}:{shot.frame} page={shot.page}', flush=True)
                previous = shot.frame
                if shot.page != page + 1:
                    candidate = None
                elif candidate is None or candidate.row != shot.row:
                    shutil.copyfile(last_path, out / 'candidate.png')
                    candidate = shot
                    first_seen = time.monotonic()
                elif request - first_seen >= 1:
                    last_path.rename(out / 'settled.png')
                    print(f'PASS: content swipe {page} -> {shot.page}; same centre row on frames '
                          f'{candidate.frame} and {shot.frame}, sampled {request - first_seen:.2f}s apart')
                    return
            time.sleep(0.25)
    raise NotMet(f'page {page + 1} did not meet the visual settling check within {timeout}s; see {last_path}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path, help='live PC pass directory containing hostpresent.ctl, present.log, guest.log')
    parser.add_argument('out', type=Path, help='new directory for the before, candidate and settled/last native PNGs')
    parser.add_argument('from_page', type=int, choices=(1, 2))
    parser.add_argument('--timeout', type=int, default=30, help='seconds from swipe send (default: 30)')
    args = parser.parse_args()
    if args.timeout < 2:
        parser.error('timeout must be at least 2 seconds')
    try:
        fifo = args.run / 'hostpresent.ctl'
        if not stat.S_ISFIFO(fifo.stat().st_mode):
            raise ValueError(f'expected FIFO: {fifo}')
        out = args.out.resolve()
        out.mkdir()
        fd = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
        try:
            replay(fd, args.run, out, args.from_page, args.timeout)
        finally:
            os.close(fd)
    except NotMet as exc:
        print(f'FAIL: {exc}', file=sys.stderr)
        return 1
    except (ValueError, OSError, subprocess.TimeoutExpired) as exc:
        print(f'ERROR: {exc}', file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())
