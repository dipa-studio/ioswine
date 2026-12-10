#!/usr/bin/env python3
"""Split a UIKitCTS guest.log into pages and summarise CA-capture / gap / exception lines.

usage: analyze.py <run-dir> [--md out.md]
Writes a per-page table (declines, raster fallbacks, new [gap] lines, exceptions,
info lines, screenshot path) used for build/uikit-cts/REPORT.md.
"""
import argparse
import collections
import re
import subprocess
import sys
from pathlib import Path

PAGE = re.compile(r'^UIKITCTS page (\d+) (\S+) begin')
NUM = re.compile(r'0x[0-9a-f]+|\b\d+(\.\d+)?\b')
KEEP = (
    ('declined', re.compile(r'\[ca-layers\] declined (.*)')),
    ('raster', re.compile(r'\[ca-layers\] raster-fallback (.*)')),
    ('gap', re.compile(r'\[gap\] (.*)')),
    ('exception', re.compile(r'(UIKITCTS exception .*|\*\*\* Terminating.*|lsk CRASH.*|NSInternalInconsistency.*|Assertion failure.*|\[UIKit\] .*unsatisfiable.*)')),
    ('info', re.compile(r'UIKITCTS ((?:info|event) .*)')),
)


def norm(text):
    return NUM.sub('N', text.strip())


def split(log_text):
    pages = collections.OrderedDict()
    cur = 'boot'
    pages[cur] = collections.defaultdict(list)
    for line in log_text.splitlines():
        m = PAGE.match(line)
        if m:
            cur = m.group(2)
            pages[cur] = collections.defaultdict(list)
            continue
        for kind, rx in KEEP:
            mm = rx.search(line)
            if mm:
                pages[cur][kind].append(mm.group(1))
                break
    return pages


def thumb(path):
    try:
        return subprocess.run(['magick', str(path), '-resize', '90x200!', '-depth', '8', 'gray:-'],
                              capture_output=True, timeout=60, check=True).stdout
    except (OSError, subprocess.SubprocessError):
        return None


def stale_pages(shots):
    """Pages whose frame equals the previous page's frame: the capture froze."""
    stale, prev = set(), None
    for name, path in shots.items():
        cur = thumb(path)
        if cur and prev and len(cur) == len(prev):
            diff = sum(abs(a - b) for a, b in zip(cur, prev)) / len(cur)
            if diff < 0.5:
                stale.add(name)
        prev = cur
    return stale


def summarise(pages, shots):
    stale = stale_pages(shots)
    out = []
    out.append('| page | declined | raster-fallback | gap | exceptions | screenshot |')
    out.append('|---|---|---|---|---|---|')
    for name, kinds in pages.items():
        def top(kind, n=3):
            c = collections.Counter(norm(x) for x in kinds.get(kind, []))
            return '<br>'.join(f'{v}× `{k[:90]}`' for k, v in c.most_common(n)) or '–'
        out.append(f"| {name} | {top('declined')} | {top('raster')} | {len(kinds.get('gap', []))} | "
                   f"{top('exception', 2)} | {'**STALE** ' if name in stale else ''}{shots.get(name, '–')} |")
    return '\n'.join(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('run')
    ap.add_argument('--md')
    a = ap.parse_args()
    run = Path(a.run)
    text = '\n'.join(f.read_text(errors='replace') for f in sorted(run.glob('**/guest.log')))
    pages = split(text)
    shots = {}
    for p in sorted(run.glob('**/[0-9][0-9]-*.png'), key=lambda q: (str(q.parent), q.name)):
        m = re.match(r'\d+-(.+)\.png', p.name)
        if m:
            shots[m.group(1)] = str(p.resolve())
    md = [f'## Run {run}', '', summarise(pages, shots), '']
    md.append('### Info / events per page')
    for name, kinds in pages.items():
        if kinds.get('info'):
            md.append(f'**{name}**')
            md += [f'    {x}' for x in kinds['info']]
    md.append('')
    md.append('### All distinct declines / raster fallbacks')
    allc = collections.Counter()
    for name, kinds in pages.items():
        for k in ('declined', 'raster'):
            for x in kinds.get(k, []):
                allc[(k, norm(x))] += 1
    for (k, x), v in allc.most_common():
        md.append(f'- {v}× {k}: `{x}`')
    s = '\n'.join(md) + '\n'
    if a.md:
        Path(a.md).write_text(s)
    else:
        sys.stdout.write(s)


if __name__ == '__main__':
    main()
