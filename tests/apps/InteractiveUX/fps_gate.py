#!/usr/bin/env python3
"""Gate 3: Real Interactive Scanout GPU FPS & Per-Stage Profiler Analyzer.

Parses real zeus scanout logs (last-run.log / helper.log / guest.log),
metal-helper [iwm-prof] stage lines, and InteractiveUX action.log windows
to compute active-window FPS, latch cadence percentiles, per-stage GPU
helper latency, stability counters, bottleneck attribution, and a structured
PASS/FAIL Gate 3 verdict.

Usage:
  python3 tests/apps/InteractiveUX/fps_gate.py --verify-log path/to/last-run.log
  python3 tests/apps/InteractiveUX/fps_gate.py --verify-dir path/to/run_dir
"""
from __future__ import annotations

import argparse
import json
import math
import re
import sys
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable

RE_IWC1_COMPLETE = re.compile(
    r'IWC1 complete generation=(\d+) frame=(\d+) released=(\d+) '
    r'latch_ns=(-?\d+) present_fence=(true|false)'
)
RE_AHB_SUBMITTED = re.compile(
    r'AHB submitted frame=(\d+) draws=(\d+) cpu_readback=(true|false) acquire_fd=(true|false)'
)
RE_IWM2_LAYER = re.compile(
    r'IWM2 layer frame=(\d+) draws=(\d+) output=(\d+) pixel_readback=(true|false) '
    r'vibrant=(\d+) scene_commands=([0-9a-fA-F]+)'
)
RE_IWM_PROF = re.compile(
    r'\[iwm-prof\] frame=(\d+) uploads=(\d+) upload_us=(\d+) '
    r'decode_us=(\d+) acquire_us=(\d+) submit_us=(\d+) total_us=(\d+)'
)
RE_DECLINE = re.compile(r'\[ca-layers\] declined reason=([^\s]+)(?: layer=([^\s]+))?')
RE_BROKEN = re.compile(r'Broken pipe|Connection reset')
RE_VULKAN_DEVICE = re.compile(r'IWM1 device:')
RE_AHB_NEGOTIATED = re.compile(r'IWM2 AHB negotiated:')
RE_CRASH = re.compile(r'\[lsk CRASH\]|Terminating app')
RE_ACTION_SWIPE = re.compile(
    r'\[(\d+(?:\.\d+)?)\]\s+swipe\s+(-?\d+)\s+(-?\d+)\s+(-?\d+)\s+(-?\d+)\s+(\d+)'
)
RE_ACTION_TAP = re.compile(r'\[(\d+(?:\.\d+)?)\]\s+tap\s+(-?\d+)\s+(-?\d+)')


@dataclass(frozen=True)
class Thresholds:
    min_active_fps: float = 50.0
    max_p50_ms: float = 20.0
    max_p95_ms: float = 50.0
    max_broken_pipe: int = 0
    max_vulkan_reinits: int = 0
    max_crashes: int = 0
    idle_gap_ms: float = 250.0
    sampled_active_ms: float = 100.0
    swipe_tail_s: float = 1.0
    tap_tail_s: float = 0.8


@dataclass(frozen=True)
class LatchInterval:
    generation: int
    from_frame: int
    to_frame: int
    delta_frames: int
    start_s: float
    end_s: float
    dt_ms: float
    ms_per_frame: float


@dataclass(frozen=True)
class StageSample:
    frame: int
    uploads: int
    upload_us: int
    decode_us: int
    acquire_us: int
    submit_us: int
    total_us: int


def percentile(values: list[float], pct: float) -> float | None:
    if not values:
        return None
    ordered = sorted(values)
    if len(ordered) == 1:
        return round(ordered[0], 3)
    pos = (len(ordered) - 1) * (pct / 100.0)
    lo = math.floor(pos)
    hi = math.ceil(pos)
    if lo == hi:
        return round(ordered[lo], 3)
    frac = pos - lo
    return round(ordered[lo] * (1.0 - frac) + ordered[hi] * frac, 3)


