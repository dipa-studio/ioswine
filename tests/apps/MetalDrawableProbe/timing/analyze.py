"""Join a single renderer's app content, actual SurfaceFrames and SF DisplayFrames."""
import argparse
import bisect
import csv
from decimal import Decimal
import io
import json
import math
from pathlib import Path
import re
import statistics
import subprocess
import sys

HERE = Path(__file__).resolve().parent
NS = 10**9
PRESENT = {'Early Present', 'On-time Present', 'Late Present'}
VIRTUAL_DISPLAY_PRESENT = PRESENT | {'Unspecified Present'}
# Static Perfetto v56 config lints from pre-fix DISCARD/no-flush recordings.
# Physical traces always fail closed on them; private-virtual surfaces them
# only when actual buffer/ftrace loss counters are all zero.
LEGACY_CONFIG_WARNS = {'config_write_into_file_discard', 'config_write_into_file_no_flush'}
AHB_OFFER = re.compile(r'^IWM2 AHB negotiated: guest=(\d+) RGBA8 (\d+x\d+) stride=(\d+) buffers=([23])(?: credits=([12]))?$', re.M)
READY = re.compile(r'^private timing ready run=([A-Za-z0-9-]+) display=(\d+) stack=(\d+) owner=(\d+) guest=(\d+) mode=(\d+) '
                   r'size=(\d+x\d+) requested_hz=60\.000 mode_hz=([0-9.]+) boot_ns=(\d+)$', re.M)
BOUND = re.compile(r'^private timing bound generation=([0-9a-f]{16}) boot_ns=(\d+)$', re.M)

# Only this completely accounted-for prefix can precede a private recording:
# one blank frame, then COMPLETE for both the frame and the DRAIN that released
# it, all before the new device session. No arbitrary search for a good suffix.
EMPTY_STARTUP = re.compile(
    r'\AIWM1 listening: [^\n]+\n'
    r'(?P<session>direct Android Vulkan HAL vk0: [^\n]+\nIWM1 device: [^\n]+\nIWM2 AHB negotiated: [^\n]+\n)'
    r'AHB submitted frame=1 draws=0 cpu_readback=false acquire_fd=(?:true|false)\n'
    r'IWM2 layer frame=1 draws=0 output=1 pixel_readback=false vibrant=0 scene_commands=[0-9a-f]{16}\n'
    r'IWC1 complete generation=(?P<gen>[1-9]\d*) frame=1 released=0 latch_ns=[1-9]\d* present_fence=(?:true|false)\n'
    r'IWC1 complete generation=(?P=gen) frame=0 released=1 latch_ns=[1-9]\d* present_fence=(?:true|false)\n'
    r'(?=(?P=session))')  # same HAL, hardware, guest, dimensions, stride and credits


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def layer_generation(layer):
    match = re.fullmatch(r'(?:TX - )?ioswine-metal-([0-9a-f]{16})(?:#[0-9]+)?', layer)
    require(match and int(match[1], 16) != 0, 'not the IWC1 READY generation layer')
    return match[1]


def private_helper_session(text, generation):
    offers = text.count('IWM2 AHB negotiated:')
    if offers < 2:
        return text
    blank = EMPTY_STARTUP.match(text)
    require(offers == 2 and blank, 'AHB renegotiation without exactly one drained blank startup frame')
    previous = int(blank['gen'])
    require(previous < 2**64 and previous != int(generation, 16), 'invalid or reused startup generation')
    return text[blank.end():]


def private_receiver(display_log, run, size):
    ready = READY.findall(display_log)
    bound = BOUND.findall(display_log)
    require(len(ready) <= 1 and len(bound) <= 1, 'receiver restarted or rebound')
    if not ready:
        return None
    session, display, stack, owner, guest, mode, got_size, hz, boot = ready[0]
    require(session == run and all(int(v) > 0 for v in (display, stack, owner, guest, mode, boot)) and owner != guest and
            got_size == size and 59.75 < float(hz) < 60.25, 'invalid virtual display, mode, owner or guest')
    if not bound:
        return None
    gen, bound_boot = bound[0]
    require(int(gen, 16) and int(bound_boot) >= int(boot), 'invalid receiver generation/time')
    return dict(run=run, scope='private-virtual', guest_pid=int(guest), pid=int(owner), display_id=int(display),
                stack=int(stack), mode_id=int(mode), mode_hz=float(hz), size=size, generation=gen,
                ready_boot_ns=int(boot), bound_boot_ns=int(bound_boot))


