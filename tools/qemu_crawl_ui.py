"""Read complete, bounded [crawl-ui] snapshots and choose smoke gestures."""

from ca_prof_report import kv


def rect(value):
    numbers = tuple(map(int, value.split(',')))
    if len(numbers) != 4:
        raise ValueError('bad rect')
    return numbers


def snapshots(lines):
    sample = None
    targets = []
    for line in lines:
        if '[crawl-ui]' not in line:
            continue
        fields = kv(line)
        try:
            if 'sample' in fields:
                if fields['sample'] != sample:
                    sample, targets = fields['sample'], []
                targets.append((fields['role'], rect(fields['rect10'])))
            elif 'end' in fields:
                n = int(fields['targets'])
                if n == 0 or (sample == fields['end'] and n == len(targets)):
                    yield int(fields['end']), int(fields['frames']), rect(fields['bounds10']), targets[:n]
                sample, targets = None, []
        except (KeyError, ValueError):
            sample, targets = None, []


def point(bounds, target):
    # UIKit rects and base bounds are logged in tenths of a point. hostpresent
    # scales uniformly and centers its canvas inside a 1440x3200 viewport.
    ox, oy, w, h = bounds
    if w <= 0 or h <= 0:
        return None
    x, y, tw, th = target
    scale = min(1440 / w, 3200 / h)
    px = round((1440 - w * scale) / 2 + (x + tw / 2 - ox) * scale)
    py = round((3200 - h * scale) / 2 + (y + th / 2 - oy) * scale)
    return (px, py) if 0 <= px < 1440 and 0 <= py < 3200 else None


def crawl_steps(out, result, prelude):
    yield from prelude
    yield 'wait', 3.0
    # Re-read after each gesture; never tap a row from the previous screen.
    # A missing UIKit role (common in SwiftUI/Metal) is recorded, not guessed.
    seen = set()
    cursor = 0
    trace = result['crawl'] = []
    for role in ('dismiss', 'next', 'tab', 'row', 'scroll', 'back', 'tab', 'row'):
        with (out / 'q.log').open('rb') as log:
            log.seek(cursor)
            samples = list(snapshots(log.read().decode(errors='replace').splitlines()))
        if samples:
            sample, _, bounds, targets = samples[-1]
        else:
            sample, targets = None, []
        choices = sorted({p for kind, r in targets if kind == role and (p := point(bounds, r))},
                         key=lambda p: (p[1], p[0]))
        chosen = next((p for p in choices if (role, p) not in seen), None)
        if chosen:
            seen.add((role, chosen))
            action = f'tap {chosen[0]} {chosen[1]}'
        elif role == 'back':
            action = 'swipe 15 1600 850 1600 320'
        elif role == 'scroll':
            action = 'swipe 720 2220 720 1070 320'
        else:
            trace.append({'role': role, 'sample': sample, 'action': None})
            continue
        trace.append({'role': role, 'sample': sample, 'action': action})
        yield action.split()[0], action
        cursor = (out / 'q.log').stat().st_size
        yield 'wait', 2.3
    yield 'wait', 3.0
