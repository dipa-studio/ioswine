#!/usr/bin/env python3
"""Cold-start breakdown for runs captured by tools/coldstart/session.py.

  python3 tools/coldstart/report.py DIR [DIR...]      # one run dir per app/rep
  python3 tools/coldstart/report.py --table DIR...    # one summary row per run

All times are ms after the LAUNCH broadcast (tap_after_rt_ns, when `am broadcast`
returned). [launch-timing] marks are CLOCK_REALTIME; guest [boot-timing] marks are
CLOCK_MONOTONIC and [ca-prof] t_ms is CLOCK_BOOTTIME; the /proc/timer_list base
offsets recorded at the tap convert both to realtime.
"""
import re, sys
from pathlib import Path


def load(d):
    d = Path(d)
    logs = sorted(d.glob('run-*.log'))
    if not logs:
        return None
    text = logs[-1].read_text(errors='replace')
    tap = dict(re.findall(r'(\w+)=(\d+)', (d / 'tap.txt').read_text()))
    offs = [int(x) for x in re.findall(r'offset:\s+(\d+)', (d / 'offsets.txt').read_text())]
    m = re.search(r'clock-offsets-ns ([\d ]+)', text)
    if m:
        offs = [int(x) for x in m.group(1).split()]
    real_off, boot_off = offs[1], offs[2]
    t0 = int(tap['tap_after_rt_ns'])
    ev = []  # (ms, kind, name, extra)

    def mono(ns):
        return (ns + real_off - t0) / 1e6

    for m in re.finditer(r'\[launch-timing\] clock=CLOCK_REALTIME event=(\w+) rt_ns=(\d+)', text):
        ev.append(((int(m.group(2)) - t0) / 1e6, 'launch', m.group(1), ''))
    for m in re.finditer(r'\[boot-timing\] clock=CLOCK_MONOTONIC now_ns=(\d+) elapsed_ns=\d+ completed=(\S+) duration_ns=(\d+) entering=(\S+)', text):
        ev.append((mono(int(m.group(1))), 'loader', 'enter_' + m.group(4), f'{m.group(2)}={int(m.group(3))/1e6:.1f}ms'))
    for m in re.finditer(r'\[boot-timing\] clock=CLOCK_MONOTONIC tid=(\d+) event=(\w+)[^\n]*?now_ns=(\d+)([^\n]*)', text):
        ev.append((mono(int(m.group(3))), 'guest', m.group(2), m.group(4).strip()))
    frames = []
    for m in re.finditer(r'\[ca-prof\] t_ms=(\d+) frame=(\d+) [^\n]*?total_us=(\d+) nodes=(\d+) draws=(\d+)[^\n]*?uploads=(\d+)', text):
        t = (int(m.group(1)) * 1e6 - boot_off + real_off - t0) / 1e6
        frames.append((t, int(m.group(2)), int(m.group(3)), int(m.group(4)), int(m.group(5)), int(m.group(6))))
    return {'dir': d, 'log': logs[-1], 'events': sorted(ev), 'frames': frames, 'text': text,
            'shots': sorted((int(k[5:]), (int(v) - t0) / 1e6) for k, v in tap.items() if k.startswith('shot-'))}


def first(r, kind, name):
    for t, k, n, _ in r['events']:
        if k == kind and n == name:
            return t
    return None


def usable(r, settle_ms=1500):
    """First frame after which the scene node count stays within 85% of the
    max seen in the first 12 s: a proxy for the first complete screen."""
    fr = [f for f in r['frames'] if f[0] < 12000]
    if not fr:
        return None
    peak = max(f[3] for f in fr)
    for f in fr:
        if f[3] >= 0.6 * peak:
            return f[0]
    return None


def detail(r):
    print(f"== {r['dir']}  ({r['log'].name})")
    prev = 0.0
    for t, k, n, x in r['events']:
        print(f'  {t:9.1f} ms (+{t - prev:7.1f})  {k:6s} {n:28s} {x}')
        prev = t
    print('  frames (t_ms frame total_us nodes draws uploads), first 25:')
    for f in r['frames'][:25]:
        print(f'  {f[0]:9.1f} #{f[1]:<4d} {f[2]/1000:7.1f}ms nodes={f[3]:<4d} draws={f[4]:<4d} up={f[5]}')
    print('  shots:', ', '.join(f'{k}ms@{v:.0f}' for k, v in r['shots']))


def row(r):
    g = lambda k, n: first(r, k, n)
    cols = {
        'entry': g('launch', 'launch_entry'),
        'verified': g('launch', 'verify_done'),
        'log': g('launch', 'log_started') or g('loader', 'enter_loader_setup'),
        'gate': g('launch', 'gate_released'),
        'cache_done': g('loader', 'enter_prepare_images_bind'),
        'wait_sup': g('loader', 'enter_wait_supervisor'),
        'helper_rdy': g('launch', 'helper_ready'),
        'trust_rdy': g('launch', 'trustd_ready'),
        'main': g('loader', 'enter_app_main_handoff'),
        'win': g('guest', 'first_renderable_windows'),
        'present': g('guest', 'first_presented_frame') or (r['frames'][0][0] if r['frames'] else None),
        'usable': usable(r),
    }
    return cols


def table(rs):
    keys = list(row(rs[0]).keys())
    print('run'.ljust(22) + ''.join(k.rjust(11) for k in keys))
    for r in rs:
        c = row(r)
        print(r['dir'].name[:22].ljust(22) + ''.join(('%11.0f' % c[k]) if c[k] is not None else '          -' for k in keys))


def main():
    args = sys.argv[1:]
    tab = args and args[0] == '--table'
    if tab:
        args = args[1:]
    rs = [r for r in (load(a) for a in args) if r]
    if tab:
        table(rs)
    else:
        for r in rs:
            detail(r)


if __name__ == '__main__':
    main()