def private_window(display_log, meta):
    receiver = private_receiver(display_log, meta['run'], meta['size'])
    generation = layer_generation(meta['layer'])
    require(receiver and receiver['generation'] == generation and
            all(receiver[k] == meta[k] for k in ('scope', 'display_id', 'pid')), 'missing or replaced receiver binding')
    stopped = re.findall(rf'^private timing stopped display={meta["display_id"]} owner={meta["pid"]} acquisitions=[1-9]\d* '
                         rf'generation={generation} boot_ns=(\d+)$', display_log, re.M)
    require(len(stopped) == 1, 'private receiver did not stop on the bound generation')
    start = meta['start_boot_ns']
    require(receiver['bound_boot_ns'] < start and start + meta['seconds'] * NS <= int(stopped[0]),
            'live receiver generation does not bracket the fixed recording window')
    return receiver


def evidence(path, run, source):
    return receipt_evidence(path.read_text(errors='replace'), run, source)


def receipt_evidence(text, run, source):
    """Read actual guest and helper receipts, not a user-provided GPU on/off switch."""
    if source == 'IWSCENE':
        require(text.splitlines().count(f'IWCLASSIC/{run}/toolbar/solarium-off/snapshot-off/carender-off') == 1,
                'missing classic toolbar guest run header')
        require(not re.search(r'\[(?:snapshot|carender)\] frame |ClassicToolbarProbe: STOP', text),
                'guest used CPU fallback or stopped')
    else:
        identities = re.findall(r'^IWM[12] device: (.+)$', text, re.M)
        require(len(identities) == 1 and re.search('adreno|turnip', identities[0], re.I)
                and 'Vulkan ' in identities[0] and not re.search('llvmpipe|swiftshader|lavapipe|cpu', identities[0], re.I),
                'missing hardware Vulkan identity in same-run helper log')
    receipts = {}
    generations = set()
    for line in text.splitlines():
        if not line.startswith(source + '/'):
            continue
        fields = line.split('/')
        require(fields[1] == run, f'{source}: mixed runs')
        seq, content = map(int, fields[-2:])
        require(seq > 0 and content > 0, f'{source}: invalid sequence/content')
        if source == 'IWSCENE':
            require(len(fields) == 4 and seq not in receipts, 'invalid/repeated guest receipt')
            receipts[seq] = content
        else:
            require(len(fields) == 6, 'missing IWC1 generation/frame in Vulkan receipt')
            gen, frame = fields[2], int(fields[3])
            require(re.fullmatch(r'[0-9a-f]{16}', gen) and int(gen, 16) and 0 < frame < 2**64
                    and (gen, frame) not in receipts, 'invalid/repeated IWC1 frame')
            generations.add(gen)
            receipts[gen, frame] = (seq, content)
    require(len(generations) <= 1, 'IWC1 reconnected or changed surfaces')
    require(receipts, f'no {source} receipts')
    return receipts


def trace_rows(tool, trace, meta):
    def literal(s):
        return "'" + s.replace("'", "''") + "'"
    require(re.fullmatch(r'[A-Za-z0-9-]{1,16}', meta['run']), 'invalid run ID')
    sql = (HERE / 'timeline.sql').read_text().format(pid=int(meta['pid']), sf_pid=int(meta['sf_pid']),
             layer=literal(meta['layer']), marker=literal('IWBUF/' + layer_generation(meta['layer']) + '/*'))
    # Legacy -Q also works on trace_processor_shell v56. Start with SQL rather
    # than a comment (the new CLI interprets a leading '--' as another option).
    sql = '\n'.join(line for line in sql.splitlines() if not line.startswith('--'))
    result = subprocess.run([tool, '-Q', sql, trace], capture_output=True, text=True, timeout=120)
    require(result.returncode == 0, result.stderr[-1000:] or 'trace processor failed')
    return list(csv.DictReader(io.StringIO(result.stdout)))


