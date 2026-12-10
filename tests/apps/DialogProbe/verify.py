#!/usr/bin/env python3
"""Verify a portrait DialogProbe snapshot run without starting the guest."""

import argparse
from pathlib import Path
import re
import struct
import subprocess
import sys


# Coordinates on a 180x400 nearest-neighbor sample of the 720x1600 capture.
# Each box encloses a label and some of its background, clear of separators.
BUTTON_LABELS = ((42, 93, 138, 107), (42, 293, 138, 307))
MODAL_LABELS = {
    'alert': ((62, 172, 118, 184), (75, 200, 105, 211), (74, 221, 106, 232)),
    'sheet': ((67, 319, 113, 329), (73, 344, 107, 357), (72, 374, 108, 390)),
}
BLUE, BLACK = (0, 0, 255), (0, 0, 0)
ACTION_COLOR = {'Apply': (0, 255, 0), 'Cancel': (255, 255, 0)}


def read_shot(path):
    if not path.is_file() or path.stat().st_size > 8 * 1024 * 1024:
        raise ValueError(f'{path.name}: missing or exceeds 8 MiB')
    # Read the PNG metadata and visible pixels from the same decoder invocation.
    cmd = ['magick', '-regard-warnings', '-limit', 'width', '720', '-limit', 'height', '1600',
           f'png:{path.resolve()}', '-format', '%w %h %[ioswine.present]\\n', '-write', 'info:-',
           '-sample', '180x400!', '-background', 'white', '-alpha', 'remove', '-alpha', 'off',
           '-depth', '8', 'rgb:-']
    result = subprocess.run(cmd, capture_output=True, timeout=10)
    if result.returncode:
        raise ValueError(f'{path.name}: {result.stderr.decode(errors="replace").strip()}')
    header, _, raw = result.stdout.partition(b'\n')
    match = re.fullmatch(rb'720 1600 ([1-9][0-9]{0,19}):([0-9]{1,20})', header)
    if not match or len(raw) != 180 * 400 * 3:
        raise ValueError(f'{path.name}: expected 720x1600 PNG with ioswine.present=session:frame')
    return int(match[1]), int(match[2]), list(struct.iter_unpack('BBB', raw))


def patch(pixels, box):
    left, top, right, bottom = box
    for y in range(top, bottom):
        yield from pixels[y * 180 + left:y * 180 + right]


def contrast(a, b):
    return max(abs(a[0] - b[0]), abs(a[1] - b[1]), abs(a[2] - b[2]))


def check_label(pixels, box, name, visible, threshold=45):
    region = list(patch(pixels, box))
    ink = {i for i, pixel in enumerate(region) if contrast(pixel, region[0]) > threshold}
    coverage = len(ink) / len(region)
    if visible and not 0.045 <= coverage <= 0.55:
        raise ValueError(f'{name}: expected visible lettering, got {coverage:.1%} contrast')
    if not visible and coverage > 0.01:
        raise ValueError(f'{name}: unexpected modal content ({coverage:.1%} contrast)')
    return ink


def check_color(pixels, box, color, minimum, name):
    region = list(patch(pixels, box))
    coverage = sum(contrast(pixel, color) <= 16 for pixel in region) / len(region)
    if coverage < minimum:
        raise ValueError(f'{name}: expected RGB {color}, only {coverage:.1%} matches')


