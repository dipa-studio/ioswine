#!/usr/bin/env python3
"""Check visible page-sheet motion in a saved ModalProbe/qemu-layers.sh run.

The first tap must open the sheet, the second (if checked) must dismiss it.
Supports ModalProbe's orange sheet and the light OpenCode New Server screen.
0 = motion observed; 1 = visual/model regression; 2 = insufficient evidence.
"""

import argparse
from pathlib import Path
import sys

from ca_prof_report import kv


def action_frames(run, app, tap):
    # dump_readback writes once per new scene, starting at f000000. 'frame='
    # counts capture ticks (including unchanged ones), not readback files.
    count = gesture = 0
    begin = end = None
    released = readback = matched_app = False
    models = set()
    with (run / 'q.log').open(errors='replace') as log:
        for line in log:
            if '[dyld] image base=0x100000000 ' in line:
                matched_app = Path(line.partition(' path=')[2].strip()).parent.name == f'{app}.app'
            if '[ca-layers] accepted ' in line and 'output=readback' in line:
                readback = True
            if '[touch] direct readback phase=0 ' in line:
                gesture += 1
                if gesture == tap:
                    begin = count
                elif gesture == tap + 1:
                    end = count
            if gesture == tap:
                if '[touch] direct readback phase=3 ' in line:
                    released = True
                if '[ca-layers] model-fallback ' in line:
                    models.add(kv(line).get('reason', 'unknown'))
            if '[ca-prof] t_ms=' in line:
                fields = kv(line)
                if fields.get('out') == 'new':
                    count += 1
                if gesture == tap and fields.get('model', '-') != '-':
                    models.add(fields['model'])

    if not matched_app or not readback or not released or not begin:
        raise ValueError(f'need a {app} readback run with a pre-tap scene and completed tap {tap}')
    files = sorted((run / 'rb').glob('f*.ppm'))
    if len(files) != count or any(p.name != f'f{i:06d}.ppm' for i, p in enumerate(files)):
        raise ValueError(f'expected {count} consecutive PPMs starting at f000000; found {len(files)}')
    window = files[begin - 1:end]
    if len(window) < 2:
        raise ValueError(f'no new scene after tap {tap}')
    return window, sorted(models)


def landmark(path, app):
    # Read exactly the P6 format emitted by dump_readback. Sample three
    # columns so the label, rounded corners or a glyph cannot place the edge.
    with path.open('rb') as ppm:
        if ppm.readline() != b'P6\n':
            raise ValueError(f'{path}: expected P6')
        width, height = map(int, ppm.readline().split())
        if width < 4 or height < 4 or ppm.readline() != b'255\n':
            raise ValueError(f'{path}: invalid readback header')
        pixels = ppm.read()
    if len(pixels) != 3 * width * height:
        raise ValueError(f'{path}: incomplete or invalid readback')
    columns = [width // 4, width // 2, 3 * width // 4]
    for y in range(height):
        matches = 0
        for x in columns:
            offset = 3 * (y * width + x)
            r, g, b = pixels[offset:offset + 3]
            if app == 'ModalProbe':  # top edge of the orange sheet; absent = height
                matches += r > 230 and 100 <= g <= 155 and b < 25
            else:  # bottom edge of the black margin above the receding light base
                matches += max(r, g, b) > 20
        if matches >= 2:
            return (width, height), y
    return (width, height), height


def evaluate(run, app, direction):
    files, models = action_frames(run, app, 1 if direction == 'present' else 2)
    samples = [landmark(p, app) for p in files]
    sizes = {size for size, _ in samples}
    if len(sizes) != 1:
        raise ValueError('geometry changed within the transition')
    _, height = sizes.pop()
    y = [pos for _, pos in samples]
    # On a settled page sheet both landmarks are near the top (about 9%
    # here). Range checks prevent a stationary/blank screen from passing.
    closed, opened = (y[0], y[-1]) if direction == 'present' else (y[-1], y[0])
    at_rest = closed / height >= 0.98 if app == 'ModalProbe' else closed / height <= 0.01
    endpoints = at_rest and 0.035 <= opened / height <= 0.18
    mids = [p.name for p, pos in zip(files[1:-1], y[1:-1])
            if y[0] != y[-1] and 0.1 <= (pos - y[0]) / (y[-1] - y[0]) <= 0.9]
    passed = endpoints and bool(mids) and not models
    print(f'{"PASS" if passed else "FAIL"} {app} {direction}: {files[0].name}..{files[-1].name} '
          f'y_px={y} endpoints={endpoints} intermediate={mids} model={models}')
    return 0 if passed else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path, help='directory containing q.log and rb/fNNNNNN.ppm')
    parser.add_argument('app', choices=['ModalProbe', 'OpenCode'])
    parser.add_argument('direction', choices=['present', 'dismiss'])
    args = parser.parse_args()
    try:
        return evaluate(args.run, args.app, args.direction)
    except (OSError, ValueError) as e:
        print(f'INCOMPLETE: {e}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