def summarize_ms(values: list[float], include_p99: bool = False) -> dict:
    if not values:
        out = {'p50': None, 'p95': None, 'max': None, 'mean': None}
        if include_p99:
            out['p99'] = None
        return out
    out = {
        'p50': percentile(values, 50.0),
        'p95': percentile(values, 95.0),
        'max': round(max(values), 3),
        'mean': round(sum(values) / len(values), 3),
    }
    if include_p99:
        out['p99'] = percentile(values, 99.0)
    return out


def parse_action_windows(
    lines: Iterable[str],
    swipe_tail_s: float = 1.0,
    tap_tail_s: float = 0.8,
) -> list[tuple[float, float]]:
    raw: list[tuple[float, float]] = []
    for line in lines:
        m = RE_ACTION_SWIPE.search(line)
        if m:
            ts = float(m.group(1))
            dur_s = int(m.group(6)) / 1000.0
            raw.append((ts, ts + dur_s + swipe_tail_s))
            continue
        m = RE_ACTION_TAP.search(line)
        if m:
            ts = float(m.group(1))
            raw.append((ts, ts + tap_tail_s))
    if not raw:
        return []
    raw.sort()
    merged: list[tuple[float, float]] = [raw[0]]
    for start, end in raw[1:]:
        prev_start, prev_end = merged[-1]
        if start <= prev_end:
            merged[-1] = (prev_start, max(prev_end, end))
        else:
            merged.append((start, end))
    return merged


def _overlaps_any(start_s: float, end_s: float, windows: list[tuple[float, float]]) -> bool:
    for w_start, w_end in windows:
        if end_s >= w_start and start_s <= w_end:
            return True
    return False


def _attribute_bottleneck(
    passed_timing: bool,
    stability_ok: bool,
    latch_p50_ms: float | None,
    stage_stats: dict,
    frames_profiled: int,
) -> str:
    if passed_timing and stability_ok:
        return 'none'
    if not stability_ok and (latch_p50_ms is None or frames_profiled == 0):
        return 'helper_instability'
    if frames_profiled == 0:
        return 'unprofiled_frame_time'

    upload_p50 = stage_stats['upload']['p50'] or 0.0
    decode_p50 = stage_stats['decode']['p50'] or 0.0
    acquire_p50 = stage_stats['acquire']['p50'] or 0.0
    submit_p50 = stage_stats['submit']['p50'] or 0.0
    total_submit_p50 = stage_stats['total_submit']['p50'] or 0.0

    candidates: dict[str, float] = {
        'texture_upload': upload_p50,
        'scene_decode': decode_p50,
        'acquire_wait': acquire_p50,
        'vulkan_submit': submit_p50,
    }
    if latch_p50_ms is not None:
        helper_total = upload_p50 + total_submit_p50
        guest_est = max(0.0, latch_p50_ms - helper_total)
        candidates['guest_capture'] = guest_est

    best = max(candidates.items(), key=lambda kv: kv[1])
    if best[1] <= 0.0:
        return 'helper_instability' if not stability_ok else 'none'
    return best[0]


