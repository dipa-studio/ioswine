"""Check a single Yattee gesture and the actual collection-view motion over the recorder's fixed window."""
import argparse
from dataclasses import dataclass
import json
from pathlib import Path
import re
import sys

TIMING = Path(__file__).resolve().parents[1] / 'MetalDrawableProbe/timing'
sys.path.insert(0, str(TIMING))
from analyze import NS, recorder_guards, require


@dataclass
class Sample:
    ts: int
    finger: float
    offset: float
    pan: int


def workload(path, run, scope, seconds, recording=None):
    require(re.fullmatch('[0-9a-f]{16}', run) and scope in ('physical', 'private') and seconds in (60, 600),
            'invalid workload identity')
    prefix = f'IWSCROLL/{run}/'
    events, samples = [], []
    with path.open(errors='replace') as source:
        for line in source:
            if scope == 'physical':
                require(not re.search(r'\[(snapshot|carender)\] frame |ClassicToolbarProbe:|^IWCLASSIC/[^/]+/toolbar/', line),
                        'CPU fallback or toolbar fixture in the real-app log')
            if not line.startswith('IWSCROLL/'):
                continue
            require(line.startswith(prefix), 'mixed runs in the guest log')
            kind, *fields = line.rstrip().removeprefix(prefix).split('/')
            require(kind != 'stop', 'workload stopped: ' + '/'.join(fields))
            if kind == 'sample':
                require(events and events[-1][0] == 'hit' and len(fields) == 4 and len(samples) < (seconds+25)*10,
                        'unexpected sample')
                ts, y, offset, pan = map(int, fields)
                samples.append(Sample(ts, y/1000, offset/1000, pan))
            else:
                require(len(events) < 5, 'duplicate workload events')
                events.append((kind, fields))
    require([k for k, _ in events] == ['ready', 'begin', 'hit', 'up', 'end'], 'incomplete or repeated gesture')
    ready, begin, hit, up, end = (e[1] for e in events)
    require(len(ready) == 3 and len(begin) == 10 and len(up) == 1 and len(end) == 3, 'invalid receipt')
    pid, start, width, height, win_w, win_h, x0, y0, x1, y1 = map(int, begin)
    require(pid > 1 and ready == [str(pid), scope, str(seconds)] and start > 0, 'scope/PID/duration mismatch')
    require(width >= 360 and width <= 1440 and width*20 == height*9, 'wrong ISWS guest viewport')
    require(0 <= x0 < x1 <= win_w and 0 <= y0 < y1 <= win_h, 'invalid destination inside presenter window')
    require(hit == ['stream.yattee.app', '174', 'Browsing', 'collection-cell'] and end[1:] == ['no-selection', 'same-switch'],
            'missing Yattee cell hit or post-release navigation/selection/switch check')
    release, finish = int(up[0]), int(end[0])
    require(0 <= release - start - (seconds+20)*NS <= NS//2 and NS//2 <= finish-release < 2*NS,
            'short or unbounded run/release')
    require(samples and 0 < samples[0].ts - start <= NS//2 and 0 <= release - samples[-1].ts <= NS//2,
            'missing starting or final motion samples')
    for a, b in zip(samples, samples[1:]):
        require(0 < b.ts-a.ts <= 360_000_000, 'stalled or nonmonotonic sampler')

    # Logs are actual UITouch coordinates and UICollectionView.contentOffset,
    # not FPS. Skip only the initial acquisition drag. The physical timing
    # window must lie entirely inside the continuous reversing portion.
    legs = {}
    for s in samples:
        elapsed = s.ts - start - NS
        if elapsed < 0:
            continue
        leg, rem = divmod(elapsed, NS)
        fraction = rem/NS if leg % 2 == 0 else 1-rem/NS
        require(abs(s.finger - (300 + 110*fraction)) < 10, 'wrong finger path or late input')
        require(s.pan in (1, 2), 'list pan was not active')
        legs.setdefault(leg, []).append(s)
    for i in range(seconds + 19):
        row = legs.get(i, [])
        require(len(row) >= 5 and row[-1].ts-row[0].ts >= 650_000_000, f'missing stroke {i}')
        sign = 1 if i % 2 == 0 else -1
        require(sign*(row[-1].finger-row[0].finger) >= 65 and sign*(row[0].offset-row[-1].offset) >= 55,
                f'stuck at an edge or wrong content direction on stroke {i}')
        for a, b in zip(row, row[1:]):
            dy = sign*(b.finger-a.finger)
            motion = sign*(a.offset-b.offset)
            if dy >= 6:
                require(.4*dy <= motion <= 1.65*dy+2, f'held or jumping content on stroke {i}')

    if recording:
        meta = json.loads((recording / 'record.json').read_text())
        require(scope == 'physical' and meta['scope'] == 'physical' and meta['display_id'] == 0 and
                (meta['run'], meta['seconds']) == (run, seconds) and meta['size'] in ('1080x2400', '1440x3200'),
                'recording does not match the physical run/duration/target')
        hwc = recorder_guards((recording / 'guard.txt').read_text().splitlines(), meta)
        t0 = meta['start_boot_ns']
        require(hwc and start+NS < t0 and t0 + seconds*NS < release and samples[-1].ts >= t0+seconds*NS,
                'measured window is not bracketed by observed Yattee motion')
    return dict(run=run, guest_pid=pid, scope=scope, isws_canvas=f'{width}x{height}', seconds=seconds,
                presenter_window=f'{win_w}x{win_h}', viewport_px=[x0, y0, x1, y1],
                strokes=seconds+19, samples=len(samples), motion_start_boot_ns=start+NS, up_boot_ns=release)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('guest', type=Path)
    p.add_argument('--run', required=True)
    p.add_argument('--scope', choices=['private', 'physical'], required=True)
    p.add_argument('--seconds', type=int, choices=[60, 600], required=True)
    p.add_argument('--recording', type=Path, help='physical record.py output (mandatory for physical workload verification)')
    a = p.parse_args()
    if a.scope == 'physical' and not a.recording:
        p.error('physical needs the fixed FrameTimeline recording window')
    report = workload(a.guest, a.run, a.scope, a.seconds, a.recording)
    print(json.dumps(report, indent=2))
    print('WORKLOAD ONLY: Yattee list motion verified. Use the frame timing analyzer for displayed fps.')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, TypeError) as exc:
        sys.exit(f'WORKLOAD FAIL: {exc}')
