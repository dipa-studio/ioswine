#!/usr/bin/env python3
"""Per-frame scanout latency from helper `IWC1 timing` lines (one CLOCK_MONOTONIC axis).

Each row: submit_ns (vkQueueSubmit returned), sent_ns (AHB + acquire fence sent to
the presenter), gpu_ns (acquire sync_file signal), latch_ns (SurfaceFlinger latch),
present_ns (present fence signal), prev_release_ns (release of the buffer it displaced).
gpu_blocked_on_release_ms: how long after submit the reused AHB was still on screen
(the submission waits for that release fence before any GPU work starts). For every latch gap longer than one refresh the
next frame is classified at the first missed latch opportunity O = latch(prev)+period:
  producer   frame was not even sent by O (guest capture / IPC / helper CPU)
  gpu        sent before O but its GPU work finished after O
  compositor sent and GPU-complete before O, still not latched (presenter apply / SF)
Usage: iwc1_timeline.py LOG [--json]
"""
import json
import re
import statistics
import sys
from collections import defaultdict

ROW = re.compile(r'IWC1 timing generation=(\d+) frame=(\d+) submit_ns=(-?\d+) sent_ns=(-?\d+) '
                 r'gpu_ns=(-?\d+) latch_ns=(-?\d+) present_ns=(-?\d+)(?: prev_release_ns=(-?\d+))?')
ACTIVE_GAP_MS = 250.0


def pct(values, q):
    if not values:
        return None
    v = sorted(values)
    k = (len(v) - 1) * q
    lo, hi = int(k), min(int(k) + 1, len(v) - 1)
    return v[lo] + (v[hi] - v[lo]) * (k - lo)


def summary(values):
    if not values:
        return None
    return {'n': len(values), 'p50': round(pct(values, .5), 3), 'p95': round(pct(values, .95), 3),
            'max': round(max(values), 3), 'mean': round(statistics.fmean(values), 3)}


def parse(lines):
    gens = defaultdict(list)
    for line in lines:
        m = ROW.search(line)
        if m:
            g, f, *t = (int(x) if x is not None else 0 for x in m.groups())
            gens[g].append(dict(frame=f, submit=t[0], sent=t[1], gpu=t[2], latch=t[3], present=t[4],
                                release=t[5]))
    return gens


def period_of(rows):
    deltas = [(b['latch'] - a['latch']) / 1e6 for a, b in zip(rows, rows[1:])
              if a['latch'] > 0 and b['latch'] > 0 and 4.0 < (b['latch'] - a['latch']) / 1e6 < 40.0]
    if not deltas:
        return 16.667
    small = [d for d in deltas if d < min(deltas) * 1.5]
    return statistics.median(small)


def analyse(gens):
    out = {'generations': len(gens), 'frames': 0}
    stages = defaultdict(list)
    gaps = defaultdict(int)
    slack = []
    intervals = []
    period = None
    active_frames = 0
    active_ms = 0.0
    for rows in gens.values():
        rows.sort(key=lambda r: r['frame'])
        out['frames'] += len(rows)
        p = period_of(rows)
        period = p if period is None else period
        by_frame = {r['frame']: r for r in rows}
        for r in rows:
            # Slot reuse: frame N renders into the AHB of N-3, released when N-2 displaced it.
            displacer = by_frame.get(r['frame'] - 2)
            if displacer and displacer['release'] > 0:
                stages['gpu_blocked_on_release_ms'].append(max(0, displacer['release'] - r['submit']) / 1e6)
            if r['gpu'] > 0:
                stages['submit_to_gpu_done_ms'].append((r['gpu'] - r['submit']) / 1e6)
            if r['latch'] > 0:
                stages['sent_to_latch_ms'].append((r['latch'] - r['sent']) / 1e6)
                if r['gpu'] > 0:
                    # positive: GPU finished this long before SF latched it
                    slack.append((r['latch'] - r['gpu']) / 1e6)
            if r['present'] > 0 and r['latch'] > 0:
                stages['latch_to_present_ms'].append((r['present'] - r['latch']) / 1e6)
            if r['present'] > 0:
                stages['sent_to_present_ms'].append((r['present'] - r['sent']) / 1e6)
        for a, b in zip(rows, rows[1:]):
            if a['latch'] <= 0 or b['latch'] <= 0:
                continue
            d = (b['latch'] - a['latch']) / 1e6
            if d > ACTIVE_GAP_MS:
                continue
            intervals.append(d)
            active_frames += 1
            active_ms += d
            slots = round(d / p)
            if slots <= 1:
                gaps['on_time'] += 1
                continue
            opportunity = a['latch'] + p * 1e6
            if b['sent'] > opportunity:
                gaps['producer'] += 1
            elif b['gpu'] > opportunity:
                gaps['gpu'] += 1
            else:
                gaps['compositor'] += 1
            gaps['missed_slots'] += slots - 1
    out['period_ms'] = round(period or 0, 3)
    out['latch_interval_ms'] = summary(intervals)
    out['active_fps'] = round(active_frames * 1000 / active_ms, 2) if active_ms else 0
    out['stages'] = {k: summary(v) for k, v in stages.items()}
    out['gpu_ready_before_latch_ms'] = summary(slack)
    out['late_gaps'] = dict(gaps)
    return out


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if not args:
        print(__doc__)
        return 2
    with open(args[0], errors='replace') as f:
        result = analyse(parse(f))
    if '--json' in sys.argv:
        print(json.dumps(result, indent=1))
        return 0
    print(f"frames={result['frames']} generations={result['generations']} period={result['period_ms']}ms "
          f"active_fps={result['active_fps']}")
    print(f"latch interval ms: {result['latch_interval_ms']}")
    for k, v in result['stages'].items():
        print(f"{k}: {v}")
    print(f"gpu_done->latch slack ms: {result['gpu_ready_before_latch_ms']}")
    print(f"gaps>1 refresh by cause: {result['late_gaps']}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