def analyze_lines(
    log_lines: Iterable[str],
    action_lines: Iterable[str] | None = None,
    thresholds: Thresholds = Thresholds(),
) -> dict:
    latches_by_gen: dict[int, dict[int, int]] = defaultdict(dict)
    stage_samples: list[StageSample] = []
    ahb_submitted_count = 0
    iwm2_layer_count = 0
    iwm2_scanout_count = 0
    max_draws = 0
    broken_pipe = 0
    vulkan_device_inits = 0
    ahb_negotiated_inits = 0
    crashes = 0
    declines: dict[str, int] = {}

    for raw in log_lines:
        line = raw.replace('\0', '').rstrip('\r\n')
        if not line:
            continue

        m = RE_IWC1_COMPLETE.search(line)
        if m:
            gen, frame, _released, latch_ns = (
                int(m.group(1)),
                int(m.group(2)),
                int(m.group(3)),
                int(m.group(4)),
            )
            if gen > 0 and frame > 0 and latch_ns > 0 and frame not in latches_by_gen[gen]:
                latches_by_gen[gen][frame] = latch_ns
            continue

        m = RE_IWM_PROF.search(line)
        if m:
            stage_samples.append(
                StageSample(
                    frame=int(m.group(1)),
                    uploads=int(m.group(2)),
                    upload_us=int(m.group(3)),
                    decode_us=int(m.group(4)),
                    acquire_us=int(m.group(5)),
                    submit_us=int(m.group(6)),
                    total_us=int(m.group(7)),
                )
            )
            continue

        m = RE_AHB_SUBMITTED.search(line)
        if m:
            ahb_submitted_count += 1
            max_draws = max(max_draws, int(m.group(2)))
            continue

        m = RE_IWM2_LAYER.search(line)
        if m:
            iwm2_layer_count += 1
            max_draws = max(max_draws, int(m.group(2)))
            if int(m.group(3)) == 1:
                iwm2_scanout_count += 1
            continue

        if RE_BROKEN.search(line):
            broken_pipe += 1
        if RE_VULKAN_DEVICE.search(line):
            vulkan_device_inits += 1
        if RE_AHB_NEGOTIATED.search(line):
            ahb_negotiated_inits += 1
        if RE_CRASH.search(line):
            crashes += 1
        m = RE_DECLINE.search(line)
        if m:
            key = f'{m.group(1)}({m.group(2) or "?"})'
            declines[key] = declines.get(key, 0) + 1

    intervals: list[LatchInterval] = []
    for gen, frame_map in latches_by_gen.items():
        ordered = sorted(frame_map.items())
        for (f1, t1), (f2, t2) in zip(ordered, ordered[1:]):
            if t2 <= t1 or f2 <= f1:
                continue
            delta_frames = f2 - f1
            dt_ms = (t2 - t1) / 1e6
            intervals.append(
                LatchInterval(
                    generation=gen,
                    from_frame=f1,
                    to_frame=f2,
                    delta_frames=delta_frames,
                    start_s=t1 / 1e9,
                    end_s=t2 / 1e9,
                    dt_ms=dt_ms,
                    ms_per_frame=dt_ms / delta_frames,
                )
            )

    action_windows = (
        parse_action_windows(
            action_lines,
            swipe_tail_s=thresholds.swipe_tail_s,
            tap_tail_s=thresholds.tap_tail_s,
        )
        if action_lines is not None
        else []
    )

    if action_windows:
        active_source = 'action_log'
        active_intervals = [
            iv
            for iv in intervals
            if _overlaps_any(iv.start_s, iv.end_s, action_windows)
            and (iv.delta_frames > 1 or iv.dt_ms <= thresholds.idle_gap_ms)
        ]
    else:
        active_source = 'auto_burst'
        active_intervals = [
            iv
            for iv in intervals
            if (iv.delta_frames == 1 and iv.dt_ms <= thresholds.idle_gap_ms)
            or (iv.delta_frames > 1 and iv.ms_per_frame <= thresholds.sampled_active_ms)
        ]

    if not active_intervals and intervals:
        active_source = 'fallback_all'
        active_intervals = list(intervals)

    per_frame_count = sum(1 for iv in active_intervals if iv.delta_frames == 1)
    if not active_intervals:
        sampling_mode = 'none'
    elif per_frame_count == len(active_intervals):
        sampling_mode = 'per_frame'
    elif per_frame_count == 0:
        sampling_mode = 'sampled'
    else:
        sampling_mode = 'mixed'

    active_total_frames = sum(iv.delta_frames for iv in active_intervals)
    active_total_ms = sum(iv.dt_ms for iv in active_intervals)
    active_fps = (
        round(1000.0 * active_total_frames / active_total_ms, 2)
        if active_total_ms > 0
        else None
    )
    active_frame_times = [iv.ms_per_frame for iv in active_intervals]
    latch_ms = summarize_ms(active_frame_times, include_p99=True)

    overall_total_frames = sum(iv.delta_frames for iv in intervals)
    overall_total_ms = sum(iv.dt_ms for iv in intervals)
    overall_fps = (
        round(1000.0 * overall_total_frames / overall_total_ms, 2)
        if overall_total_ms > 0
        else None
    )

    jank_over_25ms = sum(1 for iv in active_intervals if iv.ms_per_frame > 25.0)
    jank_over_50ms = sum(1 for iv in active_intervals if iv.ms_per_frame > 50.0)

    stages_ms = {
        'upload': summarize_ms([s.upload_us / 1000.0 for s in stage_samples]),
        'decode': summarize_ms([s.decode_us / 1000.0 for s in stage_samples]),
        'acquire': summarize_ms([s.acquire_us / 1000.0 for s in stage_samples]),
        'submit': summarize_ms([s.submit_us / 1000.0 for s in stage_samples]),
        'total_submit': summarize_ms([s.total_us / 1000.0 for s in stage_samples]),
    }

    vulkan_inits = vulkan_device_inits if vulkan_device_inits > 0 else ahb_negotiated_inits
    vulkan_reinits = max(0, vulkan_inits - 1)
    declines_total = sum(declines.values())

    has_latches = len(active_intervals) > 0
    active_cadence_ok = bool(
        has_latches
        and (
            (active_fps is not None and active_fps >= thresholds.min_active_fps)
            or (latch_ms['p50'] is not None and latch_ms['p50'] <= thresholds.max_p50_ms)
        )
    )
    p95_latch_ok = bool(
        has_latches
        and latch_ms['p95'] is not None
        and latch_ms['p95'] <= thresholds.max_p95_ms
    )
    zero_broken_pipe = broken_pipe <= thresholds.max_broken_pipe
    zero_vulkan_reinits = vulkan_reinits <= thresholds.max_vulkan_reinits
    zero_crashes = crashes <= thresholds.max_crashes

    checks = {
        'has_latch_samples': has_latches,
        'active_cadence_ok': active_cadence_ok,
        'p95_latch_ok': p95_latch_ok,
        'zero_broken_pipe': zero_broken_pipe,
        'zero_vulkan_reinits': zero_vulkan_reinits,
        'zero_crashes': zero_crashes,
    }
    passed = all(checks.values())
    passed_timing = has_latches and active_cadence_ok and p95_latch_ok
    stability_ok = zero_broken_pipe and zero_vulkan_reinits and zero_crashes

    reasons: list[str] = []
    if not has_latches:
        reasons.append('no IWC1 latch intervals found')
    else:
        if not active_cadence_ok:
            reasons.append(
                f'active_fps={active_fps} < {thresholds.min_active_fps} and '
                f'latch p50={latch_ms["p50"]}ms > {thresholds.max_p50_ms}ms'
            )
        if not p95_latch_ok:
            reasons.append(f'latch p95={latch_ms["p95"]}ms > {thresholds.max_p95_ms}ms')
    if not zero_broken_pipe:
        reasons.append(f'broken_pipe={broken_pipe} > {thresholds.max_broken_pipe}')
    if not zero_vulkan_reinits:
        reasons.append(f'vulkan_reinits={vulkan_reinits} > {thresholds.max_vulkan_reinits}')
    if not zero_crashes:
        reasons.append(f'crashes={crashes} > {thresholds.max_crashes}')

    bottleneck = _attribute_bottleneck(
        passed_timing=passed_timing,
        stability_ok=stability_ok,
        latch_p50_ms=latch_ms['p50'],
        stage_stats=stages_ms,
        frames_profiled=len(stage_samples),
    )

    return {
        'gate': 'gate3_scanout_fps',
        'verdict': 'PASS' if passed else 'FAIL',
        'passed': passed,
        'bottleneck': bottleneck,
        'reasons': reasons,
        'checks': checks,
        'thresholds': {
            'min_active_fps': thresholds.min_active_fps,
            'max_p50_ms': thresholds.max_p50_ms,
            'max_p95_ms': thresholds.max_p95_ms,
            'max_broken_pipe': thresholds.max_broken_pipe,
            'max_vulkan_reinits': thresholds.max_vulkan_reinits,
            'max_crashes': thresholds.max_crashes,
            'idle_gap_ms': thresholds.idle_gap_ms,
        },
        'active_window': {
            'source': active_source,
            'action_windows': len(action_windows),
            'sampling_mode': sampling_mode,
            'intervals': len(active_intervals),
            'frames': active_total_frames,
            'duration_ms': round(active_total_ms, 3),
            'active_fps': active_fps,
            'latch_ms': latch_ms,
            'jank_over_25ms': jank_over_25ms,
            'jank_over_50ms': jank_over_50ms,
        },
        'overall': {
            'generations': len(latches_by_gen),
            'intervals': len(intervals),
            'frames': overall_total_frames,
            'duration_ms': round(overall_total_ms, 3),
            'fps': overall_fps,
            'ahb_submitted_lines': ahb_submitted_count,
            'iwm2_layer_lines': iwm2_layer_count,
            'iwm2_scanout_lines': iwm2_scanout_count,
            'max_draws': max_draws,
        },
        'metal_helper_stages': {
            'frames_profiled': len(stage_samples),
            'total_uploads': sum(s.uploads for s in stage_samples),
            'ms': stages_ms,
        },
        'stability': {
            'broken_pipe': broken_pipe,
            'vulkan_inits': vulkan_inits,
            'vulkan_reinits': vulkan_reinits,
            'declines_total': declines_total,
            'declines': declines,
            'crashes': crashes,
        },
    }


