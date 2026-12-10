#!/usr/bin/env python3
"""Host-only FIFO controls using the captured 079 reader frames and touch trace."""

import argparse
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile
from threading import Thread

from swipe_replay import read_shot
from swipe_trace import reader_hit, samples


def control(root, work, gesture, expected, pictures, reason=''):
    run = Path(tempfile.mkdtemp(dir=work))
    guest = run / 'guest.log'
    guest.touch()
    shutil.copyfile(root / 'first/present.log', run / 'present.log')
    fifo = run / 'hostpresent.ctl'
    os.mkfifo(fifo)
    commands = []

    def presenter(fd):
        index = 0
        with os.fdopen(fd) as reader:
            for line in reader:
                action, _, arg = line.rstrip('\n').partition(' ')
                if action == 'end':
                    return
                if action == 'swipe':
                    commands.append(line.strip())
                    with guest.open('ab') as log:
                        log.write(gesture)
                elif action == 'shot':
                    # Atomic publish, including the frame's native session ID.
                    temp = run / 'publish.png'
                    shutil.copyfile(pictures[min(index, len(pictures)-1)], temp)
                    temp.replace(arg)
                    index += 1

    # Open the read end before starting the real CLI (it opens the FIFO
    # nonblocking). A temporary writer prevents EOF between commands.
    hold = os.open(fifo, os.O_RDWR)
    thread = Thread(target=presenter, args=(os.open(fifo, os.O_RDONLY),))
    thread.start()
    try:
        output = run / 'evidence'
        limit = '8' if expected == 0 else '3'
        result = subprocess.run([sys.executable, '-B', Path(__file__).with_name('swipe_replay.py'),
                                 run, output, '1', '--timeout', limit], capture_output=True, text=True, timeout=18)
    finally:
        os.write(hold, b'end\n')
        os.close(hold)
        thread.join()
    assert commands == ['swipe 320 1560 1110 1560 350'], commands
    assert result.returncode == expected, result.stdout + result.stderr
    if expected == 0:
        a, b = [read_shot(output / name) for name in ('candidate.png', 'settled.png')]
        assert a.page == b.page == 2 and a.frame < b.frame and a.row == b.row
    else:
        assert not (output / 'settled.png').exists()
        assert reason in result.stderr, result.stderr


def controls(root, work):
    raw = (root / 'first/guest.log').read_bytes()
    gesture = raw[raw.index(b'[touch] down x=80 y=390 id=0'):]
    assert reader_hit(gesture)
    data = samples(gesture)
    assert len(data) == 23 and (data[0].x, data[-1].x) == (80, 277.5)
    assert data[-1].wire_ns - data[0].wire_ns == 350080449
    assert data[-1].touch_us - data[0].touch_us == 762327
    assert all(event.touch_us == event.event_us for event in data)

    one, partial = [root / f'first/reader-{n}.png' for n in (1, 2)]
    two, three = root / 'progress/reader-2.png', root / 'restart/reader-3.png'
    assert [read_shot(p).page for p in (one, partial, two, three)] == [1, None, 2, 3]
    sliver = work / 'sliver.png'
    subprocess.run(['magick', two, '-fill', '#ffdb36', '-draw', 'rectangle 719,260 719,1339', sliver], check=True)
    assert read_shot(sliver).page is None  # centred digit but a 1 px strip of the previous page
    # These are explicitly synthetic later frames with the slider's page-2
    # pixels. The source content-swipe pass never captured a later full page.
    targets = []
    for i in (160, 161):
        path = work / f'control-{i}.png'
        subprocess.run(['magick', two, '-set', 'ioswine.present', f'1:{i}', path], check=True)
        targets.append(path)

    control(root, work, gesture, 1, [one, partial], 'did not meet the visual settling check')
    control(root, work, gesture, 1, [one, targets[0]], 'did not meet the visual settling check')
    # Repeated shots of the candidate precede a later distinct target frame.
    control(root, work, gesture, 0, [one, partial, *([targets[0]] * 6), targets[1]])
    slider = (root / 'progress/guest.log').read_bytes()
    hit = slider.index(b'responder=Aidoku.ReaderSliderView')
    slider = slider[slider.rindex(b'[touch] down x=', 0, hit):]
    slider = slider.split(b'[touch] down x=', 2)[1]  # only the slider contact
    control(root, work, b'[touch] down x=' + slider, 1, [one, two], 'did not hit the paged reader content')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path, help='079-reader-pages capture directory')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='swipe-controls-', dir=Path.cwd()) as tmp:
        controls(args.capture.resolve(), Path(tmp))
    print('PASS: recorded timing and pixels; one rightward swipe; partial, frozen, and slider controls rejected')
