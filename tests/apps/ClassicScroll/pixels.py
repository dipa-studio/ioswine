"""Measure Yattee row translation in a tagged private guest viewport, independently of the input log."""
import argparse
from dataclasses import dataclass
import hashlib
from pathlib import Path
import re
import subprocess
import sys

import numpy as np

# Settings > Browsing, before any preference changes. Either independent
# recorded reference can be used. No phone display or installed home is read.
REFERENCE = {
    '79fa96fef9d6ef284ba78578715df09e966b25114dfc77b221d958f0348d13cb',  # 071 pc-after/shot-2.png
    '0eb75e485e57d09bdc5b304d696c905d73abcd4a731e4ccea6caf0ccb25bb8f5',  # 071 zeus after-release/1-browsing.png
}


@dataclass
class View:
    width: int
    height: int
    session: int
    frame: int
    ink: np.ndarray
    green: np.ndarray


def read(path):
    raw = subprocess.run(['magick', '-regard-warnings', '-limit', 'width', '1440', '-limit', 'height', '3200',
                          'png:' + str(path), '-format', '%w %h %[ioswine.present]\n', '-write', 'info:-',
                          '-filter', 'box', '-resize', '180x400!', '-depth', '8', 'rgb:-'],
                         capture_output=True, check=True, timeout=10).stdout
    header, _, pixels = raw.partition(b'\n')
    tag = re.fullmatch(rb'(\d+) (\d+) ([1-9]\d{0,19}):(\d{1,20})', header)
    if not tag or len(pixels) != 180 * 400 * 3:
        raise ValueError(f'{path}: no native hostpresent viewport/session/frame')
    w, h, session, frame = map(int, tag.groups())
    if not 360 <= w <= 1440 or 20 * w != 9 * h:
        raise ValueError(f'{path}: unexpected viewport {w}x{h}')
    rgb = np.frombuffer(pixels, dtype=np.uint8).reshape(400, 180, 3).astype(np.int16)
    red, green, blue = rgb.transpose(2, 0, 1)
    return View(w, h, session, frame, rgb.max(axis=2) < 158, (green > red + 45) & (green > blue + 18))


def reference(path):
    if hashlib.sha256(path.read_bytes()).hexdigest() not in REFERENCE:
        raise ValueError('expected the recorded clean 071 PC or zeus Browsing reference')
    return read(path)


def dice(a, b):
    return 2 * np.count_nonzero(a & b) / max(1, np.count_nonzero(a) + np.count_nonzero(b))


def offset(ref, current):
    # Fixed Settings back label; exclude the centre title (large->inline) and
    # navigation background (the classic material is supposed to change).
    if dice(ref.ink[18:30, 4:47], current.ink[18:30, 4:47]) < .68:
        raise ValueError('lost the stationary Settings back label')
    # Four distinctive multiline labels. Search only actual rendered text,
    # excluding accessories, the scroll indicator and the floating bar.
    body = ref.ink[164:262, 15:134]
    score, shift = max((dice(body, current.ink[164-d:262-d, 15:134]), d) for d in range(-8, 119))
    if score < .68:
        raise ValueError(f'unrecognized Browsing list text (best overlap {score:.2f})')
    # Independently align the six switch rows, where visible under the bar.
    for y in (100, 126, 150, 181, 220, 252):
        if y - shift < 40:
            continue
        a = ref.green[y-2:y+3, 139:165].mean()
        b = current.green[y-shift-2:y-shift+3, 139:165].mean()
        if (a > .18) != (b > .18):
            raise ValueError('a Browsing switch changed or no longer follows its own row')
    return shift


def verify(ref, before, frames):
    if abs(offset(ref, before)) > 1 or dice(ref.ink[41:60, 7:91], before.ink[41:60, 7:91]) < .72:
        raise ValueError('not at the top of the clean Browsing screen')
    if len(frames) < 8:
        raise ValueError('need at least eight own-viewport motion samples')
    shifts, previous = [], before.frame
    for v in frames:
        if (v.width, v.height, v.session) != (before.width, before.height, before.session) or v.frame <= previous:
            raise ValueError('repeated frame, reconnect or viewport change')
        shifts.append(offset(ref, v))
        previous = v.frame
    # Require a substantial movement in both directions and intermediate views,
    # not just changing frame numbers, a blinking switch, or two swapped PNGs.
    peaks = [shifts[0]]
    direction = 0
    for d in shifts[1:]:
        delta = d - peaks[-1]
        if abs(delta) < 3:
            continue
        sign = 1 if delta > 0 else -1
        if direction == sign:
            peaks[-1] = d
        else:
            peaks.append(d)
        direction = sign
    swings = [b - a for a, b in zip(peaks, peaks[1:])]
    if len(set(shifts)) < 6 or not any(s > 22 for s in swings) or not any(s < -22 for s in swings):
        raise ValueError(f'no sustained, reversing list motion: offsets {shifts}')
    return shifts


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('reference', type=Path)
    p.add_argument('pictures', type=Path, help='private stage.sh pictures directory')
    a = p.parse_args()
    frames = [read(a.pictures / f'motion-{i}.png') for i in range(1, 21)]
    shifts = verify(reference(a.reference), read(a.pictures / 'before.png'), frames)
    print('PRIVATE VISUAL: Browsing labels moved in both directions; switch states and Back label retained.')
    print('Row displacement at 180x400:', *shifts)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(f'VISUAL FAIL: {exc}')
