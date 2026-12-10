#!/usr/bin/env python3
"""Real release gate: drives the real Surface launcher on zeus app by app and asserts measurable outcomes.

  tools/real-gate.py --label X [--candidate DIGEST] [--apps reddit,aidoku] [--set app.key=value]...
                     [--lock-wait S] [--total-budget S]
  tools/real-gate.py --label X --suite doom   2-min injected doomscroll per app (Reddit, YouTube feed + Shorts,
                                             Telegram history, Instagram once installed): frame-interval p50/p95/max,
                                             main_pct, late image tiles, stuck spinners -> per-app doomscroll score
  tools/real-gate.py --evaluate X            recompute build/real-gate/X/report.* from the saved evidence
  tools/real-gate.py --compare A B           diff two reports (labels or report.json paths)

One phone-lock hold per app: `timeout … flock -w LOCKWAIT /tmp/opencode/zeus-phone.lock timeout -k 5 280
real-gate.py --session APP …`. NO Android input events (swarm-phone-protocol rule 00). Inside the hold the
session reads the keyguard state (SCREEN LOCKED → the gate stops; nothing is woken or unlocked), asks the
Surface automation STATUS (degraded launcher: no root, no GPU candidate, only 3 apps, failure=…), stops an
orphaned launcher guest with --session-stop, optionally selects --candidate (staged digest, restored to the
lead's base in the same hold), LAUNCHes the app via main tools/surface-ui.py, records the first frame, plays
passive steps (waits, screenshots) and guest-injected input (`inject` steps through surface-ui.py's inject(),
the Surface INPUT broadcast, in STATUS points; text/key have no broadcast yet and their checks report
PENDING), stops via --session-stop and pulls the
run log. Checks run on the host: screenshots (entropy / dominant colour / detail, colourful thumbnails,
changes, dark blobs), [ca-prof-sum] / [ca-prof] frame timing inside the labelled input windows (device
uptime == CLOCK_BOOTTIME == ca-prof t_ms), crash / helper-fault / commit-failed log lines.

Output: build/real-gate/<label>/report.md + report.json (+ <app>/session.json, shots, run.log).
Test: python3 tests/host/real_gate_test.py (fake phone, no device).
"""
import argparse
import datetime
import importlib.util
import json
import math
import os
import re
import shutil
import signal
import statistics
import subprocess
import sys
import time
import zlib

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, HERE)
from symbolicate import MAIN_ROOT
MAIN = os.environ.get('IOSWINE_MAIN') or MAIN_ROOT  # select and restore from the same checkout
LOCK = '/tmp/opencode/zeus-phone.lock'
CONFIG = os.path.join(HERE, 'real-gate.json')
OUTROOT = os.path.join(REPO, 'build', 'real-gate')
SESSION_LIMIT = 280      # outer `timeout` per lock hold (watchdog kills at 360 s)
SESSION_BUDGET = 255     # internal deadline: steps stop early so Stop + log pull fit before SESSION_LIMIT
FLOCK_CONFLICT = 99
LOCKED_MSG = 'SCREEN LOCKED — ask the user'

# Launch/stop/status/screencap only through the main checkout's surface-ui.py (lead rule; picks up its newest
# automation API, e.g. guest touch injection). REAL_GATE_SURFACE_UI overrides the path (tests).
_SUI_PATH = os.environ.get('REAL_GATE_SURFACE_UI') or (os.path.join(MAIN, 'tools', 'surface-ui.py')
                                                      if os.path.exists(os.path.join(MAIN, 'tools', 'surface-ui.py'))
                                                      else os.path.join(HERE, 'surface-ui.py'))
_spec = importlib.util.spec_from_file_location('surface_ui', _SUI_PATH)
sui = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(sui)


def log(msg):
    print('%s %s' % (datetime.datetime.now().strftime('%H:%M:%S'), msg), flush=True)


# ============================================================================ config
def load_config(path=CONFIG):
    with open(path) as f:
        return json.load(f)


def thresholds_for(cfg, app, overrides=()):
    th = dict(cfg.get('thresholds', {}))
    th.update(cfg['apps'][app].get('thresholds', {}))
    for o in overrides:
        k, _, v = o.partition('=')
        a, _, key = k.partition('.')
        if not key:
            a, key = '*', a
        if a in ('*', app):
            th[key] = float(v)
    return th


def tval(th, v):
    """A check parameter is either a number or the name of a threshold."""
    return th[v] if isinstance(v, str) and v in th else v


# ============================================================================ images
def _png_decode(data):
    """Minimal 8-bit PNG decoder (colour types 0/2/4/6, all filters); used when ImageMagick is missing."""
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError('not a PNG')
    i, idat, w = 8, b'', None
    while i < len(data):
        n = int.from_bytes(data[i:i + 4], 'big')
        t = data[i + 4:i + 8]
        c = data[i + 8:i + 8 + n]
        if t == b'IHDR':
            w, h, depth, ctype = int.from_bytes(c[0:4], 'big'), int.from_bytes(c[4:8], 'big'), c[8], c[9]
            if depth != 8 or c[12]:
                raise ValueError('unsupported PNG')
        elif t == b'IDAT':
            idat += c
        i += 12 + n
    bpp = {0: 1, 2: 3, 4: 2, 6: 4}[ctype]
    raw = zlib.decompress(idat)
    stride = w * bpp
    out = np.zeros((h, stride), np.uint8)
    prev = np.zeros(stride, np.int32)
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = np.frombuffer(raw, np.uint8, stride, y * (stride + 1) + 1).astype(np.int32)
        if f == 0:
            cur = line
        elif f == 2:
            cur = (line + prev) & 255
        else:
            cur = np.zeros(stride, np.int32)
            for x in range(stride):
                a = cur[x - bpp] if x >= bpp else 0
                b = prev[x]
                if f == 1:
                    v = a
                elif f == 3:
                    v = (a + b) >> 1
                else:
                    cc = prev[x - bpp] if x >= bpp else 0
                    p = a + b - cc
                    pa, pb, pc = abs(p - a), abs(p - b), abs(p - cc)
                    v = a if pa <= pb and pa <= pc else (b if pb <= pc else cc)
                cur[x] = (line[x] + v) & 255
        out[y] = cur
        prev = cur
    px = out.reshape(h, w, bpp)
    if ctype in (0, 4):
        return np.repeat(px[:, :, :1], 3, axis=2)
    return px[:, :, :3].copy()


_IMG_CACHE = {}


def load_rgb(path):
    if path in _IMG_CACHE:
        return _IMG_CACHE[path]
    img = None
    if shutil.which('magick'):
        p = subprocess.run(['timeout', '60', 'magick', path, '-depth', '8', 'ppm:-'], stdout=subprocess.PIPE,
                           stderr=subprocess.DEVNULL)
        if p.returncode == 0:
            d = p.stdout
            parts, i = [], 0
            while len(parts) < 4:
                while d[i:i + 1].isspace():
                    i += 1
                j = i
                while not d[j:j + 1].isspace():
                    j += 1
                parts.append(d[i:j])
                i = j
            w, h = int(parts[1]), int(parts[2])
            img = np.frombuffer(d, np.uint8, w * h * 3, i + 1).reshape(h, w, 3)
    if img is None:
        with open(path, 'rb') as f:
            img = _png_decode(f.read())
    _IMG_CACHE[path] = img
    return img


def guest_view(path, rect, step=4):
    """Screenshot cropped to the guest view and subsampled (step px) -> float32 HxWx3."""
    img = load_rgb(path)
    if rect:
        x0, y0, x1, y1 = [int(v) for v in rect]
        h, w = img.shape[:2]
        if x1 <= w and y1 <= h and x1 - x0 > 50 and y1 - y0 > 50:
            img = img[y0:y1, x0:x1]
    return img[::step, ::step].astype(np.float32)


def luma(a):
    return a[:, :, 0] * 0.299 + a[:, :, 1] * 0.587 + a[:, :, 2] * 0.114


