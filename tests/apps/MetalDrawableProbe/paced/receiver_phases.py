"""Summarize passive IWC1 receiver timestamps for one private run; not an FPS gate."""
import argparse
from collections import Counter
from dataclasses import dataclass
from math import ceil
from pathlib import Path
import re
from statistics import median


@dataclass(frozen=True)
class Row:
    generation: int
    frame: int
    display: int
    flags: int
    accepted: int
    handle: int
    apply: int
    returned: int
    commit: int
    complete: int
    latch: int
    ack: int


def require(value, message):
    if not value:
        raise ValueError(message)


def summary(name, values):
    if not values:
        return f'{name}: unavailable'
    values = sorted(x / 1e6 for x in values)
    return (f'{name}: n={len(values)} mean={sum(values)/len(values):.3f} '
            f'p50={median(values):.3f} p95={values[ceil(len(values)*.95)-1]:.3f} ms')


def analyze(display, helper, voted, credits=1):
    rows = []
    for line in display.splitlines():
        if line.startswith('IWPHASE '):
            _, generation, frame, target, flags, *times = line.split()
            require(len(times) == 8, 'malformed IWPHASE row')
            rows.append(Row(int(generation, 16), int(frame), int(target), int(flags, 16), *map(int, times)))
    ends = re.findall(r'^IWPHASE_END rows=(\d+) overflow=(\d+) commit_api=([01])$', display, re.M)
    require(rows and len(ends) == 1 and int(ends[0][0]) == len(rows) and ends[0][1] == '0',
            'missing/truncated/overflowed receiver sample')
    owner = re.findall(r'^private display=(\d+) stack=(\d+) guest=(\d+) tag=[0-9a-f]{4} mode=timing ', display, re.M)
    require(len(owner) == 1 and min(map(int, owner[0])) > 0, 'not one own-content timing run')
    target, _, guest = map(int, owner[0]); gen = rows[0].generation
    require(gen and all(r.generation == gen and r.display == target and r.flags & 512 for r in rows),
            'mixed generation or display')
    require([r.frame for r in rows] == sorted(set(r.frame for r in rows)), 'duplicate/reversed frame identities')
    require(all(r.accepted > 0 and not (r.flags & ~4095) for r in rows), 'malformed timestamp/flags')
    offers = re.findall(r'^IWM2 AHB negotiated: guest=(\d+) RGBA8 (\d+x\d+) stride=(\d+) buffers=([23])(?: credits=([12]))?$', helper, re.M)
    require(len(offers) == 1 and int(offers[0][0]) == guest and int(offers[0][3]) == credits+1 and
            (not offers[0][4] or int(offers[0][4]) == credits), 'missing/mismatched guest, buffers or credits')
    require(all(bool(r.flags & 1024) == (credits == 2) for r in rows if r.apply), 'wrong receiver credit mode')
    helper_acks = re.findall(r'^IWC1 complete generation=(\d+) frame=(\d+) released=\d+ latch_ns=(-?\d+)', helper, re.M)
    indexed = {r.frame: r for r in rows}
    require(any(int(frame) for _, frame, _ in helper_acks), 'missing helper COMPLETE anchor')
    for g, frame, latch in helper_acks:
        require(int(g) == gen, 'helper generation does not match receiver')
        if int(frame):
            r = indexed.get(int(frame))
            require(r and r.flags & 32 and r.latch == int(latch), 'helper frame/latch differs from receiver')

    counts = Counter()
    for r in rows:
        for flag, name in [(1, 'acquire_fd'), (2, 'commit_registered'), (4, 'layer_stats'), (8, 'release_fd'),
                           (16, 'present_fd'), (32, 'ack_sent'), (64, 'stale'), (128, 'rejected'), (256, 'vote_sent'),
                           (2048, 'overlap_previous_transaction')]:
            counts[name] += bool(r.flags & flag)
        counts['missing_complete'] += not r.complete and not (r.flags & 128)
        counts['commit_missing'] += bool(r.flags & 2) and not r.commit
        counts['missing_latch'] += r.latch <= 0
    require(counts['vote_sent'] == voted, 'actual per-layer vote does not match requested A/B arm')
    print(f'IWC1 private display={target} guest={guest} generation={gen:016x} size={offers[0][1]} '
          f'rows={len(rows)} commit_api={ends[0][2]} credits={credits}')
    print(' '.join(f'{k}={v}' for k, v in counts.items()))
    for line in display.splitlines():
        if line.startswith('private rates phase=') or line.startswith('private end acquired='):
            print(line)
    good = [r for r in rows if r.flags & 32 and r.flags & 4 and not (r.flags & (64 | 128))]
    for name, start, end in [('receive + import handle', 'accepted', 'handle'), ('validate + prepare', 'handle', 'apply'),
                             ('apply call', 'apply', 'returned'), ('apply -> OnCommit entry', 'apply', 'commit'),
                             ('OnCommit -> OnComplete entry', 'commit', 'complete'), ('apply -> SF latch', 'apply', 'latch'),
                             ('SF latch -> OnComplete entry', 'latch', 'complete'), ('OnComplete entry -> ACK send', 'complete', 'ack'),
                             ('apply -> ACK send', 'apply', 'ack')]:
        diffs = [getattr(r, end)-getattr(r, start) for r in good if getattr(r, start) > 0 and getattr(r, end) > 0]
        require(all(d >= 0 for d in diffs), f'contradictory phase ordering: {name}')
        print(summary(name, diffs))
    pairs = [(a,b) for a,b in zip(good, good[1:]) if b.frame == a.frame + 1]
    # A woken peer can submit on another core before sendmsg returns. Keep
    # signed overlap instead of shifting or clamping its timestamps.
    print(summary('ACK send return -> next FRAME accepted', [b.accepted-a.ack for a,b in pairs]))
    latches = [b.latch-a.latch for a,b in pairs]
    require(all(d >= 0 for d in latches), 'reversed adjacent latches')
    print(summary('consecutive SF latches', latches))
    print('SF latch and callback observations only; dropped-frame status and physical panel FPS unavailable.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run_directory', type=Path)
    parser.add_argument('--vote', type=int, choices=(0, 1), required=True)
    parser.add_argument('--credits', type=int, choices=(1, 2), default=1)
    args = parser.parse_args()
    try:
        analyze((args.run_directory/'display.log').read_text(), (args.run_directory/'helper.log').read_text(), args.vote, args.credits)
    except (OSError, ValueError) as e:
        parser.exit(2, f'inconclusive: {e}\n')
