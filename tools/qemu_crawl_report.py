"""Summarize QEMU smoke evidence; never infer GPU performance from readback."""

from collections import Counter
from contextlib import redirect_stdout
from io import StringIO
import json
import os
from pathlib import Path
import re

from ca_prof_report import parse_guest
from gap_report import GAP, load_allowlist
from qemu_crawl_ui import snapshots
from sheet_motion import evaluate
from symbolicate import Symbolizer, format_log_report, parse_log, symbolize_parsed

CONFIRM = 'needs zeus GPU confirmation'
GRID_W, GRID_H = 24, 48


def thumbnail(path):
    with path.open('rb') as ppm:
        if ppm.readline() != b'P6\n':
            raise ValueError('not a readback P6')
        w, h = map(int, ppm.readline().split())
        if ppm.readline() != b'255\n' or min(w, h) <= 0:
            raise ValueError('invalid P6')
        rgb = ppm.read()
    if len(rgb) != w * h * 3:
        raise ValueError('truncated readback')
    sample = []
    for y in range(GRID_H):
        row = (2 * y + 1) * h // (2 * GRID_H)
        for x in range(GRID_W):
            i = 3 * (row * w + (2 * x + 1) * w // (2 * GRID_W))
            sample.append(rgb[i:i+3])
    return tuple(sample)


def spinner_hint(trees, thumbs):
    # A visible, isAnimating UIKit indicator in the same ROI on consecutive
    # samples, with the same sampled background, for >5 s. A static logo or
    # unrelated caret without the indicator cannot satisfy this proxy.
    runs = {}
    for t, frame, bounds, targets in trees:
        image = thumbs.get(frame - 1)
        active = {}
        ox, oy, w, h = bounds
        if image and w > 0 and h > 0:
            for role, r in targets:
                x, y, rw, rh = r
                if role != 'spinner' or rw * rh > w * h * .15:
                    continue
                outside = tuple(pixel for i, pixel in enumerate(image)
                                if not (x <= ox + (i % GRID_W + .5) * w / GRID_W <= x + rw and
                                        y <= oy + (i // GRID_W + .5) * h / GRID_H <= y + rh))
                key = (bounds, r, outside)
                start, last = runs.get(key, (t, t))
                if t - last > 3500:
                    start = t  # no observation during the intervening stall
                active[key] = (start, t)
                if t - start > 5000:
                    return {'first_ms': start, 'last_ms': t, 'readback': frame - 1, 'rect10': r}
        runs = active
    return None


def visual(directory, trees, actions):
    thumbs, flat, invalid = {}, [], []
    for p in sorted((directory / 'rb').glob('f*.ppm')):
        try:
            i = int(p.stem[1:])
            image = thumbnail(p)
        except (OSError, ValueError):
            invalid.append(p.name)
            continue
        thumbs[i] = image
        dominant = Counter((r >> 4, g >> 4, b >> 4) for r, g, b in image).most_common(1)[0][1]
        if dominant >= .99 * len(image):
            flat.append(i)
    gestures = [a for a in actions if not a['action'].startswith('wait ')]
    changes = 0
    for i, a in enumerate(gestures):
        before = thumbs.get(a['frames_before'] - 1)
        end = gestures[i+1]['frames_before'] - 1 if i+1 < len(gestures) else max(thumbs, default=-1)
        after = thumbs.get(end)
        if before and after and a.get('touch_up'):
            changed = sum(max(abs(p - q) for p, q in zip(old, new)) > 20 for old, new in zip(before, after))
            changes += changed >= .02 * len(before)
    return dict(frames=len(thumbs), flat_frames=flat, invalid_frames=invalid, changes=changes,
                spinner=spinner_hint(trees, thumbs))


def gaps(text):
    allow = load_allowlist()
    keys = set()
    for m in GAP.finditer(text):
        key = ' '.join((m[1], m[2], m[3] or ''))
        if not any(p.search(key) for p in allow):
            keys.add(re.sub(r'0x[0-9a-f]{6,}', '<addr>', key.rstrip()))
    return sorted(keys)


def summarize(out, job, apps, sym):
    directory = out / job['run']
    bundle = apps / job['path']
    raw = directory / 'result.json'
    result = json.loads(raw.read_text()) if raw.is_file() else {}
    log = directory / 'q.log'
    text = log.read_text(errors='replace') if log.is_file() else ''
    trees = list(snapshots(text.splitlines()))
    actions = result.get('actions', [])
    row = {**job, **visual(directory, trees, actions), 'gaps': gaps(text),
           'taps_or_swipes': sum(bool(a.get('touch_up')) for a in actions),
           'ui_samples': len(trees), 'roles': [m['role'] for m in result.get('crawl', []) if m['action']],
           'crashes': [], 'confirmation': CONFIRM}
    pf, _, _ = parse_guest(text)
    row['model'] = dict(Counter(f['model'] for f in pf if f['model'] != '-'))
    row['declines'] = dict(Counter(f['declined'] for f in pf if f['out'] == 'declined'))
    parsed = parse_log(text, path=str(log))
    exceptions = {f'{name}: {reason}' for _, name, reason in parsed['exceptions']}
    exceptions.update(line.partition('[nsexception] ')[2] for line in text.splitlines() if '[nsexception] ' in line)
    row['exceptions'] = sorted({re.sub(r'0x[0-9a-fA-F]{5,}', '<addr>', s) for s in exceptions})
    if parsed['crashes']:
        # Two versions can have the same executable name; resolve against the
        # exact attempted bundle, plus the campaign's pinned diagnostic LSK.
        sym.local_apps[bundle.name] = [str(bundle)]
        trace = symbolize_parsed(parsed, sym, include_dumps=False)
        (directory / 'crash.txt').write_text(format_log_report(trace, include_dumps=False) + '\n')
        row['crashes'] = sorted({c['signature'] for c in trace['crashes']})
    error = job.get('error') or result.get('error') or result.get('fault')
    if job.get('rc') == 75:
        error = 'no build-server slot before the admission deadline'
    if not result.get('passed'):
        fatal = next((line.strip() for line in text.splitlines() if '[loader] FATAL' in line), '')
        if fatal:
            error = fatal[:350]
    if '[lsk CRASH]' in text:
        status = 'crash'
    elif 'Terminating app due to uncaught exception' in text:
        status = 'uncaught exception'
    elif job.get('rc') == 75 or job.get('error'):
        status = 'not run'
    elif not row['frames']:
        status = 'no readback'
    elif not result.get('passed'):
        status = 'incomplete input/run'
    elif not trees:
        status = 'missing UI dump'
    else:
        status = 'smoke completed'
    row.update(status=status, error=error)
    if bundle.stem == 'OpenCode':
        row['transition'] = {}
        for direction in ('present', 'dismiss'):
            output = StringIO()
            try:
                with redirect_stdout(output):
                    rc = evaluate(directory, 'OpenCode', direction)
            except (ValueError, OSError) as exc:
                rc = 2
                output.write(str(exc))
            row['transition'][direction] = {'status': ['observed', 'failed', 'incomplete'][rc], 'evidence': output.getvalue().strip()}
    return row


def diff(row, old):
    if not old or any(row.get(k) != old.get(k) for k in ('id', 'version', 'build')):
        return {'comparison': 'new or different app version' if old else 'no comparable run'}
    if any(r['status'] == 'not run' or r.get('rc') == 75 for r in (old, row)):
        return {'comparison': 'missing attempt', 'new_gaps': None}
    observed = bool(row['frames'] and old['frames'])
    changes = {'comparison': 'matched version', 'outcome': [old['status'], row['status']],
               'new_crashes': sorted(set(row['crashes']) - set(old['crashes'])),
               'new_exceptions': sorted(set(row['exceptions']) - set(old['exceptions'])),
               'new_gaps': sorted(set(row['gaps']) - set(old['gaps']))}
    if observed:
        for k in ('model', 'declines'):
            changes[k + '_delta'] = sum(row[k].values()) - sum(old[k].values())
        changes['flat_frames_delta'] = len(row['flat_frames']) - len(old['flat_frames'])
        changes['new_spinner_hint'] = bool(row['spinner'] and not old['spinner'])
        changes['transition'] = {d: [old.get('transition', {}).get(d, {}).get('status'), v['status']]
                                 for d, v in row.get('transition', {}).items()}
    return changes


def report(out, previous=None):
    catalog = json.loads((out / 'catalog.json').read_text())
    previous = previous or catalog['previous']
    prior = json.loads(Path(previous).read_text()) if previous else {'apps': []}
    old = {r['path']: r for r in prior['apps']}
    apps = Path(catalog['apps_root'])
    rt = Path(os.environ.get('QEMU_APP_RUNTIME', apps.parent / 'phonefree-runtime'))
    os.environ['PATH'] = str(rt / 'bin') + os.pathsep + os.environ['PATH']
    sym = Symbolizer(cache_path=str(out / 'symcache.json'), lsk_path=str(out / 'libsystem_kernel.dylib'),
                     vendor_root=str(apps.parent), jobs=2)
    jobs = json.loads((out / 'jobs.json').read_text())
    rows = [summarize(out, j, apps, sym) for j in jobs]
    sym.save()
    for r in rows:
        r['diff'] = diff(r, old.get(r['path']))
    missing = sorted(set(old) - {r['path'] for r in rows})
    data = {'schema': 1, 'campaign': out.name, 'evidence_root': str(out), 'confirmation': CONFIRM,
            'previous': str(previous) if previous else None, 'removed_versions': missing, 'apps': rows}
    (out / 'report.json').write_text(json.dumps(data, indent=2) + '\n')
    lines = [f'# App Store QEMU smoke: {out.name}', '', f'**Every finding below {CONFIRM}.**', '',
             f'{len(rows)} app versions; {sum(bool(r["frames"]) for r in rows)} reached a readback; '
             f'{sum(r["status"] == "smoke completed" for r in rows)} completed the input smoke.',
             f'Previous report: `{previous}`.' if previous else 'Baseline: no previous finished report. Observed gaps are not new regressions.',
             f'Raw evidence on the build server: `{out}`. Per-version details and diffs: `report.json`.', '',
             '| App / version | Outcome | Inputs / visible changes | Flat / frames | Model / declines | Gaps | Routes chosen |',
             '|---|---|---:|---:|---:|---:|---|']
    details = []
    for r in rows:
        name = f"{Path(r['path']).stem} {r.get('version', '?')} ({r.get('build', '?')})"
        lines.append(f"| {name} | {r['status']} | {r['taps_or_swipes']} / {r['changes']} | {len(r['flat_frames'])} / {r['frames']} "
                     f"| {sum(r['model'].values())} / {sum(r['declines'].values())} | {len(r['gaps'])} | {', '.join(r['roles']) or '—'} |")
        findings = [*r['crashes'], *r['exceptions']]
        if r['error']:
            findings.append(r['error'])
        if r['spinner']:
            findings.append('persistent active indicator on unchanged sampled background (>5 s)')
        if 'transition' in r:
            findings.append(', '.join(f"{d}: {v['status']}" for d, v in r['transition'].items()))
        change = r['diff']
        if change.get('comparison') == 'matched version':
            if change['outcome'][0] != change['outcome'][1]:
                findings.append(' → '.join(change['outcome']))
            for k in ('new_gaps', 'new_crashes', 'new_exceptions'):
                if change.get(k):
                    findings.append(k + ': ' + '; '.join(change[k]))
        if findings:
            details.append(f"- **{name}** (`{r['run']}`): " + '; '.join(findings) + f' — {CONFIRM}.')
    lines.extend(['', '## Observations and changes', '', *(details or ['No additional observations.']), '',
                  'Removed versions: ' + (', '.join(missing) or 'none') + '.', '',
                  'Inputs are guest-acknowledged taps/swipes. Visible changes compare sampled pixels before/after an input, not distinct screens. '
                  'Flat means ≥99% of sampled pixels in one quantized color. Spinner hints require a visible UIKit activity indicator and a stable background; '
                  'custom indicators and GPU-only controls can be missed. No performance or release verdict.'])
    (out / 'report.md').write_text('\n'.join(lines) + '\n')
    print(out / 'report.md', flush=True)
    return int(any(r['diff'].get('new_crashes') or r['diff'].get('new_exceptions') or
                   r['diff'].get('outcome', [])[:1] == ['smoke completed'] and r['status'] != 'smoke completed' for r in rows))
