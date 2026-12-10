#!/usr/bin/env python3
"""Aggregate `[gap]` telemetry lines across launcher run logs.

usage: tools/gap_report.py [--all] [--top N] [--app APP] LOG_OR_DIR...

For every (kind, name, detail) key prints: number of runs that hit it, number
of distinct apps, the largest per-run hit count (from `count=` lines, 1 when a
run printed only the first line) and the apps. Keys matching the harmless
allowlist (tools/gap_allowlist.txt: one regex per line matched against
"kind name detail") are hidden unless --all is given.
"""
import collections
import glob
import os
import re
import sys

GAP = re.compile(r'\[gap\] kind=(\S+) name=(\S+)(?: detail=(\S+))?(?: caller=0x[0-9a-f]+)?(?: count=(\d+))?')
APP = re.compile(r'launch start=\d+ app=(\S+)')


def load_allowlist():
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'gap_allowlist.txt')
    pats = []
    if os.path.exists(path):
        for line in open(path):
            line = line.split('#', 1)[0].strip()
            if line:
                pats.append(re.compile(line))
    return pats


def main(argv):
    show_all = '--all' in argv
    top = 80
    only_app = None
    files = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == '--top':
            top = int(argv[i + 1]); i += 2; continue
        if a == '--app':
            only_app = argv[i + 1]; i += 2; continue
        if a != '--all':
            files += sorted(glob.glob(os.path.join(a, '*.log'))) if os.path.isdir(a) else [a]
        i += 1
    allow = [] if show_all else load_allowlist()
    runs = collections.Counter()
    apps = collections.defaultdict(set)
    peak = collections.Counter()
    nruns = 0
    for f in files:
        t = open(f, 'rb').read().decode('utf-8', 'replace')
        m = APP.search(t)
        app = m.group(1) if m else os.path.basename(f)
        if only_app and app != only_app:
            continue
        nruns += 1
        seen = {}
        for mm in GAP.finditer(t):
            k = (mm.group(1), mm.group(2), mm.group(3) or '')
            c = int(mm.group(4)) if mm.group(4) else 1
            seen[k] = max(seen.get(k, 0), c)
        for k, c in seen.items():
            runs[k] += 1
            apps[k].add(app)
            peak[k] = max(peak[k], c)
    rows = []
    for k in runs:
        s = ' '.join(k)
        if any(p.search(s) for p in allow):
            continue
        rows.append((len(apps[k]), runs[k], peak[k], k))
    rows.sort(key=lambda r: (-r[0], -r[1], -r[2]))
    print(f'runs={nruns} keys={len(runs)} shown={len(rows)}')
    print(f'{"apps":>4} {"runs":>4} {"peak":>6}  kind name detail  [apps]')
    for na, nr, pk, k in rows[:top]:
        a = ','.join(sorted(x.replace('bundle-', '') for x in apps[k]))
        print(f'{na:4d} {nr:4d} {pk:6d}  {k[0]} {k[1]} {k[2]}  [{a[:90]}]')


if __name__ == '__main__':
    main(sys.argv[1:])