def private_trace_layer(tool, trace, meta):
    require(meta['scope'] == 'private-virtual' and meta['display_id'] > 0, 'layer resolution is private-only')
    gen = layer_generation(meta['layer'])
    base = 'ioswine-metal-' + gen
    # Older recordings may already pin a sequence. Preserve that narrower
    # constraint; never choose between different names, suffixes or UPIDs.
    suffix = re.search(r'#[0-9]+$', meta['layer'])
    pattern = re.compile(r'(?:TX - )?' + base + (suffix[0] if suffix else r'(?:#[0-9]+)?'))
    sql = ("SELECT DISTINCT a.layer_name AS layer, a.upid FROM actual_frame_timeline_slice a JOIN process p USING (upid) "
           f"WHERE p.pid={int(meta['pid'])} AND a.surface_frame_token>0 AND instr(a.layer_name,'{base}')>0")
    raw = subprocess.run([tool, '-Q', sql, trace], capture_output=True, text=True, timeout=120)
    require(raw.returncode == 0, raw.stderr[-1000:] or 'cannot inspect private trace')
    found = [r['layer'] for r in csv.DictReader(io.StringIO(raw.stdout)) if pattern.fullmatch(r['layer'])]
    require(len(found) == 1, f'expected one actual SurfaceFrame layer for private display {meta["display_id"]}, '
            f'owner {meta["pid"]}, generation {gen}; found {len(found)}')
    return found[0]


def helper_scanout(path, meta):
    return scanout_samples(path.read_text(errors='replace'), meta)


def scanout_samples(text, meta):
    """Cross-check the actual helper's IWM2 negotiation and sampled IWC1 log.
    COMPLETE provides frame/generation evidence only; never count or time it."""
    gen = int(layer_generation(meta['layer']), 16)
    offers = AHB_OFFER.findall(text)
    require(len(offers) == 1 and offers[0][1] == meta['size'] and int(offers[0][0]) > 0,
            'missing/mixed helper AHB negotiation or different guest buffer size')
    credits = int(offers[0][3])-1
    require(not offers[0][4] or int(offers[0][4]) == credits, 'contradictory buffer count and credits')
    complete = re.findall(r'^IWC1 complete generation=(\d+) frame=(\d+) released=(\d+) latch_ns=-?\d+ present_fence=(?:true|false)$',
                          text, re.M)
    ids = []
    for generation, frame, previous in complete:
        n = int(frame)
        require(int(generation) == gen and (n == 0 or int(previous) < n), 'stale IWC1 generation or release ID')
        if n:  # DRAIN releases the last allocation only
            ids.append(n)
    require(ids and len(ids) == len(set(ids)) and (credits == 2 or ids == sorted(ids)),
            'no ordinary IWC1 samples or conflicting IDs')
    require('cpu_readback=true' not in text and 'AHB disabled:' not in text, 'CPU readback or disabled AHB output')
    return int(offers[0][2]), ids, credits


def recorder_guards(lines, meta):
    require(lines[-1:] == ['complete'] and lines.count('complete') == 1, 'recorder did not finish')
    sf = [int(s.split()[1]) for s in lines if s.startswith('sf ')]
    uptime = [Decimal(s.split()[1]) for s in lines if s.startswith('uptime ')]
    require(sf == [meta['sf_pid']] and len(uptime) == 1 and
            int(uptime[0]*NS) + 2*NS == meta['start_boot_ns'], 'record and guard start/SurfaceFlinger mismatch')
    hwc = []
    for row in lines:
        if row.startswith('hwc '):
            _, stamp, period = row.split()
            hwc.append((int(Decimal(stamp)*NS), int(period)))
    return hwc