def _blocks(a, b=8):
    h, w = a.shape[0] // b * b, a.shape[1] // b * b
    a = a[:h, :w]
    return a.reshape(h // b, b, w // b, b, *a.shape[2:]).swapaxes(1, 2).reshape(h // b, w // b, b * b, *a.shape[2:])


def content_metrics(a):
    y = luma(a)
    hist = np.bincount((y.astype(np.int32) >> 2).ravel(), minlength=64).astype(np.float64)
    p = hist[hist > 0] / hist.sum()
    q = ((a[:, :, 0].astype(np.int32) >> 5) << 6) | ((a[:, :, 1].astype(np.int32) >> 5) << 3) | (a[:, :, 2].astype(np.int32) >> 5)
    bl = _blocks(y)
    detail = float((bl.std(axis=2) > 6).mean()) if bl.size else 0.0
    cb = _blocks(a)
    mx, mn = cb.max(axis=3), cb.min(axis=3)
    sat = ((mx - mn) / np.maximum(mx, 1)).mean(axis=2)
    colorful = float(((sat > 0.25) & (_blocks(y).std(axis=2) > 12)).mean()) if cb.size else 0.0
    return {'entropy': round(float(-(p * np.log2(p)).sum()), 2),
            'dominant': round(float(np.bincount(q.ravel()).max() / q.size), 3),
            'detail': round(detail, 3), 'colorful': round(colorful, 3)}


def diff_frac(a, b):
    if a.shape != b.shape:
        h, w = min(a.shape[0], b.shape[0]), min(a.shape[1], b.shape[1])
        a, b = a[:h, :w], b[:h, :w]
    return round(float((np.abs(a - b).max(axis=2) > 24).mean()), 4)


def dark_blob(before, after):
    """Largest 4-connected region that got >= 40 luma darker, as a fraction of the guest view. A menu or
    popover rendering a huge dark shadow around itself shows up here (DuckDuckGo '...' menu: ~18 %). A
    full-screen dimming backdrop would too, so use it only where the UI should not dim (menus)."""
    h, w = min(before.shape[0], after.shape[0]), min(before.shape[1], after.shape[1])
    yb, ya = luma(before[:h, :w]), luma(after[:h, :w])
    m = yb - ya > 40
    cells = _blocks(m.astype(np.float32), 4).mean(axis=2) > 0.5
    ch, cw = cells.shape
    seen = np.zeros_like(cells)
    best = 0
    for sy, sx in zip(*np.nonzero(cells)):
        if seen[sy, sx]:
            continue
        seen[sy, sx] = True
        stack, n = [(sy, sx)], 0
        while stack:
            y, x = stack.pop()
            n += 1
            for ny, nx in ((y + 1, x), (y - 1, x), (y, x + 1), (y, x - 1)):
                if 0 <= ny < ch and 0 <= nx < cw and cells[ny, nx] and not seen[ny, nx]:
                    seen[ny, nx] = True
                    stack.append((ny, nx))
        best = max(best, n)
    return round(best / float(max(1, ch * cw)), 4)


def color_frac(a, region, rgb, tol):
    h, w = a.shape[:2]
    x0, y0, x1, y1 = int(region[0] * w), int(region[1] * h), int(region[2] * w), int(region[3] * h)
    r = a[y0:max(y0 + 1, y1), x0:max(x0 + 1, x1)]
    d = np.abs(r - np.array(rgb, np.float32)).max(axis=2)
    return round(float((d <= tol).mean()), 4)


# ============================================================================ logs
RE_KV = re.compile(r'(\w+)=(\S+)')
# crash evidence only: informational lines that merely name a signal (Crashlytics: "The signal SIGABRT has a
# non-Crashlytics handler") are not crashes; a dying guest also shows up as alive=0 before Stop
RE_CRASH = re.compile(r'\[lsk CRASH\]|Terminating app due to uncaught exception|(^|: )[Ff]atal error: |'
                      r'EXC_BAD_ACCESS \(|abort\(\) called')
RE_EXIT = re.compile(r'^=== ioswine launch exit=(\d+)')
RE_HELPER = re.compile(r'Broken pipe|Connection reset|helper-reinit|metal-helper.*(died|exited|disconnect)', re.I)


def parse_prof(text):
    frames, sums = [], []
    for ln in text.splitlines():
        i = ln.find('[ca-prof')
        if i < 0:
            continue
        s = ln[i:]
        if s.startswith('[ca-prof-sum]'):
            d = dict(RE_KV.findall(s))
            try:
                t = float(d['t_ms']) / 1000.0
                win = float(d.get('win_ms', 1000)) / 1000.0
                sums.append({'t0': t - win, 't': t, 'fps': float(d.get('fps', 0)), 'frames': int(d.get('frames', 0)),
                             'declines': int(d.get('declines', 0)), 'line': s.strip(),
                             'main_pct': float(d['main_pct']) if 'main_pct' in d else None})
            except (KeyError, ValueError):
                pass
        elif s.startswith('[ca-prof] t_ms='):
            d = dict(RE_KV.findall(s))
            try:
                frames.append({'t': float(d['t_ms']) / 1000.0, 'out': d.get('out', ''), 'declined': d.get('declined', '-')})
            except (KeyError, ValueError):
                pass
    return frames, sums


def windows_for(sess, labels, pad):
    labels = [labels] if isinstance(labels, str) else labels
    out = []
    for m in sess.get('marks', []):
        if m.get('label') in labels and m.get('t0') is not None:
            out.append((m['t0'], m['t'] + pad))
    return out


def window_stats(frames, sums, wins):
    """Frame statistics inside the input windows (seconds of device uptime)."""
    def inside(t):
        return any(a <= t <= b for a, b in wins)
    total = sum(b - a for a, b in wins)
    new = sorted(f['t'] for f in frames if f['out'] == 'new' and inside(f['t']))
    declined = sum(1 for f in frames if f['out'] == 'declined' and inside(f['t']))
    ivs = []
    longest = 0.0
    for a, b in wins:
        ts = [t for t in new if a <= t <= b]
        ivs += [y - x for x, y in zip(ts, ts[1:]) if y > x]
        edges = [a] + ts + [b]
        longest = max([longest] + [y - x for x, y in zip(edges, edges[1:])])
    ov = [s for s in sums if any(min(s['t'], b) - max(s['t0'], a) >= min(0.3, b - a) for a, b in wins)]
    zero_sum = [s for s in ov if s['frames'] == 0 and s['t'] - s['t0'] >= 1.0]
    sum_declines = sum(s['declines'] for s in ov)
    return {
        'windows': len(wins), 'seconds': round(total, 2), 'new_frames': len(new),
        'sum_fps_p50': round(statistics.median([s['fps'] for s in ov]), 1) if ov else None,
        'frame_fps_p50': round(1.0 / statistics.median(ivs), 1) if ivs else None,
        'longest_no_frame_s': round(longest, 2), 'zero_sum_windows': len(zero_sum),
        'declines': max(declined, sum_declines),
        'declines_per_s': round(max(declined, sum_declines) / total, 2) if total else None,
        'sum_lines': [s['line'] for s in ov][:6],
    }


RE_IWC1 = re.compile(r'IWC1 complete generation=\d+ frame=(\d+) released=\d+ latch_ns=(-?\d+)')


def parse_iwc1(text, offset):
    """Scanout latch times (IWC1 complete, CLOCK_MONOTONIC ns) moved onto the uptime axis."""
    if offset is None:
        return []
    out = []
    for m in RE_IWC1.finditer(text):
        ns = int(m.group(2))
        if ns > 0:
            out.append(ns / 1e9 + offset)
    return sorted(out)


def doom_windows(sess, pad):
    """One window per doomscroll gesture: [t0, min(end + pad, next gesture's t0)], so a reading pause after a
    fling settles is never counted as a frame interval."""
    ms = sorted((m for m in sess.get('marks', []) if m.get('label') == 'doom'), key=lambda m: m['t0'])
    wins = []
    for i, m in enumerate(ms):
        end = m['t'] + pad
        if i + 1 < len(ms):
            end = min(end, ms[i + 1]['t0'])
        wins.append((m['t0'], max(end, m['t'])))
    return wins


def intervals_in(ts, wins):
    iv = []
    for a, b in wins:
        w = [t for t in ts if a <= t <= b]
        iv += [(y - x) * 1000.0 for x, y in zip(w, w[1:]) if y > x]
    return iv


def pctl(v, q):
    if not v:
        return None
    v = sorted(v)
    return v[min(len(v) - 1, max(0, int(math.ceil(q / 100.0 * len(v))) - 1))]


def placeholder_tiles(a, min_tile=0.02, flat_std=2.0, bg_tol=12):
    """Large flat neutral-grey rectangles in the content area (top 8 % / bottom 10 % bars excluded) that are not
    the page background: image placeholders. Returns (largest tile fraction of the content area, tile count)."""
    h = a.shape[0]
    c = a[int(h * 0.08):int(h * 0.90)]
    bl = _blocks(c, 4)  # step-4 image: 16 screen px blocks
    if not bl.size:
        return 0.0, 0
    std = bl.std(axis=2).max(axis=2)
    mean = bl.mean(axis=2)
    # page background: the commonest flat colour in the outer cell columns (feed margins), else of the whole area
    # (placeholders can outnumber the background, so the global mode alone is not enough)
    flat = std < flat_std
    edge = np.zeros_like(flat)
    edge[:, :1] = edge[:, -1:] = True
    pool = mean[flat & edge] if (flat & edge).sum() >= 3 else mean[flat] if flat.any() else mean.reshape(-1, 3)
    qq = (pool.astype(np.int32) >> 4)
    keys = (qq[:, 0] << 8) | (qq[:, 1] << 4) | qq[:, 2]
    top = np.bincount(keys).argmax()
    bg = pool[keys == top].mean(axis=0)
    # placeholders are neutral mid-tone greys; black image/video letterboxes and coloured UI fills are not
    lum = mean[:, :, 0] * 0.299 + mean[:, :, 1] * 0.587 + mean[:, :, 2] * 0.114
    grey = (mean.max(axis=2) - mean.min(axis=2) < 16) & (lum >= 50) & (lum <= 235)
    cand = flat & grey & (np.abs(mean - bg).max(axis=2) > bg_tol)
    ch, cw = cand.shape
    seen = np.zeros_like(cand)
    best, count = 0.0, 0
    for sy, sx in zip(*np.nonzero(cand)):
        if seen[sy, sx]:
            continue
        seen[sy, sx] = True
        stack, cells = [(sy, sx)], []
        while stack:
            y, x = stack.pop()
            cells.append((y, x))
            for ny, nx in ((y + 1, x), (y - 1, x), (y, x + 1), (y, x - 1)):
                if 0 <= ny < ch and 0 <= nx < cw and cand[ny, nx] and not seen[ny, nx]:
                    seen[ny, nx] = True
                    stack.append((ny, nx))
        ys, xs = [y for y, _ in cells], [x for _, x in cells]
        bh, bw = max(ys) - min(ys) + 1, max(xs) - min(xs) + 1
        frac = len(cells) / float(ch * cw)
        if frac >= min_tile and bh >= 3 and bw >= 3 and len(cells) >= 0.8 * bh * bw:
            count += 1
            best = max(best, frac)
    return round(best, 4), count


_DOOM_CACHE = {}


def doom_metrics(sess, text, th):
    key = (id(sess), len(text))
    if key in _DOOM_CACHE:
        return _DOOM_CACHE[key]
    d = sess.get('doom') or {}
    wins = doom_windows(sess, th['doom_pad_s'])
    iw = parse_iwc1(text, sess.get('mono_offset'))
    frames, sums = parse_prof(text)
    ca = sorted(f['t'] for f in frames if f['out'] == 'new')
    src, ts = ('IWC1 scanout latch', iw) if len(intervals_in(iw, wins)) >= 20 else ('[ca-prof] out=new', ca)
    iv = intervals_in(ts, wins)
    ov = [x for x in sums if any(min(x['t'], b) - max(x['t0'], a) >= 0.3 for a, b in wins) and x.get('main_pct') is not None]
    tiles, blank_runs, late = [], [], 0
    run_start = None
    for name in d.get('shots', []):
        sh = sess['shots'].get(name) or {}
        if not sh.get('path') or not os.path.exists(sh['path']):
            continue
        g = guest_view(sh['path'], sess.get('rect'))
        frac, n = placeholder_tiles(g, th['doom_tile_min'])
        tiles.append((name, frac, n))
        late += n > 0
        hh = g.shape[0]
        cm = content_metrics(g[int(hh * 0.08):int(hh * 0.90)])
        blank = cm['dominant'] >= 0.85 and cm['detail'] < 0.08
        if blank and run_start is None:
            run_start = sh['rel']
        if not blank and run_start is not None:
            blank_runs.append(sh['rel'] - run_start)
            run_start = None
        last_rel = sh['rel']
    if run_start is not None:
        blank_runs.append(last_rel - run_start)
    m = {
        'gestures': d.get('done', 0), 'planned': d.get('planned', 0), 'scrolled_s': d.get('scrolled_s', 0),
        'target_s': d.get('target_s'), 'source': src, 'intervals': len(iv), 'windows': len(wins),
        'p50_ms': round(pctl(iv, 50), 1) if iv else None, 'p95_ms': round(pctl(iv, 95), 1) if iv else None,
        'max_ms': round(max(iv), 1) if iv else None,
        'fps_p50': round(1000.0 / pctl(iv, 50), 1) if iv else None,
        'main_pct_p50': round(statistics.median([x['main_pct'] for x in ov]), 1) if ov else None,
        'main_pct_max': round(max(x['main_pct'] for x in ov), 1) if ov else None,
        'shots': len(tiles), 'late_tile_shots': late,
        'late_tile_frac': round(late / float(len(tiles)), 3) if tiles else None,
        'tiles': tiles, 'longest_blank_s': round(max(blank_runs), 1) if blank_runs else 0.0,
    }
    _DOOM_CACHE[key] = m
    return m


def doom_score(m, crashed):
    """0-100: fps p50 (40), p95 interval (30), worst hitch (10), images on time (15), no stuck spinner (5).
    A crash scores 0."""
    if crashed or not m or m.get('fps_p50') is None:
        return 0
    cl = lambda v: max(0.0, min(1.0, v))  # noqa: E731
    sc = 40 * cl(m['fps_p50'] / 60.0)
    sc += 30 * cl((50.0 - m['p95_ms']) / (50.0 - 16.7))
    sc += 10 * cl((250.0 - m['max_ms']) / (250.0 - 33.0))
    sc += 15 * (1.0 - (m['late_tile_frac'] if m['late_tile_frac'] is not None else 1.0))
    sc += 5 * (1.0 if m['longest_blank_s'] <= 5.0 else 0.0)
    return int(round(sc))


# ============================================================================ checks
def _res(name, status, value=None, threshold=None, detail='', evidence=(), shots=()):
    return {'name': name, 'status': status, 'value': value, 'threshold': threshold, 'detail': detail,
            'evidence': list(evidence)[:8], 'shots': [s for s in shots if s]}


def _shot(sess, name):
    s = sess.get('shots', {}).get(name)
    return s if s and s.get('path') and os.path.exists(s['path']) else None


def fit_rect(rect, points):
    """The guest picture inside the SurfaceView keeps the guest aspect (STATUS points=WxH) and is centred:
    on zeus 393x852 pt in [0,108,1440,2934] is [68,108,1372,2934]."""
    if not rect or not points:
        return rect
    x0, y0, x1, y1 = rect
    sw, sh = x1 - x0, y1 - y0
    s = min(sw / float(points[0]), sh / float(points[1]))
    w, h = points[0] * s, points[1] * s
    return [int(round(x0 + (sw - w) / 2)), int(round(y0 + (sh - h) / 2)), int(round(x0 + (sw + w) / 2)),
            int(round(y0 + (sh + h) / 2))]


def evaluate_app(sess, text, app_cfg, th):
    """sess: session.json dict, text: run log -> [check results]."""
    rect = fit_rect(sess.get('rect'), sess.get('points'))
    sess['rect'] = rect
    frames, sums = parse_prof(text)
    lines = text.splitlines()
    res = []
    reached = sess.get('launched_ok', False)
    for chk in app_cfg['checks']:
        name, kind = chk[0], (chk[1] if len(chk) > 1 else chk[0])
        p = chk[2] if len(chk) > 2 else {}
        info = bool(p.get('info'))
        needs = list(p.get('needs', [])) + ([p['label']] if p.get('label') else []) + list(p.get('labels', []))
        missing = [l for l in needs if l in sess.get('skipped_labels', [])]
        if reached and missing:
            why = sorted({sess.get('skip_reasons', {}).get(l, 'inject API not available yet') for l in missing})
            res.append(_res(name, 'PENDING', detail='needs guest input %s: %s' % (', '.join(missing), '; '.join(why))))
            continue
        req = [x for x in p.get('requires', []) if next((c['status'] for c in res if c['name'] == x), 'FAIL') != 'PASS']
        if reached and req:
            st = 'PENDING' if any(c['status'] == 'PENDING' for c in res if c['name'] in req) else 'FAIL'
            res.append(_res(name, st, detail='requires %s' % ', '.join(req)))
            continue
        try:
            r = _check(name, kind, p, sess, lines, frames, sums, rect, th, reached)
        except Exception as e:  # noqa: BLE001 a broken check must fail loudly, not pass
            r = _res(name, 'FAIL', detail='check error: %r' % e)
        if info and r['status'] == 'FAIL':
            r['status'] = 'INFO'
        res.append(r)
    return res


def _check(name, kind, p, sess, lines, frames, sums, rect, th, reached):
    if kind == 'launched':
        ok = reached
        return _res(name, 'PASS' if ok else 'FAIL', ok, True,
                    sess.get('error') or ('viewer at +%.1fs' % sess.get('launch_s', 0) if ok else 'not launched'),
                    sess.get('events', [])[-4:])
    if not reached:
        return _res(name, 'FAIL', detail='not reached: %s' % (sess.get('error') or 'app did not launch'))
    if kind == 'no_crash':
        crash = [l for l in lines if RE_CRASH.search(l)]
        exits = [l for l in lines if RE_EXIT.match(l)]
        died = sess.get('died_during')
        bad_exit = [l for l in exits if RE_EXIT.match(l).group(1) not in ('0', '143', '137', '15', '9')]
        ok = not crash and not died and sess.get('alive_end', False) and not bad_exit
        why = []
        if died:
            why.append('guest exited during %s' % died)
        if not sess.get('alive_end', False) and not died:
            why.append('guest not alive at the end')
        return _res(name, 'PASS' if ok else 'FAIL', len(crash) + len(bad_exit) + (0 if ok else 1), 0,
                    '; '.join(why) or ('%d crash lines' % len(crash) if crash else 'alive until Stop'),
                    (crash + bad_exit + exits)[:6], [(_shot(sess, 'exit') or {}).get('path')])
    if kind == 'helpers_ok':
        bad = [l for l in lines if RE_HELPER.search(l)]
        devs = [l for l in lines if l.startswith('IWM1 device:')]
        # one Vulkan device for the CA scanout plus one per IOSwineMetal.bundle load (the app's own MTLDevice);
        # anything beyond that is a re-init
        metal = sum(1 for l in lines if l.startswith('[dyld] image') and 'IOSwineMetal.bundle/IOSwineMetal' in l)
        reinit = max(0, len(devs) - 1 - metal)
        ev = bad[:5] + (devs if reinit else [])
        n = len(bad) + reinit
        return _res(name, 'PASS' if n == 0 else 'FAIL', n, 0,
                    'helper Broken pipe / Connection reset lines and Turnip re-inits (%d IWM1 devices, %d Metal clients)' % (
                        len(devs), metal), ev)
    if kind == 'log_absent':
        hits = [l for l in lines if re.search(p['pattern'], l)]
        return _res(name, 'PASS' if not hits else 'FAIL', len(hits), 0, p['pattern'], hits[:5])
    if kind == 'log_has':
        t_after = next((m['t0'] for m in sess.get('marks', []) if m.get('label') == p.get('after_label')), None)
        hits = [l for l in lines if re.search(p['pattern'], l)]
        return _res(name, 'PASS' if hits else 'FAIL', len(hits), '>0',
                    '%s (log lines are not timestamped; after-label %s at t=%s)' % (p['pattern'], p.get('after_label'), t_after),
                    hits[:4])
    if kind == 'content':
        s = _shot(sess, p['shot'])
        if not s:
            return _res(name, 'FAIL', detail='no screenshot %r' % p['shot'])
        m = content_metrics(guest_view(s['path'], rect))
        fails = []
        if m['detail'] < th['content_min_detail']:
            fails.append('detail %.3f < %.3f' % (m['detail'], th['content_min_detail']))
        if m['dominant'] > th['content_max_dominant']:
            fails.append('single colour %.0f%% > %.0f%%' % (100 * m['dominant'], 100 * th['content_max_dominant']))
        if m['entropy'] < th['content_min_entropy']:
            fails.append('entropy %.2f < %.2f' % (m['entropy'], th['content_min_entropy']))
        return _res(name, 'FAIL' if fails else 'PASS', m,
                    {'detail>=': th['content_min_detail'], 'dominant<=': th['content_max_dominant'],
                     'entropy>=': th['content_min_entropy']},
                    '; '.join(fails) or 'non-blank', shots=[s['path']])
    if kind == 'differs':
        a, b = _shot(sess, p['a']), _shot(sess, p['b'])
        if not a or not b:
            return _res(name, 'FAIL', detail='missing screenshot %s' % (p['a'] if not a else p['b']))
        d = diff_frac(guest_view(a['path'], rect), guest_view(b['path'], rect))
        lim = tval(th, p.get('min', 'diff_min'))
        return _res(name, 'PASS' if d >= lim else 'FAIL', d, lim,
                    '%s vs %s: %.1f%% of the view changed%s' % (p['a'], p['b'], 100 * d,
                                                                 '' if d >= lim else ' (tap missed or UI frozen)'),
                    shots=[a['path'], b['path']])
    if kind == 'dark_blob':
        a, b = _shot(sess, p['before']), _shot(sess, p['after'])
        if not a or not b:
            return _res(name, 'FAIL', detail='missing screenshot')
        v = dark_blob(guest_view(a['path'], rect), guest_view(b['path'], rect))
        lim = tval(th, p.get('max', 'dark_blob_max'))
        return _res(name, 'PASS' if v <= lim else 'FAIL', v, lim,
                    'largest new dark region %.1f%% of the view' % (100 * v), shots=[a['path'], b['path']])
    if kind == 'colorful_within':
        within = tval(th, p.get('within', 'thumbs_within_s'))
        series = sorted(((k, s) for k, s in sess.get('shots', {}).items() if k.startswith(p['prefix'])
                         and s.get('rel') is not None and os.path.exists(s.get('path') or '')), key=lambda kv: kv[1]['rel'])
        vals, first = [], None
        for k, s in series:
            c = content_metrics(guest_view(s['path'], rect))['colorful']
            vals.append('%s +%.1fs colorful=%.3f' % (k, s['rel'], c))
            if first is None and c >= th['colorful_min'] and s['rel'] <= within + 1.0:
                first = (k, s)
        if not series:
            return _res(name, 'FAIL', detail='no screenshots')
        return _res(name, 'PASS' if first else 'FAIL', round(first[1]['rel'], 1) if first else None,
                    '<=%ss, colorful>=%s' % (within, th['colorful_min']),
                    ('thumbnails at +%.1fs (%s)' % (first[1]['rel'], first[0])) if first else 'no thumbnails within %ss' % within,
                    vals, [s['path'] for _, s in series])
    if kind == 'changes':
        within = tval(th, p.get('within', 'change_within_s'))
        base = _shot(sess, p['before'])
        series = sorted(((k, s) for k, s in sess.get('shots', {}).items() if k.startswith(p['prefix'])
                         and os.path.exists(s.get('path') or '')), key=lambda kv: kv[1]['rel'])
        go = next((m for m in sess.get('marks', []) if m.get('label') == 'go'), None)
        if not base or not series or not go:
            return _res(name, 'FAIL', detail='missing evidence (pre-shot, GO tap or result shots)')
        t_go = go['host_rel']
        series = [(k, s) for k, s in series if s['rel'] - t_go <= within + 2]
        imgs = [(k, s, guest_view(s['path'], rect)) for k, s in series]
        b0 = guest_view(base['path'], rect)
        steps = []
        for (k1, _, a), (k2, s2, b) in zip(imgs, imgs[1:]):
            steps.append((k2, s2['rel'] - t_go, diff_frac(a, b)))
        lim = th['changed_min']
        changing = [x for x in steps if x[2] >= lim]
        moved = diff_frac(b0, imgs[-1][2]) if imgs else 0
        ok = len(changing) >= 2 and moved >= th['diff_min']
        return _res(name, 'PASS' if ok else 'FAIL', len(changing), '>=2 changes >= %.1f%%' % (100 * lim),
                    '%d of %d consecutive shots changed after GO; final vs pre-GO %.1f%%' % (len(changing), len(steps), 100 * moved),
                    ['%s +%.0fs diff=%.2f%%' % (k, t, 100 * d) for k, t, d in steps], [base['path']] + [s['path'] for _, s in series])
    if kind in ('fps', 'zero_fps', 'declines', 'anim_fps'):
        labels = p.get('labels') or p.get('label')
        pad = th['anim_pad_s'] if kind == 'anim_fps' else th['scroll_pad_s']
        wins = windows_for(sess, labels, pad)
        if not wins:
            return _res(name, 'FAIL', detail='no %s inputs were played' % labels)
        if not frames and not sums:
            return _res(name, 'FAIL', detail='no [ca-prof] lines in the run log (debug-profile missing?)')
        st = window_stats(frames, sums, wins)
        ev = st.pop('sum_lines')
        if kind == 'fps':
            lim = tval(th, p.get('min_p50', 'scroll_fps_p50'))
            v = st['sum_fps_p50']
            ok = v is not None and v >= lim
            return _res(name, 'PASS' if ok else 'FAIL', v, '>=%s' % lim,
                        '[ca-prof-sum] fps p50 over %d %s windows (frame-interval p50 %s fps)' % (st['windows'], labels, st['frame_fps_p50']),
                        ev + [json.dumps(st)])
        if kind == 'zero_fps':
            lim = th['zero_fps_s']
            v = st['longest_no_frame_s']
            ok = v < lim and st['zero_sum_windows'] == 0
            return _res(name, 'PASS' if ok else 'FAIL', v, '<%ss' % lim,
                        'longest stretch without a new frame inside a %s window; %d zero-frame summary windows' % (labels, st['zero_sum_windows']),
                        ev + [json.dumps(st)])
        if kind == 'declines':
            lim = th['declines_per_s']
            v = st['declines_per_s']
            ok = v is not None and v < lim
            return _res(name, 'PASS' if ok else 'FAIL', v, '<%s/s' % lim, '%d declined captures in %.1fs' % (st['declines'], st['seconds']),
                        ev + [json.dumps(st)])
        lim = tval(th, p.get('min_p50', 'anim_fps_p50'))
        v = st['frame_fps_p50']
        ok = v is not None and v >= lim
        return _res(name, 'PASS' if ok else 'FAIL', v, '>=%s' % lim,
                    'frame-interval fps p50 in %d %s windows (%d new frames; summary p50 %s)' % (st['windows'], labels, st['new_frames'], st['sum_fps_p50']),
                    ev + [json.dumps(st)])
    if kind.startswith('doom_'):
        m = doom_metrics(sess, '\n'.join(lines), th)
        if kind == 'doom_duration':
            need = 0.9 * (m['target_s'] or 0)
            ok = m['gestures'] > 0 and m['scrolled_s'] >= need
            return _res(name, 'PASS' if ok else 'FAIL', m['scrolled_s'], '>=%.0fs' % need,
                        '%d gestures injected in %.0f s%s' % (m['gestures'], m['scrolled_s'],
                                                                   ' (truncated by the hold budget)' if sess.get('truncated') else ''))
        if not m['intervals'] and kind in ('doom_fps', 'doom_p95'):
            return _res(name, 'FAIL', detail='no frames inside the %d scroll windows (%s)' % (m['windows'], m['source']))
        ev = ['%s: %d intervals in %d gesture windows' % (m['source'], m['intervals'], m['windows'])]
        if kind == 'doom_fps':
            lim = th['doom_fps_p50']
            return _res(name, 'PASS' if m['fps_p50'] >= lim else 'FAIL', m['fps_p50'], '>=%s fps' % lim,
                        'frame-interval p50 %.1f ms while scrolling' % m['p50_ms'], ev)
        if kind == 'doom_p95':
            lim = th['doom_p95_ms']
            return _res(name, 'PASS' if m['p95_ms'] <= lim else 'FAIL', m['p95_ms'], '<=%s ms' % lim,
                        'frame-interval p95 (max %.0f ms)' % m['max_ms'], ev)
        if kind == 'doom_main':
            return _res(name, 'INFO', m['main_pct_p50'], None, 'main thread %% in capture ticks: p50 %s, max %s' % (
                m['main_pct_p50'], m['main_pct_max']))
        if kind == 'doom_images':
            lim = th['doom_late_tiles_max']
            v = m['late_tile_frac']
            ok = v is not None and v <= lim
            return _res(name, 'PASS' if ok else 'FAIL', v, '<=%s of shots' % lim,
                        '%d of %d screenshots (%.0f s after a fling) still show flat placeholder tiles' % (
                            m['late_tile_shots'], m['shots'], th['doom_shot_after_s']) if m['shots'] else 'no screenshots',
                        ['%s largest tile %.1f%% tiles=%d' % (n, 100 * f, c) for n, f, c in m['tiles'] if c][:8],
                        [sess['shots'][n]['path'] for n, f, c in m['tiles'] if c][:6])
        if kind == 'doom_spinner':
            lim = th['doom_spinner_s']
            v = m['longest_blank_s']
            return _res(name, 'PASS' if v <= lim else 'FAIL', v, '<=%ss' % lim,
                        'longest run of blank/spinner screenshots while scrolling')
    if kind == 'first_frame':
        lim = tval(th, p.get('max', 'first_frame_max_s'))
        v = sess.get('first_frame_s')
        ok = v is not None and v <= lim
        return _res(name, 'PASS' if ok else 'FAIL', v, '<=%ss' % lim,
                    'automation STATUS frameShown=1 after LAUNCH' if v is not None else 'no frame shown (STATUS frameShown=0)',
                    [' '.join('%s=%s' % kv for kv in (sess.get('status_launch') or {}).items())])
    if kind == 'alive_for':
        need = tval(th, p.get('seconds', 'alive_s'))
        v = sess.get('alive_s') or 0
        ok = v >= need and not sess.get('died_during')
        return _res(name, 'PASS' if ok else 'FAIL', round(v, 1), '>=%ss' % need, 'guest alive for %.0fs after the viewer appeared' % v)
    return _res(name, 'FAIL', detail='unknown check kind %r' % kind)


def app_status(sess, checks):
    if sess is None:
        return 'NOT_RUN', 'no session'
    if sess.get('blocked'):
        return 'BLOCKED', sess['blocked']
    fails = [c['name'] for c in checks if c['status'] == 'FAIL']
    pend = [c['name'] for c in checks if c['status'] == 'PENDING']
    if fails:
        return 'FAIL', ', '.join(fails)
    if pend:
        return 'PARTIAL', 'passive checks pass; pending guest input: ' + ', '.join(pend)
    return 'PASS', ''


# ============================================================================ report
def build_report(label, outdir, cfg, overrides=(), meta=None):
    meta = dict(meta or {})
    apps = meta.get('apps') or cfg['order']
    rep = {'label': label, 'generated': datetime.datetime.now().isoformat(timespec='seconds'), 'apps': {}}
    rep.update({k: v for k, v in meta.items() if k != 'apps'})
    blocked_locked = False
    flags = set()
    selected = set()
    for app in apps:
        sp = os.path.join(outdir, app, 'session.json')
        sess = None
        if os.path.exists(sp):
            with open(sp) as f:
                sess = json.load(f)
        if sess is None:
            st = meta.get('not_run', {}).get(app, 'not run')
            rep['apps'][app] = {'status': 'NOT_RUN', 'reason': st, 'checks': []}
            continue
        text = ''
        if sess.get('log_path') and os.path.exists(sess['log_path']):
            with open(sess['log_path'], errors='replace') as f:
                text = f.read()
        th = thresholds_for(cfg, app, overrides)
        checks = [] if sess.get('blocked') else evaluate_app(sess, text, cfg['apps'][app], th)
        status, reason = app_status(sess, checks)
        if sess.get('blocked') == LOCKED_MSG:
            blocked_locked = True
        flags.update(sess.get('launcher_flags') or [])
        if sess.get('selected'):
            selected.add(sess['selected'])
        doom = None
        if sess.get('doom') and not sess.get('blocked'):
            dm = doom_metrics(sess, text, th)
            crashed = any(c['name'] == 'no_crash' and c['status'] == 'FAIL' for c in checks)
            doom = {k: v for k, v in dm.items() if k != 'tiles'}
            doom['score'] = doom_score(dm, crashed) if 'doom' not in sess.get('skipped_labels', []) else None
        rep['apps'][app] = {'status': status, 'reason': reason, 'checks': checks, 'log': sess.get('log_path'), 'doom': doom,
                            'first_frame_s': sess.get('first_frame_s'), 'inject_available': sess.get('inject_available'),
                            'status_launch': sess.get('status_launch'),
                            'run': sess.get('run'), 'selected': sess.get('selected'),
                            'launcher_flags': sess.get('launcher_flags', []), 'screen': sess.get('screen'),
                            'duration_s': sess.get('duration_s'), 'events': sess.get('events', [])[-12:],
                            'thresholds': {k: v for k, v in th.items()}}
    sts = [a['status'] for a in rep['apps'].values()]
    if blocked_locked:
        overall = 'BLOCKED: ' + LOCKED_MSG
    elif any(s == 'FAIL' for s in sts):
        overall = 'FAIL'
    elif sts and all(s == 'PASS' for s in sts):
        overall = 'PASS'
    elif sts and all(s in ('PASS', 'PARTIAL') for s in sts):
        overall = 'INCOMPLETE (passive checks pass; interactive checks pending the guest-input API)'
    else:
        overall = 'INCOMPLETE'
    rep['overall'] = overall
    rep['launcher_flags'] = sorted(flags)
    rep['selected_digests'] = sorted(selected)
    rep['counts'] = {s: sts.count(s) for s in sorted(set(sts))}
    return rep


def write_report(rep, outdir):
    os.makedirs(outdir, exist_ok=True)
    with open(os.path.join(outdir, 'report.json'), 'w') as f:
        json.dump(rep, f, indent=1)
    L = ['# Real gate: %s' % rep['label'], '',
         '**Overall: %s**  (%s)' % (rep['overall'], ', '.join('%s %d' % kv for kv in rep['counts'].items())), '']
    if rep.get('launcher_flags'):
        L += ['**LAUNCHER DEGRADED:** %s' % ', '.join(rep['launcher_flags']), '']
    L += ['- candidate: `%s`' % (rep.get('candidate') or 'none (currently selected)'),
          '- selected on zeus: %s' % (', '.join('`%s`' % d for d in rep.get('selected_digests', [])) or '?'),
          '- generated: %s' % rep['generated'], '',
          '| app | status | reason |', '|---|---|---|']
    for app, a in rep['apps'].items():
        L.append('| %s | %s | %s |' % (app, a['status'], (a.get('reason') or '').replace('|', '/')))
    dooms = [(app, a['doom']) for app, a in rep['apps'].items() if a.get('doom')]
    if dooms:
        L += ['', '## Doomscroll scores', '',
              'Score 0-100: fps p50 (40), p95 frame interval (30), worst hitch (10), images loaded 2 s after a fling (15), '
              'no stuck spinner > 5 s (5); a crash scores 0. Gate: p50 >= 55 fps, p95 <= 33 ms.', '',
              '| app | score | fps p50 | p50 ms | p95 ms | max ms | main % p50/max | late-image shots | longest blank s | gestures / scrolled s | frames from |',
              '|---|---|---|---|---|---|---|---|---|---|---|']
        for app, d in dooms:
            L.append('| %s | **%s** | %s | %s | %s | %s | %s/%s | %s/%s | %s | %s / %s | %s |' % (
                app, 'PENDING' if d.get('score') is None else d['score'], d['fps_p50'], d['p50_ms'], d['p95_ms'],
                d['max_ms'], d['main_pct_p50'], d['main_pct_max'], d['late_tile_shots'], d['shots'], d['longest_blank_s'],
                d['gestures'], d['scrolled_s'], d['source']))
    for app, a in rep['apps'].items():
        L += ['', '## %s: %s' % (app, a['status'])]
        if a.get('reason'):
            L.append('_%s_' % a['reason'])
        if a.get('run'):
            L.append('- run log: `%s` (%s), session %ss' % (a.get('log'), a['run'], a.get('duration_s')))
        if a.get('launcher_flags'):
            L.append('- launcher flags: %s' % ', '.join(a['launcher_flags']))
        if a.get('first_frame_s') is not None or a.get('status_launch'):
            sl = a.get('status_launch') or {}
            L.append('- first frame %s s; STATUS at launch: %s' % (a.get('first_frame_s'), ' '.join(
                '%s=%s' % (k, sl[k]) for k in ('state', 'backend', 'renderer', 'screen', 'fps', 'root', 'apps') if k in sl)))
        if a.get('inject_available') is False:
            L.append('- guest input injection: not available (interactive checks PENDING)')
        if a['checks']:
            L += ['', '| check | status | value | threshold | detail |', '|---|---|---|---|---|']
            for c in a['checks']:
                L.append('| %s | %s | %s | %s | %s |' % (c['name'], c['status'], _fmt(c['value']), _fmt(c['threshold']),
                                                       str(c['detail']).replace('|', '/')))
            for c in a['checks']:
                if c['evidence'] or c['shots']:
                    L.append('')
                    L.append('<details><summary>%s evidence</summary>' % c['name'])
                    L.append('')
                    for s in c['shots']:
                        L.append('- shot: `%s`' % s)
                    if c['evidence']:
                        L.append('```')
                        L += [str(e)[:300] for e in c['evidence']]
                        L.append('```')
                    L.append('</details>')
        if a.get('events'):
            L += ['', '<details><summary>session events</summary>', '', '```'] + a['events'] + ['```', '</details>']
    with open(os.path.join(outdir, 'report.md'), 'w') as f:
        f.write('\n'.join(L) + '\n')


def _fmt(v):
    if isinstance(v, dict):
        return ' '.join('%s=%s' % kv for kv in v.items())
    return '' if v is None else str(v)


def compare(a_ref, b_ref):
    def load(r):
        p = r if r.endswith('.json') else os.path.join(OUTROOT, r, 'report.json')
        with open(p) as f:
            return json.load(f)
    A, B = load(a_ref), load(b_ref)
    L = ['# Real gate compare: %s → %s' % (A['label'], B['label']), '',
         '- overall: %s → %s' % (A['overall'], B['overall']), '',
         '| app | check | %s | %s | change |' % (A['label'], B['label']), '|---|---|---|---|---|']
    regress = fixed = 0
    for app in list(dict.fromkeys(list(A['apps']) + list(B['apps']))):
        ca = {c['name']: c for c in A['apps'].get(app, {}).get('checks', [])}
        cb = {c['name']: c for c in B['apps'].get(app, {}).get('checks', [])}
        sa, sb = A['apps'].get(app, {}).get('status', '-'), B['apps'].get(app, {}).get('status', '-')
        L.append('| **%s** | (app) | %s | %s | %s |' % (app, sa, sb, '' if sa == sb else '%s→%s' % (sa, sb)))
        for name in list(dict.fromkeys(list(ca) + list(cb))):
            x, y = ca.get(name), cb.get(name)
            fx = '%s %s' % (x['status'], _fmt(x['value'])) if x else '-'
            fy = '%s %s' % (y['status'], _fmt(y['value'])) if y else '-'
            ch = ''
            if x and y and x['status'] != y['status']:
                if y['status'] == 'FAIL':
                    ch, regress = 'REGRESSION', regress + 1
                elif x['status'] == 'FAIL':
                    ch, fixed = 'FIXED', fixed + 1
            L.append('| %s | %s | %s | %s | %s |' % (app, name, fx[:60], fy[:60], ch))
    L += ['', 'regressions: %d, fixed: %d' % (regress, fixed)]
    return '\n'.join(L) + '\n', regress


# ============================================================================ session (inside the lock)
# No Android input events at all (swarm-phone-protocol rule 00). Launch/stop/status/screencap go through the
# main checkout's tools/surface-ui.py (Surface automation API broadcast, --session-stop); everything else is a
# passive read (tools/real-gate-dev.sh). In-app interaction is `inject` steps: guest touches through the
# presenter's own touch path (surface-ui.py inject(), INPUT broadcast); unsupported kinds are skipped and the
# checks that need them report PENDING (never PASS).
INJECT_KINDS = ('tap', 'swipe', 'drag', 'back', 'text', 'key')


def expand(steps, k=None):
    out = []
    for s in steps:
        if s[0] == 'repeat':
            for i in range(1, int(s[1]) + 1):
                out += expand(s[2], i)
        elif s[0] == 'shot' and k is not None:
            out.append(['shot', '%s-%d' % (s[1], k)])
        elif s[0] == 'if_color':
            out.append(['if_color'] + list(s[1:6]) + [expand(s[6], k)])
        else:
            out.append(list(s))
    return out


def validate_steps(steps, account):
    """Only passive steps and guest-injected input. Logged-in apps stay read-only: no injected typing/keys,
    no taps in the bottom 6 % (send bars) unless labelled tab*, no horizontal swipes except back."""
    for s in steps:
        if s[0] in ('tap', 'swipe', 'text', 'key', 'back'):
            raise ValueError('screen input is forbidden (rule 00); use ["inject", %r, ...]: %r' % (s[0], s))
        if s[0] == 'if_color':
            validate_steps(s[6], account)
            continue
        if s[0] == 'doomscroll':
            plan = doom_plan('validate', float(s[1]), s[2] if len(s) > 2 else {})
            validate_steps([['inject', g[0], g[1], g[2], g[3], g[4], g[5], 'doom'] for g in plan], account)
            continue
        if s[0] not in ('wait', 'until', 'shot', 'inject', 'if_color'):
            raise ValueError('unknown step %r' % (s,))
        if s[0] != 'inject':
            continue
        kind = s[1]
        if kind not in INJECT_KINDS:
            raise ValueError('unknown inject kind %r' % (s,))
        if not account:
            continue
        if kind in ('text', 'key'):
            raise ValueError('typing in a logged-in app: %r' % (s,))
        if kind == 'tap' and float(s[3]) > 0.94 and not str(s[4] if len(s) > 4 else '').startswith('tab'):
            raise ValueError('tap in the bottom 6%% of a logged-in app: %r' % (s,))
        if kind in ('swipe', 'drag') and abs(float(s[2]) - float(s[4])) > 0.1:
            raise ValueError('horizontal swipe in a logged-in app: %r' % (s,))


def step_label(s):
    """Label of an inject step (last element when it is a string)."""
    return s[-1] if s[0] == 'inject' and len(s) > 2 and isinstance(s[-1], str) else None


KEYGUARD_TRUE = re.compile(r'(mKeyguardShowing|isKeyguardShowing|KeyguardShowing|keyguardShowing|'
                           r'mShowingLockscreen|mDreamingLockscreen)[=:]\s*true')
KEYGUARD_FALSE = re.compile(r'(mKeyguardShowing|isKeyguardShowing|KeyguardShowing|keyguardShowing)[=:]\s*false')


def keyguard_state(kg_text):
    """-> {'locked', 'asleep', 'why'} from `rg.sh kg` (dumpsys window/activity/power lines)."""
    why = []
    m = KEYGUARD_TRUE.search(kg_text)
    locked = bool(m)
    if m:
        why.append(m.group(0))
    focus = re.search(r'focus:.*', kg_text)
    focus = focus.group(0) if focus else ''
    if not locked and re.search(r'Keyguard|Bouncer|NotificationShade', focus) and not KEYGUARD_FALSE.search(kg_text):
        locked = True
        why.append(focus.strip())
    asleep = bool(re.search(r'mWakefulness=(Asleep|Dozing)', kg_text))
    if asleep:
        why.append('screen off')
    return {'locked': locked, 'asleep': asleep, 'why': '; '.join(why)}


def status_flags(st):
    """Degraded-launcher states from the automation STATUS line (the root probe timing out on multi-MB
    profiled logs showed 'no root', 'CPU Classic · no GPU candidate selected' and only 3 apps)."""
    if st is None:
        return ['automation API missing (STATUS unanswered)']
    flags = []
    if st.get('probed') == '0':
        flags.append('device not probed')
    if st.get('root') == '0':
        flags.append('no root')
    apps = st.get('apps', '')
    if apps.isdigit() and int(apps) <= 3:
        flags.append('only %s apps staged' % apps)
    be = st.get('backend', '')
    if st.get('renderer') == 'gpu' and be and be not in ('Idle', '-') and not re.search(r'GPU|Turnip|scanout', be, re.I):
        flags.append('no GPU candidate selected (backend=%s)' % be)
    if st.get('failure', '-') not in ('-', ''):
        flags.append('failure=%s' % st['failure'])
    return flags


RE_VIEW = re.compile(r'^(\s*)([\w.$]+)\{[0-9a-f]+ (\S+) \S+ (-?\d+),(-?\d+)-(-?\d+),(-?\d+)')


def surface_from_top(text):
    """`dumpsys activity top` view hierarchy -> (absolute SurfaceView rect or None, visible). Child bounds are
    relative to the parent, so offsets are summed along the indentation chain."""
    stack, best = [], None
    for ln in text.splitlines():
        m = RE_VIEW.match(ln)
        if not m:
            continue
        ind = len(m.group(1))
        while stack and stack[-1][0] >= ind:
            stack.pop()
        px, py, pv = (stack[-1][1], stack[-1][2], stack[-1][3]) if stack else (0, 0, True)
        l, t, r, b = (int(m.group(i)) for i in range(4, 8))
        vis = pv and m.group(3)[:1] == 'V'
        stack.append((ind, px + l, py + t, vis))
        if m.group(2).endswith('SurfaceView') and r - l >= 100 and b - t >= 100:
            cand = ([px + l, py + t, px + r, py + b], vis)
            if best is None or (vis and not best[1]):
                best = cand
    return best if best else (None, False)


def orphan_names(who, min_age=60):
    """`rg.sh who` line of a launcher guest (gated .iwg loader, not a headless runner) running >= min_age s."""
    m = re.search(r'etime=(?:(\d+)-)?(?:(\d+):)?(\d+):(\d+)', who)
    if not m or not re.search(r'/\.iwg\.|ioswine-gated', who):
        return False
    d, h, mi, se = (int(x) if x else 0 for x in m.groups())
    return ((d * 24 + h) * 60 + mi) * 60 + se >= min_age


class GateError(Exception):
    pass


class Phone:
    """Everything a session does on zeus. Launch/stop/status/screencap: main tools/surface-ui.py (automation API,
    --session-stop). Reads: tools/real-gate-dev.sh. Guest input: surface-ui.py's injection call when present."""
    BASE = '/data/local/tmp/ioswine/.rgate'
    INJECT_FN = 'inject'  # surface-ui.py inject(op, args): op tap|swipe|scroll, args in iOS points

    def __init__(self, sui_mod, sleep=time.sleep):
        self.sui = sui_mod
        self.sleep = sleep

    def root(self, cmd, timeout=60):
        try:
            return self.sui.root(cmd, timeout=timeout)
        except subprocess.TimeoutExpired:
            return '[timeout after %ds]' % timeout

    def install(self):
        try:
            self.sui.dev('push', os.path.join(HERE, 'real-gate-dev.sh'), '.rgate-dev.sh', timeout=60)
        except subprocess.TimeoutExpired:
            raise GateError('push real-gate-dev.sh timed out')
        self.root('mkdir -p %s && mv -f /data/local/tmp/ioswine/.rgate-dev.sh %s/rg.sh' % (self.BASE, self.BASE), timeout=30)

    def rg(self, *a, timeout=40):
        return self.root('sh %s/rg.sh %s' % (self.BASE, ' '.join(str(x) for x in a)), timeout=timeout)

    guest_pid = None  # STATUS pid of our guest (pidof misses guests that renamed their process)

    def probe(self, log='-'):
        out = self.rg('probe', log or '-', self.guest_pid or 0)
        m = re.search(r'probe t=([\d.]+) alive=(\d) pid=(\d+) lines=(\d+) frames=(\d+)', out)
        if not m:
            return None
        mono = re.search(r'mono=(\d+)', out)
        return {'t': float(m.group(1)), 'alive': m.group(2) == '1', 'pid': int(m.group(3)),
                'lines': int(m.group(4)), 'frames': int(m.group(5)),
                'mono': int(mono.group(1)) / 1e9 if mono and int(mono.group(1)) else None}

    def kg(self):
        return self.rg('kg')

    def who(self):
        return self.rg('who').strip()

    def runs(self):
        return [x for x in self.rg('runs').split() if x.startswith('run-')]

    def selected(self):
        m = re.search(r'\b[0-9a-f]{64}\b', self.rg('selected'))
        return m.group(0) if m else None

    def surface_rect(self):
        return surface_from_top(self.rg('top', timeout=60))

    def status(self):
        try:
            return self.sui.status()
        except (subprocess.TimeoutExpired, SystemExit):
            return None

    def launch(self, bundle, wait):
        try:
            return self.sui.launch(bundle, wait=wait)
        except SystemExit as e:
            raise GateError('launch: %s' % e)
        except subprocess.TimeoutExpired:
            raise GateError('launch: device call timed out')

    def stop(self):
        try:
            return bool(self.sui.stop())
        except (subprocess.TimeoutExpired, SystemExit):
            return False

    def shot(self, local):
        os.makedirs(os.path.dirname(local), exist_ok=True)
        try:
            self.sui.shot(local)
        except (subprocess.TimeoutExpired, SystemExit):
            return None
        return local if os.path.exists(local) else None

    def pull_run(self, name, local):
        if not re.fullmatch(r'run-[A-Za-z0-9_.-]+', name or ''):
            return False
        try:
            data = self.sui.dev('root', 'cat /data/local/tmp/ioswine/runs/%s' % name, timeout=150, check=False)
        except subprocess.TimeoutExpired:
            return False
        with open(local, 'w') as f:
            f.write(re.sub(r'\[exit \d+\]\s*$', '', data))
        return True

    def can_inject(self):
        return callable(getattr(self.sui, self.INJECT_FN, None))

    def set_points(self, status):
        """Guest size in iOS points from STATUS points=WxH (the INPUT broadcast's coordinate space)."""
        m = re.fullmatch(r'(\d+(?:\.\d+)?)x(\d+(?:\.\d+)?)', (status or {}).get('points', ''))
        self.points = (float(m.group(1)), float(m.group(2))) if m else None
        return self.points

    def inject(self, kind, params):
        """Guest input through surface-ui.py inject(op, args) (Surface INPUT broadcast, presenter touch path).
        params are fractions of the guest window; converted to points from STATUS. back = left-edge swipe.
        text/key have no API yet: reported as unsupported so their checks stay PENDING."""
        fn = getattr(self.sui, self.INJECT_FN, None)
        if not callable(fn):
            return False, 'inject API not available in tools/surface-ui.py'
        if kind in INJECT_UNSUPPORTED:
            return False, 'inject %s not supported by the INPUT broadcast yet' % kind
        pts = getattr(self, 'points', None)
        if not pts:
            return False, 'STATUS has no points=WxH'
        w, h = pts
        X = lambda f: round(min(max(float(f), 0.0), 1.0) * w, 1)  # noqa: E731
        Y = lambda f: round(min(max(float(f), 0.0), 1.0) * h, 1)  # noqa: E731
        if kind == 'tap':
            op, args = 'tap', [X(params['x']), Y(params['y'])]
        elif kind == 'swipe':
            op, args = 'swipe', [X(params['x1']), Y(params['y1']), X(params['x2']), Y(params['y2']), int(params['ms'])]
        elif kind == 'drag':  # drag then hold: no fling
            op, args = 'scroll', [X(params['x1']), Y(params['y1']), X(params['x2']), Y(params['y2']), int(params['ms'])]
        elif kind == 'back':  # interactive pop: pan from the left edge to 60 % of the width
            op, args = 'swipe', [BACK_EDGE_PT, round(h / 2, 1), round(w * 0.6, 1), round(h / 2, 1), 300]
        else:
            return False, 'unknown inject kind %s' % kind
        try:
            out = fn(op, args)
        except (SystemExit, subprocess.TimeoutExpired, TypeError, ValueError) as e:
            return False, 'inject failed: %s' % e
        return True, '%s %s -> %s' % (op, args, ' '.join(str(out).split())[:120])


INJECT_UNSUPPORTED = ('text', 'key')
BACK_EDGE_PT = 4.0  # UIScreenEdgePanGestureRecognizer wants the touch to start at the screen edge


class SessionKilled(BaseException):
    pass


def _on_term(signum, frame):
    raise SessionKilled('signal %d' % signum)


def run_session(app, label, outdir, cfg, phone, candidate=None, budget=SESSION_BUDGET, sleep=time.sleep,
                clock=time.time, select_fn=None, restore_fn=None, stop_orphans=True):
    acfg = cfg['apps'][app]
    adir = os.path.join(outdir, app)
    os.makedirs(os.path.join(adir, 'shots'), exist_ok=True)
    t_start = clock()
    deadline = t_start + budget
    sess = {'app': app, 'label': label, 'candidate': candidate, 'bundle': acfg['bundle'], 'account': bool(acfg.get('account')),
            'started': datetime.datetime.now().isoformat(timespec='seconds'),
            'marks': [], 'shots': {}, 'events': [], 'launched_ok': False, 'inject_available': phone.can_inject(),
            'skipped_labels': []}
    launched = False
    selected_cand = False
    before = set()

    def ev(m):
        sess['events'].append('%5.1f %s' % (clock() - t_start, m))
        log('[%s] %s' % (app, m))
    try:
        steps = expand(acfg['steps'])
        validate_steps(steps, acfg.get('account', False))
        phone.install()
        kg = phone.kg()
        st = keyguard_state(kg)
        sess['screen'] = st
        sess['screen_raw'] = kg.strip()[-800:]
        if st['locked'] or st['asleep']:
            sess['blocked'] = LOCKED_MSG
            ev('%s (%s)' % (LOCKED_MSG, st['why']))
            return sess
        status = phone.status()
        sess['status_before'] = status
        sess['launcher_flags'] = status_flags(status)
        if sess['launcher_flags']:
            ev('LAUNCHER DEGRADED: %s' % ', '.join(sess['launcher_flags']))
        if status is None:
            sess['blocked'] = 'automation API missing in the installed Surface APK (no tile tapping: rule 00)'
            ev(sess['blocked'])
            return sess
        p = phone.probe()
        busy = status.get('state') in ('launching', 'running')
        if (p and p['alive']) or busy:
            who = phone.who() or 'STATUS state=%s app=%s pid=%s' % (status.get('state'), status.get('app'), status.get('pid'))
            # STATUS only reports the launcher's own guest: running for >= 60 s while we hold the lock = orphan
            age_ms = status.get('sinceLaunchMs', '')
            orphan = orphan_names(who) or (busy and age_ms.isdigit() and int(age_ms) >= 60000)
            if not (stop_orphans and orphan):
                sess['blocked'] = 'another guest is running (%s): not ours, not touched' % who
                ev(sess['blocked'])
                return sess
            # We hold the phone lock, so a launcher guest running >= 60 s was left behind by an agent that
            # released the lock without Stop (the watchdog would stop it too): --session-stop it.
            ok = phone.stop()
            sess['orphan_stopped'] = {'who': who, 'stopped': ok}
            ev('orphan launcher guest (%s): session-stop -> %s' % (who, ok))
            if not ok:
                sess['blocked'] = 'orphan guest could not be stopped (%s)' % who
                return sess
        if candidate:
            rc, out = (select_fn or select_candidate)(phone, candidate)
            ev('select %s rc=%d %s' % (candidate[:12], rc, out.strip()[-160:]))
            if rc:
                sess['blocked'] = 'candidate selection failed rc=%d: %s' % (rc, out.strip()[-200:])
                return sess
            selected_cand = True
        sess['selected'] = phone.selected()
        before = set(phone.runs())
        launched = True
        t_l = clock()
        phone.launch(acfg['bundle'], wait=20)
        # first frame: poll the automation STATUS (frameShown=1) within the launch budget
        first = None
        for _ in range(30):
            stt = phone.status() or {}
            if stt.get('frameShown') == '1':
                first = clock() - t_l
                break
            if stt.get('state') not in ('launching', 'running') and _ > 3:
                break
            if clock() - t_l > 40:
                break
            sleep(1.0)
        sess['status_launch'] = stt
        if str(stt.get('pid', '')).isdigit() and int(stt['pid']) > 0:
            phone.guest_pid = int(stt['pid'])
        pts = phone.set_points(stt) or phone.set_points(phone.status())
        sess['points'] = list(pts) if pts else None
        sess['first_frame_s'] = round(first, 1) if first is not None else None
        p = phone.probe()
        if not (p and p['alive']):
            raise GateError('guest not running after LAUNCH (state=%s failure=%s)' % (stt.get('state'), stt.get('failure')))
        sess['launched_ok'] = True
        sess['launch_s'] = round(clock() - t_l, 1)
        rect, vis = phone.surface_rect()
        if not (rect and vis):
            sess['top_raw'] = phone.rg('top', timeout=60)[:3000]
        sess['rect'] = rect if rect and vis else DEFAULT_RECT
        sess['rect_source'] = 'dumpsys activity top' if rect and vis else 'default'
        sess['surface_rect'] = sess['rect']
        sess['rect'] = fit_rect(sess['rect'], sess.get('points'))  # guest picture keeps its aspect inside the view
        new = [n for n in phone.runs() if n not in before]
        sess['run'] = new[0] if new else None  # else found again after Stop
        ev('running pid=%s first frame %s s, rect %s (%s), log %s' % (p['pid'], sess['first_frame_s'], sess['rect'],
                                                                      sess['rect_source'], sess['run']))
        t_view = clock()
        p0 = phone.probe(sess['run'] or '-')
        sess['viewer_uptime'] = p0['t'] if p0 else None
        play(phone, steps, sess, adir, t_view, deadline, sleep, clock, ev)
        p = phone.probe(sess['run'] or '-')
        sess['alive_end'] = bool(p and p['alive'])
        if sess['alive_end']:
            sess['alive_s'] = round(clock() - t_view, 1)
        sess['status_end'] = phone.status()
    except SessionKilled as e:
        sess['error'] = 'session killed (%s): someone took the phone' % e
        sess['killed'] = True
        ev('KILLED %s' % e)
    except GateError as e:
        sess['error'] = str(e)
        ev('ERROR %s' % e)
    except Exception as e:  # noqa: BLE001 still Stop and write the session
        sess['error'] = 'session error: %r' % e
        ev('ERROR %r' % e)
    finally:
        try:
            if sess.get('killed') and signal.getsignal(signal.SIGTERM) is _on_term:
                signal.signal(signal.SIGTERM, signal.SIG_IGN)
            if launched:
                sess['stopped'] = phone.stop()
                ev('stopped=%s' % sess['stopped'])
                if not sess.get('run'):
                    new = [n for n in phone.runs() if n not in before]
                    sess['run'] = new[0] if new else None
                if sess.get('run') and not sess.get('killed'):
                    sleep(1.0)  # the launcher appends the exit line after the guest is reaped
                    lp = os.path.join(adir, 'run.log')
                    if phone.pull_run(sess['run'], lp):
                        sess['log_path'] = lp
            if selected_cand:
                rc, out = (restore_fn or restore_base)()
                ev('restore base rc=%d %s' % (rc, out.strip()[-120:]))
        except Exception as e:  # noqa: BLE001
            ev('cleanup error %r' % e)
        sess['duration_s'] = round(clock() - t_start, 1)
        with open(os.path.join(adir, 'session.json'), 'w') as f:
            json.dump(sess, f, indent=1)
    return sess


DEFAULT_RECT = [0, 108, 1440, 2934]  # zeus SurfaceView (status bar above, presenter bar below), measured 2026-12-09


def play(phone, steps, sess, adir, t_view, deadline, sleep, clock, ev):
    run = sess.get('run') or '-'
    dead = 0
    for st in steps:
        if clock() > deadline - 40:
            ev('budget: remaining steps skipped from %r' % (st,))
            sess['truncated'] = True
            break
        k = st[0]
        if k == 'wait':
            sleep(min(float(st[1]), max(0.0, deadline - 40 - clock())))
            continue
        if k == 'until':
            sleep(max(0.0, min(t_view + float(st[1]) - clock(), deadline - 40 - clock())))
            continue
        p = None
        if k == 'shot':
            path = phone.shot(os.path.join(adir, 'shots', st[1] + '.png'))
            p = phone.probe(run)
            sess['shots'][st[1]] = {'path': path, 't': p['t'] if p else None, 'rel': round(clock() - t_view, 2)}
        elif k == 'inject':
            label = step_label(st)
            args = [x for x in st[2:] if not isinstance(x, str)]
            if st[1] == 'text':
                params = {'text': st[2]}
            elif st[1] == 'key':
                params = {'key': st[2]}
            elif st[1] == 'tap':
                params = {'x': float(args[0]), 'y': float(args[1])}
            elif st[1] in ('swipe', 'drag'):
                params = {'x1': float(args[0]), 'y1': float(args[1]), 'x2': float(args[2]), 'y2': float(args[3]),
                          'ms': int(args[4])}
            else:
                params = {}
            if not sess['inject_available']:
                if label and label not in sess['skipped_labels']:
                    sess['skipped_labels'].append(label)
                continue
            p0 = phone.probe(run)
            if p0 and not p0['alive']:
                p = p0
                ok, detail = False, 'guest not running'
            else:
                ok, detail = phone.inject(st[1], params)
                p = phone.probe(run)
            if not ok:
                ev('inject %s %s failed: %s' % (st[1], params, detail))
                if label and label not in sess['skipped_labels'] and detail != 'guest not running':
                    sess['skipped_labels'].append(label)
                    sess.setdefault('skip_reasons', {})[label] = detail
            elif p0 and p:
                t_end = max(p['t'], p0['t'] + params.get('ms', 300 if st[1] == 'back' else 0) / 1000.0)
                sess['marks'].append({'a': '%s:%s' % (st[1], params), 'label': label, 't0': p0['t'], 't': t_end,
                                      'alive': p['alive'], 'frames': p['frames'], 'host_rel': round(clock() - t_view, 2)})
        elif k == 'doomscroll':
            doomscroll(phone, float(st[1]), st[2] if len(st) > 2 else {}, sess, adir, t_view, deadline, sleep, clock, ev)
            continue
        elif k == 'if_color':
            shot = sess['shots'].get(st[1])
            frac = color_frac(guest_view(shot['path'], sess.get('rect'), 2), st[2], st[3], st[4]) \
                if shot and shot.get('path') else 0.0
            ev('if_color %s frac=%.3f (min %s) -> %s' % (st[1], frac, st[5], frac >= st[5]))
            if frac >= st[5]:
                play(phone, st[6], sess, adir, t_view, deadline, sleep, clock, ev)
            continue
        if p is not None:
            if p['alive']:
                dead = 0
                sess['alive_s'] = round(clock() - t_view, 1)
            else:
                dead += 1
            if dead >= 2:
                sess['died_during'] = ' '.join(str(x) for x in st[:3])
                ev('guest exited during %s' % sess['died_during'])
                path = phone.shot(os.path.join(adir, 'shots', 'exit.png'))
                sess['shots']['exit'] = {'path': path, 'rel': round(clock() - t_view, 2)}
                break


DOOM_DEFAULTS = {
    'pattern': 'feed',        # feed: flings + reading pauses; pager: one full-screen item per fling (Shorts)
    'x': [0.35, 0.65],        # finger x range (fractions of the guest window)
    'y_start': [0.70, 0.80],  # fling start (finger moves up: content scrolls down the feed)
    'dist': [0.30, 0.45],     # fling length
    'ms': [110, 190],         # fling duration: 0.3-0.45 of ~940 pt in 110-190 ms = ~1500-3800 pt/s
    'pause': [0.6, 2.2],      # between gestures
    'read_every': 5, 'read_pause': 3.0,
    'drag_pct': 15, 'drag_ms': [600, 900],   # slow drags (no fling)
    'back_pct': 10,           # short flings back up the feed
    'shot_every': 4, 'shot_after': 2.0,      # screenshot 2 s after every Nth fling (image-load / spinner checks)
}


def doom_plan(seed, seconds, params):
    """Deterministic gesture plan: [(kind, x1, y1, x2, y2, ms, pause_after, shot)] whose time adds up to
    about `seconds` (each gesture also costs ~1 s of device round trips, estimated here as 1.0 s)."""
    import random
    p = dict(DOOM_DEFAULTS)
    p.update(params)
    rng = random.Random(seed)
    out, t, i = [], 0.0, 0
    while t < seconds:
        i += 1
        x = round(rng.uniform(*p['x']), 3)
        if p['pattern'] == 'pager':
            y1 = round(rng.uniform(0.72, 0.80), 3)
            g = ('swipe', x, y1, x, round(y1 - rng.uniform(0.45, 0.55), 3), rng.randint(120, 180))
            pause = rng.uniform(*p.get('watch', [2.5, 5.0]))
        else:
            r = rng.uniform(0, 100)
            y1 = round(rng.uniform(*p['y_start']), 3)
            if r < p['back_pct']:
                y0 = round(rng.uniform(0.25, 0.35), 3)
                g = ('swipe', x, y0, x, round(y0 + rng.uniform(0.2, 0.3), 3), rng.randint(*p['ms']))
            elif r < p['back_pct'] + p['drag_pct']:
                g = ('drag', x, y1, x, round(y1 - 0.25, 3), rng.randint(*p['drag_ms']))
            else:
                g = ('swipe', x, y1, x, round(y1 - rng.uniform(*p['dist']), 3), rng.randint(*p['ms']))
            pause = p['read_pause'] if i % p['read_every'] == 0 else rng.uniform(*p['pause'])
        if p.get('reverse'):  # finger moves down: older content above (chat history)
            g = (g[0], g[1], round(1.0 - g[2], 3), g[3], round(1.0 - g[4], 3), g[5])
        shot = i % p['shot_every'] == 0
        if shot:
            pause = max(pause, p['shot_after'] + 1.5)
        out.append(g + (round(pause, 2), shot))
        t += g[5] / 1000.0 + pause + 1.0
    return out


def doomscroll(phone, seconds, params, sess, adir, t_view, deadline, sleep, clock, ev):
    """`seconds` of continuous injected scrolling (label 'doom'): flings at realistic velocity, slow drags,
    reading pauses, and a screenshot `shot_after` s after every Nth gesture ('doom-NNN')."""
    plan = doom_plan(sess['app'], seconds * 2, params)  # more than needed: the loop stops on time
    validate_steps([['inject', g[0], g[1], g[2], g[3], g[4], g[5], 'doom'] for g in plan], sess.get('account', False))
    shot_after = float(params.get('shot_after', DOOM_DEFAULTS['shot_after']))
    t_start = clock()
    sess['doom'] = {'target_s': seconds, 'planned': len(plan), 'done': 0, 'failed': 0, 'shots': []}
    offs = []
    for n, (kind, x1, y1, x2, y2, ms, pause, shot) in enumerate(plan, 1):
        if clock() > deadline - 40 or clock() - t_start >= seconds:
            if clock() > deadline - 40:
                sess['truncated'] = True
                ev('budget: doomscroll stopped after %d gestures' % (n - 1))
            break
        p0 = phone.probe()
        if p0 and not p0['alive']:
            sess['died_during'] = 'doomscroll gesture %d' % n
            ev('guest exited during doomscroll (gesture %d)' % n)
            path = phone.shot(os.path.join(adir, 'shots', 'exit.png'))
            sess['shots']['exit'] = {'path': path, 'rel': round(clock() - t_view, 2)}
            break
        ok, detail = phone.inject(kind, {'x1': x1, 'y1': y1, 'x2': x2, 'y2': y2, 'ms': ms})
        p = phone.probe()
        if not ok:
            sess['doom']['failed'] += 1
            if 'doom' not in sess['skipped_labels']:
                sess['skipped_labels'].append('doom')
                sess.setdefault('skip_reasons', {})['doom'] = detail
                ev('doomscroll inject failed: %s' % detail)
            if sess['doom']['failed'] >= 3 and not sess['doom']['done']:
                break
            continue
        sess['doom']['done'] += 1
        if p0 and p:
            t_end = max(p['t'], p0['t'] + ms / 1000.0)
            sess['marks'].append({'a': '%s:%s,%s->%s,%s/%dms' % (kind, x1, y1, x2, y2, ms), 'label': 'doom',
                                  't0': p0['t'], 't': t_end, 'alive': p['alive'], 'frames': p['frames'],
                                  'host_rel': round(clock() - t_view, 2)})
            if p.get('mono'):
                offs.append(p['t'] - p['mono'])
            sess['alive_s'] = round(clock() - t_view, 1)
        t_g = clock()
        if shot:
            sleep(max(0.0, shot_after - (clock() - t_g)))
            name = 'doom-%03d' % n
            path = phone.shot(os.path.join(adir, 'shots', name + '.png'))
            sess['shots'][name] = {'path': path, 'rel': round(clock() - t_view, 2), 'after_s': shot_after}
            sess['doom']['shots'].append(name)
        sleep(max(0.0, min(pause - (clock() - t_g), deadline - 40 - clock())))
    sess['doom']['scrolled_s'] = round(clock() - t_start, 1)
    if offs:
        sess['mono_offset'] = statistics.median(offs)  # uptime - CLOCK_MONOTONIC (s), for IWC1 latch_ns


def select_candidate(phone, digest):
    if not re.fullmatch(r'[0-9a-f]{64}', digest):
        return 2, 'bad digest'
    try:
        serial = phone.sui.dev('configured-serial', timeout=10).strip()
        if not re.fullmatch(r'[A-Za-z0-9._:-]+', serial):
            return 2, 'missing or invalid configured hardware serial'
        phone.sui.dev('verify-device', timeout=30)
        phone.sui.dev('push', os.path.join(MAIN, 'tools/dev-candidate-select.sh'), '.dev-select.sh', timeout=60)
    except subprocess.TimeoutExpired:
        return 124, 'push timed out'
    out = phone.root('sh /data/local/tmp/ioswine/.dev-select.sh %s %s; rm -f /data/local/tmp/ioswine/.dev-select.sh' % (digest, serial),
                     timeout=150)
    rc = 0 if re.search(r'^selected=', out, re.M) else (75 if 'deferred' in out else 1)
    return rc, out


def restore_base():
    try:
        p = subprocess.run(['timeout', '150', 'bash', os.path.join(MAIN, 'tools/dev-candidate.sh'), '--restore'], cwd=MAIN,
                           env=dict(os.environ, DEV_PREFER_TAILSCALE='1'), capture_output=True, text=True, timeout=160)
        return p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return 124, 'restore timed out'


# ============================================================================ orchestration (outside the lock)
def spawn_session(app, args, lock_wait):
    cmd = ['timeout', str(int(lock_wait + SESSION_LIMIT + 30)), 'flock', '-E', str(FLOCK_CONFLICT), '-w', str(int(lock_wait)),
           args.lock, 'timeout', '-k', '5', str(SESSION_LIMIT), sys.executable, '-B', os.path.abspath(__file__),
           '--session', app, '--label', args.label, '--config', args.config]
    if args.candidate:
        cmd += ['--candidate', args.candidate]
    if getattr(args, 'no_stop_orphans', False):
        cmd += ['--no-stop-orphans']
    log('queue %s (lock wait <= %ds)' % (app, lock_wait))
    return subprocess.run(cmd).returncode


def spawn_cleanup(app, args):
    cmd = ['timeout', '700', 'flock', '-E', str(FLOCK_CONFLICT), '-w', '600', args.lock, 'timeout', '-k', '5', '150',
           sys.executable, '-B', os.path.abspath(__file__), '--cleanup', app, '--label', args.label, '--config', args.config]
    if args.candidate:
        cmd += ['--candidate', args.candidate]
    return subprocess.run(cmd).returncode


def orchestrate(args, cfg, spawn=spawn_session, cleanup=spawn_cleanup, clock=time.time):
    outdir = os.path.join(OUTROOT, args.label)
    os.makedirs(outdir, exist_ok=True)
    apps = args.apps.split(',') if args.apps else cfg.get('suites', {}).get(getattr(args, 'suite', None) or 'gate', cfg['order'])
    for a in apps:
        if a not in cfg['apps']:
            raise SystemExit('unknown app %r (have: %s)' % (a, ', '.join(cfg['order'])))
    meta = {'candidate': args.candidate, 'apps': apps, 'started': datetime.datetime.now().isoformat(timespec='seconds'),
            'git': _git_head(), 'not_run': {}}
    t_end = clock() + args.total_budget
    stop_reason = None
    for app in apps:
        sp = os.path.join(outdir, app, 'session.json')
        if os.path.exists(sp):
            os.rename(sp, sp + '.prev')
        if stop_reason:
            meta['not_run'][app] = stop_reason
            continue
        if cfg['apps'][app].get('enabled', True) is False:
            meta['not_run'][app] = 'disabled: %s' % cfg['apps'][app].get('disabled_reason', 'enabled=false')
            continue
        remaining = t_end - clock()
        if remaining < SESSION_LIMIT + 60:
            meta['not_run'][app] = 'total budget exhausted'
            continue
        rc = spawn(app, args, min(args.lock_wait, remaining - SESSION_LIMIT - 30))
        if rc == FLOCK_CONFLICT:
            meta['not_run'][app] = 'phone lock not acquired within the wait'
            log('%s: lock wait expired' % app)
            continue
        if rc in (124, 137) or not os.path.exists(sp):
            log('%s: session rc=%d (killed by the %ds limit?): cleanup hold' % (app, rc, SESSION_LIMIT))
            meta['not_run'][app] = 'session rc=%d (no session.json)' % rc
            cleanup(app, args)
        if os.path.exists(sp):
            with open(sp) as f:
                sess = json.load(f)
            if sess.get('killed') and sess.get('stopped') is False:
                cleanup(app, args)
            if sess.get('blocked') == LOCKED_MSG:
                stop_reason = LOCKED_MSG
        rep = build_report(args.label, outdir, cfg, args.set, meta)
        write_report(rep, outdir)
        log('%s: %s %s' % (app, rep['apps'][app]['status'], rep['apps'][app].get('reason', '')))
    rep = build_report(args.label, outdir, cfg, args.set, meta)
    write_report(rep, outdir)
    with open(os.path.join(outdir, 'meta.json'), 'w') as f:
        json.dump(meta, f, indent=1)
    log('report: %s  overall: %s' % (os.path.join(outdir, 'report.md'), rep['overall']))
    return rep


def _git_head():
    try:
        return subprocess.run(['git', '-C', REPO, 'rev-parse', '--short', 'HEAD'], capture_output=True, text=True,
                              timeout=10).stdout.strip()
    except (OSError, subprocess.TimeoutExpired):
        return None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--label')
    ap.add_argument('--candidate', help='staged payload digest to select for each hold (restored afterwards)')
    ap.add_argument('--apps', help='comma list of config app keys (default: the suite)')
    ap.add_argument('--suite', default='gate', help="config suite: gate (default) or doom (2-min doomscroll sessions)")
    ap.add_argument('--set', action='append', default=[], metavar='APP.KEY=V', help='threshold override (APP may be *)')
    ap.add_argument('--config', default=CONFIG)
    ap.add_argument('--lock', default=LOCK)
    ap.add_argument('--lock-wait', type=int, default=1200, help='max wait per app for the phone lock (<= 1800)')
    ap.add_argument('--total-budget', type=int, default=4 * 3600, help='seconds for the whole gate')
    ap.add_argument('--no-stop-orphans', action='store_true',
                    help='report a leftover launcher guest as BLOCKED instead of stopping it')
    ap.add_argument('--evaluate', metavar='LABEL')
    ap.add_argument('--compare', nargs=2, metavar=('A', 'B'))
    ap.add_argument('--session', metavar='APP', help=argparse.SUPPRESS)
    ap.add_argument('--cleanup', metavar='APP', help=argparse.SUPPRESS)
    args = ap.parse_args(argv)
    args.lock_wait = min(args.lock_wait, 1800)
    cfg = load_config(args.config)
    if args.compare:
        text, regress = compare(*args.compare)
        out = os.path.join(OUTROOT, 'compare-%s-vs-%s.md' % tuple(os.path.basename(os.path.dirname(x)) if x.endswith('.json') else x
                                                                 for x in args.compare))
        os.makedirs(OUTROOT, exist_ok=True)
        with open(out, 'w') as f:
            f.write(text)
        print(text + '\n(written to %s)' % out)
        return 1 if regress else 0
    if args.evaluate:
        args.label = args.evaluate
    if not args.label or not re.fullmatch(r'[A-Za-z0-9_.-]+', args.label):
        ap.error('--label [A-Za-z0-9_.-]+ is required')
    outdir = os.path.join(OUTROOT, args.label)
    if args.session:
        signal.signal(signal.SIGTERM, _on_term)
        sess = run_session(args.session, args.label, outdir, cfg, Phone(sui), candidate=args.candidate,
                           stop_orphans=not args.no_stop_orphans)
        return 0 if not sess.get('error') else 3
    if args.cleanup:
        ph = Phone(sui)
        ph.install()
        who = ph.who()
        ok = True
        if who and orphan_names(who, min_age=0):  # only a launcher guest (ours, left by a killed session)
            ok = ph.stop()
        if args.candidate:
            restore_base()
        log('cleanup %s: guest=%s stopped=%s' % (args.cleanup, who or '-', ok))
        return 0
    if args.evaluate:
        meta = {}
        mp = os.path.join(outdir, 'meta.json')
        if os.path.exists(mp):
            with open(mp) as f:
                meta = json.load(f)
        if not meta.get('apps'):  # run still in progress (meta.json is written at the end): what has evidence
            meta['apps'] = [a for a in cfg['apps'] if os.path.exists(os.path.join(outdir, a, 'session.json'))]
        rep = build_report(args.evaluate, outdir, cfg, args.set, meta)
        write_report(rep, outdir)
        print('%s: %s' % (os.path.join(outdir, 'report.md'), rep['overall']))
        return 0
    rep = orchestrate(args, cfg)
    return 0 if rep['overall'] == 'PASS' else 1


if __name__ == '__main__':
    sys.exit(main())