def _read_lines(path: Path) -> list[str]:
    return path.read_bytes().replace(b'\0', b'').decode(errors='replace').splitlines()


def analyze_files(
    log_paths: list[Path],
    action_log: Path | None = None,
    thresholds: Thresholds = Thresholds(),
) -> dict:
    lines: list[str] = []
    for path in log_paths:
        lines.extend(_read_lines(path))
    action_lines = _read_lines(action_log) if action_log and action_log.is_file() else None
    report = analyze_lines(lines, action_lines=action_lines, thresholds=thresholds)
    report['inputs'] = {
        'logs': [str(p) for p in log_paths],
        'action_log': str(action_log) if action_log and action_log.is_file() else None,
    }
    return report


def analyze_dir(run_dir: Path, thresholds: Thresholds = Thresholds()) -> dict:
    candidates = [
        run_dir / name
        for name in ('last-run.log', 'helper.log', 'guest.log')
        if (run_dir / name).is_file()
    ]
    action_log = run_dir / 'action.log'
    return analyze_files(
        candidates,
        action_log=action_log if action_log.is_file() else None,
        thresholds=thresholds,
    )


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        '--verify-log',
        type=Path,
        action='append',
        default=[],
        help='Log file to analyze (repeatable; e.g. last-run.log, helper.log, guest.log)',
    )
    ap.add_argument(
        '--verify-dir',
        type=Path,
        help='Run directory containing helper.log / guest.log / last-run.log and optional action.log',
    )
    ap.add_argument('--action-log', type=Path, help='Optional InteractiveUX action.log for active windows')
    ap.add_argument('--json-out', type=Path, help='Write JSON report to this path')
    ap.add_argument('--min-active-fps', type=float, default=50.0)
    ap.add_argument('--max-p50-ms', type=float, default=20.0)
    ap.add_argument('--max-p95-ms', type=float, default=50.0)
    ap.add_argument('--max-broken-pipe', type=int, default=0)
    ap.add_argument('--max-vulkan-reinits', type=int, default=0)
    ap.add_argument('--max-crashes', type=int, default=0)
    ap.add_argument('--idle-gap-ms', type=float, default=250.0)
    args = ap.parse_args(argv)

    thresholds = Thresholds(
        min_active_fps=args.min_active_fps,
        max_p50_ms=args.max_p50_ms,
        max_p95_ms=args.max_p95_ms,
        max_broken_pipe=args.max_broken_pipe,
        max_vulkan_reinits=args.max_vulkan_reinits,
        max_crashes=args.max_crashes,
        idle_gap_ms=args.idle_gap_ms,
    )

    if args.verify_dir:
        if not args.verify_dir.is_dir():
            print(f'ERROR: not a directory: {args.verify_dir}', file=sys.stderr)
            return 2
        report = analyze_dir(args.verify_dir, thresholds=thresholds)
    elif args.verify_log:
        missing = [p for p in args.verify_log if not p.is_file()]
        if missing:
            print(f'ERROR: missing log file(s): {", ".join(map(str, missing))}', file=sys.stderr)
            return 2
        report = analyze_files(args.verify_log, action_log=args.action_log, thresholds=thresholds)
    else:
        ap.error('provide --verify-log or --verify-dir')

    rendered = json.dumps(report, indent=2) + '\n'
    if args.json_out:
        args.json_out.write_text(rendered)
    sys.stdout.write(rendered)
    return 0 if report['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