def evaluate(meta, rows, guest, gpu, hwc, *, private_row_content=False):
    run, size, scope, seconds = (meta[k] for k in ('run', 'size', 'scope', 'seconds'))
    gen = layer_generation(meta['layer'])
    require(size in ('1080x2400', '1440x3200') and seconds in (60, 600), 'wrong geometry or duration')
    w, h = map(int, size.split('x'))
    require(scope in ('physical', 'private-virtual') and meta['display_id'] >= 0 and
            (scope == 'physical') == (meta['display_id'] == 0), 'invalid display scope')
    require(not private_row_content or scope == 'private-virtual', 'row-change diagnostic requires private display')
    start, end = meta['start_boot_ns'], meta['start_boot_ns'] + seconds * NS
    if scope == 'physical':
        require(hwc and hwc[0][0] <= start and hwc[-1][0] >= end and
                all(0 < b[0]-a[0] <= 3*NS for a, b in zip(hwc, hwc[1:])) and
                all(16400000 <= p <= 16900000 for _, p in hwc), 'missing 60 Hz primary HWC guards')
    surfaces, displays, markers = {}, {}, []
    bounds = []
    clock = []
    clock_offsets = []
    losses = []
    sf_unspecified_display = 0
    for row in rows:
        kind, ts, dur = row['kind'], int(row['ts']), int(row['dur'])
        if kind == 'loss':
            losses.append((row['detail'], dur))
        elif kind == 'sf_unspecified_display':
            sf_unspecified_display += dur
        elif kind == 'bounds':
            bounds.append((ts, ts + dur))
        elif kind == 'boot':
            clock.append(ts - int(row['detail']))
        elif kind == 'clock_offset':
            clock_offsets.append((ts, int(row['detail']), dur))
        elif kind == 'mark':
            _, tag, frame, token, display, bw, bh, stride, period = row['detail'].split('/')
            require(tag == gen and dur >= 0, 'incomplete submission marker or wrong IWC1 generation')
            markers.append((ts, *map(int, (frame, token, display, bw, bh, stride, period))))
        elif kind in ('surface', 'display'):
            key = int(row['token' if kind == 'surface' else 'display_token'])
            table = surfaces if kind == 'surface' else displays
            table.setdefault(key, []).append(row)
    ft_parser_errors = 0
    config_warnings = {}
    if scope == 'physical':
        if losses:
            raise ValueError(f'trace loss/parser error: {losses[0][0]}={losses[0][1]}')
    else:
        for name, value in losses:
            if name == 'frame_timeline_event_parser_errors':
                ft_parser_errors += value
            elif name in LEGACY_CONFIG_WARNS:
                config_warnings[name] = config_warnings.get(name, 0) + value
            else:
                raise ValueError(f'trace loss/parser error: {name}={value}')
        if ft_parser_errors:
            # Android 16 virtual displays lack HWC present fences/types, so SF
            # writes present_type=PRESENT_UNSPECIFIED (0) on virtual DisplayFrames.
            # Perfetto v56 ValidatePresentType counts 1 parser error per such frame.
            # Require exact 1:1 accounting so any other parser error still fails closed.
            require(sf_unspecified_display > 0 and ft_parser_errors == sf_unspecified_display,
                    f'trace loss/parser error: frame_timeline_event_parser_errors={ft_parser_errors} '
                    f'(sf_unspecified_display={sf_unspecified_display})')
    require(clock and all(abs(delta) < 100_000 for delta in clock), 'no BOOTTIME trace clock agreement')
    require(len(bounds) == 1 and bounds[0][0] < start and bounds[0][1] > end, 'partial trace window')
    # Guard frames bracket both edges. No inferred extrapolation of a short
    # trace, no fastest subwindow and no dropping the first/last long interval.
    marks = sorted(m for m in markers if start - NS <= m[0] <= end + NS)
    require(marks and surfaces, 'no same-run submission markers / named layer SurfaceFrames')
    times, surface_times, display_tokens, tokens, periods, strides = [], [], set(), set(), [], set()
    presented, drops, virtual_unspecified_joined, untagged_submissions = {}, 0, 0, 0
    last_seq, last_content, last_frame = None, None, 0
    last_shown, last_join_ns, held = None, None, 0
    sf_present_ok = PRESENT if scope == 'physical' else VIRTUAL_DISPLAY_PRESENT
    for ts, frame, token, display, bw, bh, stride, period in marks:
        require(last_frame < frame < 2**64 and token > 0 and token not in tokens, 'duplicate/invalid IWC1 FRAME or token')
        require((gen, frame) in gpu, 'no completed Vulkan blur receipt for this IWC1 generation and FRAME')
        seq, content = gpu[gen, frame]
        if last_seq is not None:
            if scope == 'physical':
                require(seq == last_seq + 1 and content > last_content,
                        'gap/duplicate/out-of-order app sequence or nonmoving content')
            else:
                require(seq > last_seq and (private_row_content or content > last_content),
                        'duplicate/out-of-order app sequence or nonmoving content')
                if private_row_content:
                    require(frame-last_frame == seq-last_seq, 'unidentified frame in private row sequence')
                if seq > last_seq + 1:
                    # scanout_timing.c intentionally leaves a frame untagged when
                    # its acquire fence is still pending or its deadline passed.
                    # Require consecutive verified IWGPU/IWSCENE receipts across
                    # every skipped frame; never count untagged frames as presented.
                    skipped = seq - last_seq - 1
                    require(frame - last_frame == skipped + 1,
                            'gap/duplicate/out-of-order app sequence or nonmoving content')
                    prev_c = last_content
                    for k in range(1, skipped + 1):
                        skipped_frame = last_frame + k
                        require((gen, skipped_frame) in gpu,
                                'missing Vulkan receipt for untagged private frame')
                        s_seq, s_content = gpu[gen, skipped_frame]
                        require(s_seq == last_seq + k and (private_row_content or prev_c < s_content < content)
                                and guest.get(s_seq) == s_content,
                                'inconsistent guest/GPU receipt across untagged private frame')
                        prev_c = s_content
                    untagged_submissions += skipped
        last_frame, last_seq, last_content = frame, seq, content
        require(display == meta['display_id'] and (bw, bh) == (w, h) and w <= stride <= 32768,
                'wrong display, buffer dimensions or pixel stride')
        period_valid = 16400000 <= period <= 16900000 if scope == 'physical' else 0 < period <= NS
        require(period_valid, 'display mode is missing or is not physical 60 Hz')
        require(guest.get(seq) == content, 'missing matching guest content receipt')
        tokens.add(token)
        strides.add(stride)
        periods.append(period)
        matches = surfaces.get(token, [])
        require(len(matches) == 1, 'missing or ambiguous same-layer SurfaceFrame')
        surface = matches[0]
        require(surface['detail'] == 'Yes' and int(surface['dur']) > 0, 'not a complete posted buffer')
        if surface['present'] == 'Dropped Frame' or 'Dropped Frame' in surface['jank']:
            drops += int(start <= ts < end)
            continue
        display_token = int(surface['display_token'])
        matches = displays.get(display_token, [])
        require(display_token > 0 and display_token not in display_tokens and len(matches) == 1,
                'missing, repeated or ambiguous SF composite')
        sf = matches[0]
        for sl, allowed in ((surface, PRESENT), (sf, sf_present_ok)):
            require(sl['present'] in allowed and sl['prediction'] == 'Valid Prediction' and
                    int(sl['dur']) > 0 and sl['expected_dur'] not in ('[NULL]', '', None) and
                    int(sl['expected_dur']) > 0 and int(sl['expected_ts']) > 0,
                    'no complete expected/actual pair or unknown present')
            require(not re.search(r'dropped|not on|non animating|modechange', sl['jank'], re.I),
                    'display off, dropped or mode change in frame metadata')
        virtual_unspecified_joined += int(sf['present'] == 'Unspecified Present')
        when = int(sf['ts']) + int(sf['dur'])
        require(ts <= when < ts + NS and (last_join_ns is None or when > last_join_ns),
                'present not after its submission or mixed clocks/order')
        last_join_ns = when
        display_tokens.add(display_token)
        # A returning row position may have the same fingerprint even with
        # intervening (dropped or untagged) submissions. Compare only AFTER
        # the authenticated SurfaceFrame and SF DisplayFrame actually joined.
        if private_row_content and last_shown == content:
            held += int(start <= when < end)
            continue
        last_shown = content
        times.append(when)
        surface_times.append(int(surface['ts']) + int(surface['dur']))
        if start <= when < end:
            presented[seq] = content
    # A different producer reusing the selected surface cannot fill a gap in
    # our evidence, even if the rest of its frames look perfectly paced.
    for token, rr in surfaces.items():
        if any(start <= int(r['ts']) + int(r['dur']) < end for r in rr):
            require(token in tokens, 'unmarked buffer or other producer on the measured layer')
    clock_offsets.sort()
    clock_suspend = {}
    if clock_offsets:
        offsets = [off for _, _, off in clock_offsets]
        delta_ns = offsets[-1] - offsets[0]
        max_step_ns = max((b - a for a, b in zip(offsets, offsets[1:])), default=0)
        clock_suspend = {
            'boottime_minus_monotonic_delta_ms': delta_ns / 10**6,
            'boottime_minus_monotonic_max_step_ms': max_step_ns / 10**6,
            'clock_snapshots': len(clock_offsets),
        }
    if not times and drops:
        require(marks[0][0] < start and marks[-1][0] >= end, 'partial dropped-frame window')
        out = {'scope': scope, 'run': run, 'layer': meta['layer'], 'guest_buffer': size, 'seconds': seconds,
               'distinct': 0, 'dropped_submissions': drops, 'reason': 'all observed buffers dropped',
               **clock_suspend,
               'result': 'FAIL physical timing' if scope == 'physical' else 'PRIVATE VIRTUAL DIAGNOSTIC'}
        if scope == 'private-virtual':
            out['virtual_display_diagnostics'] = {
                'joined_display_frames': 0,
                'joined_unspecified_present': 0,
                'sf_unspecified_display_frames': sf_unspecified_display,
                'frame_timeline_event_parser_errors': ft_parser_errors,
                'untagged_submissions': untagged_submissions,
                'trace_config_warnings': config_warnings,
                'note': 'Private virtual display diagnostic only; virtual DisplayFrames cannot prove physical panel scanout.',
            }
        return out, {}
    left, right = bisect.bisect_left(times, start), bisect.bisect_left(times, end)
    require(0 < left < right < len(times), 'presented frames do not cover both ends of the window')
    selected = times[left:right]
    bins = [0] * seconds
    for t in selected:
        bins[(t - start) // NS] += 1
    intervals = [b - a for a, b in zip(times[left-1:right], times[left:right+1])]
    p95 = sorted(intervals)[math.ceil(.95 * len(intervals)) - 1]
    period = int(statistics.median([p for _, p in hwc] or periods))
    # Count the held refresh slots between actual distinct presentations,
    # clipping leading/trailing gaps to this exact window. Include idle VSYNCs
    # (SF does not emit DisplayFrames for every hardware refresh).
    missed = 0
    for before, after in zip(times[left-1:right], times[left:right+1]):
        slots = max(1, (after - before + period // 2) // period)
        first = max(1, (start - before + period - 1) // period)
        stop = min(slots, (end - before + period - 1) // period)
        missed += max(0, stop - first)
    slots = max(len(selected) + missed, round(seconds * NS / period))
    missed = slots - len(selected)
    # Jitter is possible, but seeing many 8.3 ms intervals is inconsistent
    # with 60 Hz even if an app requested 60 or the HWC snapshots missed a switch.
    if scope == 'physical':
        require(sorted(intervals)[len(intervals)//20] >= period*.8, 'actual timestamps inconsistent with 60 Hz mode')
    passed = min(bins) >= 59 and p95 <= 18000000 and missed * 100 < slots
    result = {'scope': scope, 'layer': meta['layer'], 'guest_buffer': size, 'seconds': seconds,
              'distinct': len(selected), 'fps': len(selected) / seconds, 'min_per_second': min(bins),
              'p95_ms': p95 / 10**6, 'missed_refreshes': missed, 'refresh_slots': slots,
              'missed_percent': missed * 100 / slots, 'dropped_submissions': drops,
              'stride_px': sorted(strides), 'mode_period_ns': period, 'run': run,
              **clock_suspend,
              'result': ('PRIVATE VIRTUAL DIAGNOSTIC' if scope == 'private-virtual' else
                         'PASS physical timing' if passed else 'FAIL physical timing')}
    if scope == 'private-virtual':
        result['median_ms'] = statistics.median(intervals) / 10**6
        st_sorted = sorted(surface_times)
        s_left, s_right = bisect.bisect_left(st_sorted, start), bisect.bisect_left(st_sorted, end)
        s_selected = st_sorted[s_left:s_right]
        if 0 < s_left < s_right < len(st_sorted):
            s_intervals = [b - a for a, b in zip(st_sorted[s_left-1:s_right], st_sorted[s_left:s_right+1])]
        else:
            s_intervals = [b - a for a, b in zip(s_selected, s_selected[1:])]
        s_p95 = sorted(s_intervals)[math.ceil(.95 * len(s_intervals)) - 1] if s_intervals else None
        result['surface_frame_cadence'] = {
            'distinct': len(s_selected),
            'fps': len(s_selected) / seconds,
            'median_ms': statistics.median(s_intervals) / 10**6 if s_intervals else None,
            'p95_ms': s_p95 / 10**6 if s_p95 is not None else None,
        }
        result['virtual_display_diagnostics'] = {
            'joined_display_frames': len(display_tokens),
            'joined_unspecified_present': virtual_unspecified_joined,
            'sf_unspecified_display_frames': sf_unspecified_display,
            'frame_timeline_event_parser_errors': ft_parser_errors,
            'untagged_submissions': untagged_submissions,
            'trace_config_warnings': config_warnings,
            'note': (
                'Android 16 virtual displays lack HWC physical scanout present fences/types; '
                'SurfaceFlinger emits present_type=PRESENT_UNSPECIFIED (0) and '
                'jank_type=Display HAL, Unknown Jank (264) on virtual DisplayFrames, '
                'causing Perfetto ValidatePresentType to count one frame_timeline_event_parser_errors '
                'per such DisplayFrame. Virtual DisplayFrames cannot prove physical panel scanout.'
                if virtual_unspecified_joined or ft_parser_errors else
                'Private virtual display diagnostic only; virtual DisplayFrames cannot prove physical panel scanout.'
            ),
        }
        if private_row_content:
            result['held_row_presentations_in_window'] = held
    return result, presented


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('recording', type=Path)
    parser.add_argument('--guest', required=True, type=Path)
    parser.add_argument('--gpu', required=True, type=Path)
    parser.add_argument('--trace-processor', default='trace_processor_shell')
    parser.add_argument('--observed-private-layer', action='store_true', help='resolve one observed SurfaceFrame layer from the private receiver PID and IWC1 generation')
    a = parser.parse_args()
    meta = json.loads((a.recording / 'record.json').read_text())
    if a.observed_private_layer:
        meta['layer'] = private_trace_layer(a.trace_processor, a.recording/'frames.pftrace', meta)
    lines = (a.recording / 'guard.txt').read_text().splitlines()
    hwc = recorder_guards(lines, meta)
    rows = trace_rows(a.trace_processor, a.recording / 'frames.pftrace', meta)
    gen = layer_generation(meta['layer'])
    helper = a.gpu.read_text(errors='replace')
    if a.observed_private_layer and helper.count('IWM2 AHB negotiated:') > 1:
        # A replay of this exception needs the receiver's original pre-trace
        # binding and post-trace check, just as the live recorder did.
        receiver = private_window((a.gpu.parent/'display.log').read_text(), meta)
        helper = private_helper_session(helper, gen)
        offer = AHB_OFFER.search(helper)
        require(offer and int(offer[1]) == receiver['guest_pid'], 'private AHB guest differs from the receiver binding')
    gpu = receipt_evidence(helper, meta['run'], 'IWGPU')
    stride, samples, credits = scanout_samples(helper, meta)
    require(any((gen,n) in gpu for n in samples), 'helper completions do not refer to the rendered frames')
    result, _ = evaluate(meta, rows, evidence(a.guest, meta['run'], 'IWSCENE'), gpu, hwc)
    require(stride in result.get('stride_px', [stride]), 'helper/presenter stride mismatch')
    result['credits'] = credits
    result['buffers'] = credits + 1
    print(json.dumps(result, indent=2))
    return 0 if result['result'].startswith('PASS') else 1 if result['result'].startswith('FAIL') else 2


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, ValueError, KeyError, IndexError, TypeError, subprocess.SubprocessError) as exc:
        print(f'INCONCLUSIVE: {exc}', file=sys.stderr)
        sys.exit(2)