def check_page(pixels, top, bottom, modal, button_labels):
    for name, box, color in [('top button', (4, 4, 176, 168), top),
                             ('bottom button', (4, 232, 176, 318), bottom)]:
        if modal:
            color = tuple(channel * 4 // 5 for channel in color)  # 20% modal dimming
        check_color(pixels, box, color, 0.97, name)
    for name, box, color in zip(('alert button', 'sheet button'), BUTTON_LABELS, (top, bottom)):
        # An untouched button must keep its lettering, including behind dimming.
        ink = check_label(pixels, box, name, True, 36 if modal else 45)
        previous = button_labels.setdefault((name, color), ink)
        if len(ink ^ previous) > 0.15 * len(previous):
            raise ValueError(f'{name}: lettering changed without a change of button state')
    for kind, boxes in MODAL_LABELS.items():
        for label, box in zip(('title', 'Apply', 'Cancel'), boxes):
            check_label(pixels, box, f'{kind} {label}', modal == kind)
    # The light Cancel row distinguishes a bottom sheet from a stray text overlay.
    footer = (255, 255, 255) if modal == 'sheet' else bottom
    check_color(pixels, (9, 376, 65, 389), footer, 0.98, 'sheet Cancel row')


def check_log(path, frames, events):
    if not path.is_file() or path.stat().st_size > 16 * 1024 * 1024:
        raise ValueError('q.log: missing or exceeds 16 MiB')
    # In a single successful snapshot stream, PRESENT IDs start at 0 and
    # snapshot log numbers at 1. Check each image against the callback timeline.
    shot_at = {frame + 1: index for index, frame in enumerate(frames)}
    snapshot = re.compile(rb'^\[snapshot\] frame (\d+) 720x1600 windows=\d+ rc=0 src=(?:pump|ca)$')
    seen = 0
    last_frame = 0
    for line in path.read_bytes().splitlines():
        if b'DialogProbe:' in line:
            event = line.partition(b'DialogProbe:')[2].strip().decode(errors='replace')
            if seen == len(events) or event != events[seen]:
                expected = events[seen] if seen < len(events) else 'no further callback'
                raise ValueError(f'q.log: expected {expected!r}, got {event!r}')
            seen += 1
        if last_frame >= frames[-1] + 1:
            continue
        if line.startswith(b'[carender] frame '):
            raise ValueError('q.log: expected a snapshot-only run')
        if line.startswith(b'[snapshot] frame '):
            match = snapshot.fullmatch(line)
            if not match or int(match[1]) != last_frame + 1:
                raise ValueError(f'q.log: incomplete or changed snapshot stream at {line[:120]!r}')
            last_frame += 1
            if last_frame in shot_at and seen != shot_at[last_frame]:
                raise ValueError(f'q.log: callbacks out of phase with shot-{shot_at[last_frame] + 1}.png')
    if seen != len(events) or last_frame != frames[-1] + 1:
        raise ValueError(f'q.log: incomplete run ({seen}/{len(events)} events, last snapshot {last_frame})')


def verify(args):
    top = ACTION_COLOR[args.alert]
    pages = [(BLUE, BLACK, None), (BLUE, BLACK, 'alert'), (top, BLACK, None), (top, BLACK, 'sheet')]
    events = ['alert presented', f'alert -> {args.alert}', 'sheet presented']
    if args.sheet:
        bottom = ACTION_COLOR[args.sheet]
        pages.append((top, bottom, None))
        events.append(f'sheet -> {args.sheet}')
        if args.reopen_sheet:
            pages.append((top, bottom, 'sheet'))
            events.append('sheet presented')

    names = [f'shot-{n + 1}.png' for n in range(len(pages))]
    if {p.name for p in args.run.glob('shot-*.png')} != set(names):
        raise ValueError(f'expected exactly shot-1.png through {names[-1]} for these actions')
    session = None
    frames = []
    button_labels = {}
    for name, page in zip(names, pages):
        current, frame, pixels = read_shot(args.run / name)
        if frames and (current != session or frame <= frames[-1]):
            raise ValueError(f'{name}: {current}:{frame} is not a new frame after {session}:{frames[-1]}')
        try:
            check_page(pixels, *page, button_labels)
        except ValueError as exc:
            raise ValueError(f'{name}: {exc}') from exc
        session = current
        frames.append(frame)
    check_log(args.run / 'q.log', frames, events)
    print('PASS: ' + '; '.join(events))
    print('PNG session:frame: ' + ', '.join(f'{session}:{frame}' for frame in frames))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path, help='finished tools/qtap output directory')
    parser.add_argument('--alert', choices=ACTION_COLOR, default='Apply', help='expected alert action (default: Apply)')
    parser.add_argument('--sheet', choices=ACTION_COLOR, help='expect a sheet action and a fifth (dismissed) shot')
    parser.add_argument('--reopen-sheet', action='store_true', help='expect a sixth shot with the same sheet reopened')
    args = parser.parse_args()
    if args.reopen_sheet and not args.sheet:
        parser.error('--reopen-sheet requires --sheet')
    try:
        verify(args)
    except (ValueError, OSError, subprocess.TimeoutExpired) as exc:
        sys.exit(f'FAIL: {exc}')
