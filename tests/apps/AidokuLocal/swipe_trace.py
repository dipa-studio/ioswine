#!/usr/bin/env python3
"""Compare presenter and UIKit timestamps for Aidoku reader content drags in a guest.log."""

import argparse
from dataclasses import dataclass
from pathlib import Path
import re
import sys


@dataclass
class Sample:
    phase: str
    x: float  # window points, not wire coordinates or presenter pixels
    y: float
    wire_ns: int
    touch_us: int
    event_us: int


def reader_hit(trace):
    hit = re.search(rb'^\[touch\] hit window=[^\n]+', trace, re.M)
    return hit and all(view in hit[0] for view in (b'Aidoku.ReaderPageView>', b'_UIQueuingScrollView>'))


def samples(trace):
    phases = {b'down': b'0', b'move': b'1', b'up': b'3'}
    events = re.split(rb'(?=^\[touch\] hid-built )', trace, flags=re.M)[1:]
    result = []
    for event in events:
        wire = re.match(rb'\[touch\] hid-built (down|move|up) [^\n]* id=0 wire_ts=(\d+)\n', event)
        point = re.search(rb'\[touch\] direct readback phase=(\d+) loc=(-?\d+),(-?\d+)', event)
        stamps = re.search(rb'\[touch\] direct tapCount=\d+ phase=(\d+) [^\n]* touchUs=(\d+) eventUs=(\d+)', event)
        if not (wire and point and stamps and phases[wire[1]] == point[1] == stamps[1]):
            raise ValueError('missing or inconsistent per-event wire/UITouch/UIEvent trace')
        result.append(Sample(wire[1].decode(), int(point[2]) / 1000, int(point[3]) / 1000,
                             int(wire[2]), int(stamps[2]), int(stamps[3])))
    order = [s.phase for s in result]
    if len(order) < 3 or order != ['down', *(['move'] * (len(order) - 2)), 'up']:
        raise ValueError('expected one down, at least one move, and one up')
    if b'[touch] direct phase=3 setters=' not in events[-1]:
        raise ValueError('guest did not report return from the release dispatch')
    return result


def report(data):
    start, up = data[0], data[-1]
    print(f'{len(data)-2} moves: ({start.x:g}, {start.y:g}) -> ({up.x:g}, {up.y:g}) pt')
    for label, a, b in [('down -> up', start, up), ('step to final move', data[-3], data[-2]),
                        ('last move -> up', data[-2], up)]:
        print(f'  {label}: dx={b.x-a.x:.3f} pt', end='')
        for clock, seconds in [('wire', (b.wire_ns - a.wire_ns) / 1e9),
                               ('UITouch', (b.touch_us - a.touch_us) / 1e6),
                               ('UIEvent', (b.event_us - a.event_us) / 1e6)]:
            speed = f'{(b.x - a.x) / seconds:.1f}' if seconds > 0 else 'unavailable'
            print(f'; {clock} {seconds*1000:.3f}ms {speed}pt/s', end='')
        print()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    args = parser.parse_args()
    try:
        found = False
        for trace in re.split(rb'(?=^\[touch\] down x=)', args.log.read_bytes(), flags=re.M):
            if reader_hit(trace) and b'[touch] hid-built move ' in trace:
                report(samples(trace))
                found = True
        if not found:
            sys.exit('no paged reader content drag in this trace')
    except (OSError, ValueError) as exc:
        sys.exit(f'ERROR: {exc}')
