"""Verify one private CAMetalLayer run; timing here is guest time, never physical display FPS."""

import argparse
from math import isfinite
from pathlib import Path
import re
from statistics import median
import struct
import subprocess
import sys


def require(condition, message):
    if not condition:
        raise ValueError(message)


def one(pattern, log):
    matches = list(re.finditer("^" + pattern + "$", log, re.M))
    require(len(matches) == 1, f"expected exactly one {pattern!r}, got {len(matches)}")
    return matches[0]


def guest_samples(log, mode, size, tag, seconds):
    require(not re.search(r"\[(?:snapshot|carender)\] frame |(?:MetalDrawableProbe|MetalPaced): STOP|drawable-pixels=|readback-encode", log),
            "guest stopped or ran a CPU/readable path")
    one(r"MetalDrawableProbe: snapshot=0 carender=0", log)
    one(r"MetalDrawableProbe: queue=ok class=\S+", log)
    one(r"MetalDrawableProbe: layer=ok class=CAMetalLayer", log)
    one(r"MetalDrawableProbe: paced pipeline begin", log)
    entries = [s for s in log.splitlines() if s.startswith("MetalPaced:")]
    start = (f"MetalPaced: start mode={mode} tag={tag} size={size} seconds={seconds} "
             "clock=mach_absolute_time hz=60 inflight=1 framebufferOnly=1 solarium=off")
    require(len(entries) >= 5 and entries[0] == start, "missing start or fewer than three actual commands")
    end = re.fullmatch(rf"MetalPaced: end tag={tag} elapsed_ns=(\d+) completed=(\d+) skipped_slots=(\d+)", entries[-1])
    require(end, "missing matching end of bounded run")
    elapsed, count, skipped = map(int, end.groups())
    require(len(entries)-2 == count and elapsed >= seconds*10**9 and count+skipped == 60*seconds,
            "incomplete duration or command/slot count")
    samples = []
    prev_slot, prev_end = -1, 0
    record = re.compile(r"MetalPaced: seq=(\d+) slot=(\d+) begin_ns=(\d+) complete_ns=(\d+) status=4")
    for seq, line in enumerate(entries[1:-1], 1):
        m = record.fullmatch(line)
        require(m and int(m[1]) == seq, f"missing/disordered/failed command {seq}")
        slot, begin, complete = int(m[2]), int(m[3]), int(m[4])
        require(prev_slot < slot < 60*seconds and slot == begin*60//10**9 and prev_end <= begin < complete <= elapsed,
                f"invalid clock, slot or overlapping commands at {seq}")
        samples.append((begin, complete))
        prev_slot, prev_end = slot, complete
    return samples, elapsed, skipped


def backend(log, guest, size, count):
    one(r"direct Android Vulkan HAL vk0: .+", log)
    identity = one(r"IWM1 device: (Turnip Adreno \(TM\) 730 .+)", log)[1]
    one(r"MetalDrawableProbe: device-name=" + re.escape(identity) + r" registryID=0x[1-9a-f][0-9a-f]*", guest)
    one(r"library=\d+ frontend=mslc", log)
    one(r"pipeline=\d+ vertex=position fragment=color", log)
    hello = one(rf"IWM2 AHB negotiated: guest=(\d+) RGBA8 {size} stride=(\d+) buffers=([23])(?: credits=([12]))?", log)
    pid, stride, slots = map(int, hello.groups()[:3])
    credits = slots-1
    require(not hello[4] or int(hello[4]) == credits, 'contradictory buffer count and credits')
    require(pid > 1 and stride >= int(size.split('x')[0]), "invalid drawable PID or gralloc stride")
    require(not re.search(r"queue-wait=|cpu_readback=true|IWC1 unavailable:|IWM1 op=", log),
            "helper logged offscreen render, CPU readback or failed operation")
    submitted, acked, generation = [], [], 0
    latches = []
    drained = False
    for line in log.splitlines():
        if line.startswith("AHB submitted"):
            require(not drained, "AHB submission after drain")
            m = re.fullmatch(r"AHB submitted frame=(\d+) draws=1 cpu_readback=false acquire_fd=(?:true|false)", line)
            require(m, "invalid display-only PSO sample")
            submitted.append(int(m[1]))
        if line.startswith("IWC1 complete"):
            require(not drained, "receiver completion after drain")
            m = re.fullmatch(r"IWC1 complete generation=(\d+) frame=(\d+) released=(\d+) latch_ns=(-?\d+) present_fence=(?:true|false)", line)
            require(m, "malformed receiver sample")
            gen, frame, released, latch = map(int, m.groups())
            require(gen > 0 and generation in (0, gen), "changed receiver generation")
            generation = gen
            if frame == 0:  # Optional DRAIN receipt for the last release is not a frame.
                require(released == count, "wrong final release")
                drained = True
                continue
            require(released == frame-1, "wrong previous release")
            acked.append(frame)
            latches.append((frame, latch))
    # Current helper logs submit/complete only for frame 1 and multiples of 120.
    # The final pending transaction may only be retired at the next submission.
    expected = [1, *range(120, count+1, 120)]
    receipts = sorted(acked) if credits == 2 else acked
    require(submitted == expected and receipts in ([n for n in expected if n <= count-credits],
                                                   [n for n in expected if n < count], expected),
            "missing, duplicate or stale helper/receiver samples")
    return pid, sorted(latches) if credits == 2 else latches


def report_latches(latches):
    if len(latches) < 2 or latches[0][1] <= 0 or any(t2 <= t1 for (_, t1), (_, t2) in zip(latches, latches[1:])):
        print("IWC1 latch cadence unavailable (need two positive increasing timestamps in one generation).")
        return
    first, start = latches[0]
    last, end = latches[-1]
    # In this one-command/one-submission probe, the helper increments its independent
    # IWC1 ID once per submitted buffer. There are n-1 intervals between n frames.
    period = (end-start) / (last-first)
    print(f"IWC1 latches: {len(latches)} timestamps, frames {first}..{last}, span={(end-start)/1e9:.6f}s; "
          f"mean={period/1e6:.3f}ms across {last-first} intervals ({1e9/period:.3f} Hz).")


def report_guest(samples, seconds, skipped):
    complete_deltas = [b[1]-a[1] for a, b in zip(samples, samples[1:])]
    active = [end-begin for begin, end in samples]
    gaps = [b[0]-a[1] for a, b in zip(samples, samples[1:])]
    # Count only the skipped slots AFTER the slot used for this command, within
    # the fixed window. The single-inflight producer was busy at these deadlines.
    occupied = sum(min(60*seconds-1, end*60//10**9) - begin*60//10**9 for begin, end in samples)
    print(f"Guest medians: completion-to-completion={median(complete_deltas)/1e6:.3f}ms, "
          f"acquire through command completion={median(active)/1e6:.3f}ms, "
          f"completion to next begin={median(gaps)/1e6:.3f}ms. "
          f"{occupied}/{skipped} skipped slot boundaries fell during commands.")


def report_phases(guest, tag, samples):
    if "MetalPacedPhases:" not in guest:
        print("Guest stage times unrecorded.")
        return
    record = one(rf"MetalPacedPhases: tag={tag} commands=(\d+) acquire_ns=(\d+) encode_present_ns=(\d+) "
                 r"commit_ns=(\d+) after_commit_ns=(\d+)", guest)
    count, *times = map(int, record.groups())
    require(count == len(samples) and sum(times) == sum(end-begin for begin, end in samples),
            "guest stage times do not partition this run's commands")
    names = ("acquire", "encode/present", "commit call", "after commit (wait/status/cleanup)")
    print("Guest mean elapsed per command: " + ", ".join(f"{name}={t/count/1e6:.3f}ms" for name,t in zip(names,times)) + ".")


def report_display_rates(log, display_id, refresh):
    rows = [line for line in log.splitlines() if line.startswith("private rates ")]
    if not rows:
        require(refresh is None, "no private display request/mode observations for the requested A/B run")
        print("Private display request, mode and refresh: unrecorded (older capture).")
        return
    require(len(rows) >= 2, "missing start or end private mode observation")
    phases = ["start"] + ["change"] * (len(rows)-2) + ["end"]
    last_time, first_request = 0, None
    states, primary_states = [], []
    for expected_phase, row in zip(phases, rows):
        row, separator, primary = row.partition(" primary")
        require(separator, "missing same-run primary display observation or unavailable marker")
        if primary == "=unavailable":
            primary_state = "unavailable"
        else:
            pm = re.fullmatch(r"_mode_id=([1-9]\d*) primary_mode_hz=([\d.]+) primary_refresh_hz=([\d.]+)", primary)
            require(pm and all(isfinite(float(hz)) and float(hz) > 0 for hz in pm.groups()[1:]),
                    "invalid reported primary display mode")
            primary_state = f"id={pm[1]} mode={float(pm[2]):g}Hz display={float(pm[3]):g}Hz"
        if not primary_states or primary_state != primary_states[-1]:
            primary_states.append(primary_state)
        m = re.fullmatch(r"private rates phase=(start|change|end) time_ns=(\d+) display=(\d+) requested_hz=([\d.]+) "
                         r"mode_id=(\d+) size=360x800 mode_hz=([\d.]+) refresh_hz=([\d.]+)", row)
        require(m, "malformed private display mode observation")
        phase, time, device, request, mode, mode_hz, hz = m.groups()
        request, mode_hz, hz = map(float, (request, mode_hz, hz))
        require(phase == expected_phase and int(device) == display_id and last_time <= int(time) and int(time) > 0,
                "private display mode observations have wrong phase, display or time")
        require(request in (0, 60) and first_request in (None, request) and int(mode) > 0 and
                all(isfinite(rate) and rate > 0 for rate in (mode_hz, hz)), "invalid requested or reported private rate")
        require(refresh is None or request == (60 if refresh == "60" else 0), "unexpected virtual display refresh request")
        first_request, last_time = request, int(time)
        state = f"id={mode} mode={mode_hz:g}Hz display={hz:g}Hz"
        if not states or state != states[-1]:
            states.append(state)
    print(f"Private display {display_id}: requested={'system default (0)' if first_request == 0 else '60 Hz'}; "
          f"reported {' -> '.join(states)}.")
    print(f"Primary logical display 0 (metadata only): {' -> '.join(primary_states)}.")


def colors(seq, tag):
    tile = (180 + 4*(tag >> 12), 4*((tag >> 6) & 63), 4*(tag & 63), 255)
    bg = (16 + 6*((seq >> 12) & 15), 20 + 8*((seq >> 8) & 15), 32 + 8*((seq >> 4) & 15), 255)
    return bytes(bg), bytes(tile)


def bounds(seq):
    row, col = (seq >> 6) & 3, seq & 63
    if row & 1:
        col = 63-col
    return (5+col)*4, (12+row*18)*8, 17*4, 16*8  # private 360x800 consumer


def image(path, seq, tag):
    with path.open("rb") as src:
        header = src.read(24)
    require(len(header) == 24 and header[:16] == b"\x89PNG\r\n\x1a\n\0\0\0\rIHDR" and
            struct.unpack(">II", header[16:]) == (360, 800), f"{path}: expected private 360x800 PNG")
    raw = subprocess.run(["magick", "-regard-warnings", f"png:{path.resolve()}", "-depth", "8", "rgba:-"],
                         check=True, capture_output=True, timeout=15).stdout
    require(len(raw) == 360*800*4, "truncated or animated capture")
    bg, tile = colors(seq, tag)
    x0, y0, w, h = bounds(seq)
    # Leave a one-pixel margin around the scaled edges. All other pixels,
    # including alpha and all four sides of the background, must match.
    def check_span(y, start, end, color):
        row = raw[(360*y + start)*4 : (360*y + end)*4]
        if row == color*(end-start):
            return
        for x, actual in enumerate(struct.iter_unpack("4B", row), start):
            if any(abs(a-b) > 1 for a, b in zip(actual, color)):
                raise ValueError(f"{path.name}: seq={seq} pixel ({x},{y}) RGBA={actual} expected {tuple(color)}")
    for y in range(800):
        if y < y0-1 or y > y0+h:
            check_span(y, 0, 360, bg)
        else:
            check_span(y, 0, x0-1, bg)
            check_span(y, x0+w+1, 360, bg)
            if y0 < y < y0+h-1:
                check_span(y, x0+1, x0+w-1, tile)


def output(directory, log, mode, tag, pid, samples, refresh=None):
    owner = one(rf"private display=([1-9]\d*) stack=[1-9]\d* guest={pid} tag={tag} mode={mode} viewport=360x800", log)
    report_display_rates(log, int(owner[1]), refresh)
    end = one(r"private end acquired=(\d+) last=(\d+) duplicates=(\d+)", log)
    acquired, last, duplicates = map(int, end.groups())
    ids = list(map(int, re.findall(r"^private content=(\d+)$", log, re.M)))
    files = re.findall(r"^private image=(\S+) seq=(\d+)$", log, re.M)
    if mode == "timing":
        require(acquired > 0 and not (ids or last or duplicates or files or list(directory.glob("*.png"))),
                "timing run mixed with pixel evidence")
        return
    require(len(ids) >= 3 and acquired >= len(ids)+duplicates and all(a < b for a, b in zip(ids,ids[1:])) and
            0 < ids[0] and ids[-1] == last == len(samples), "missing, duplicate, reversed or uncommitted visual content")
    require([name for name, _ in files] == ["first.png", "middle.png", "last.png"], "missing ordered independent images")
    first, mid, final = (int(seq) for _, seq in files)
    require(first == ids[0] and mid in ids and first < mid < final == last, "stale or repeated image sequence")
    duration = 8 * 10**9  # the private harness runs for eight seconds
    require(samples[first-1][0] < duration//3 and duration//3 <= samples[mid-1][0] < duration*2//3 and
            samples[final-1][0] >= duration*2//3, "the captures do not cover the beginning, middle and end of the run")
    for name, seq in files:
        image(directory / name, int(seq), int(tag, 16))
    print(f"Own-content virtual display: {len(ids)} distinct decoded frames, {duplicates} repeated images not counted; "
          f"full PNG checks at guest seq {first}, {mid}, {final}.")


def verify(directory, mode, size, tag, seconds=8, commands_only=False, refresh=None):
    require(commands_only or seconds == 8, "private capture runs for eight seconds; use --commands-only for a long producer run")
    require(not commands_only or refresh is None, "private refresh evidence needs display.log")
    guest = (directory / "guest.log").read_text(errors="replace")
    samples, elapsed, skipped = guest_samples(guest, mode, size, tag, seconds)
    pid, latches = backend((directory / "helper.log").read_text(errors="replace"), guest, size, len(samples))
    if commands_only:
        print("Producer evidence only; visibility unverified.")
    else:
        output(directory, (directory / "display.log").read_text(errors="replace"), mode, tag, pid, samples, refresh)
    report_latches(latches)
    report_guest(samples, seconds, skipped)
    report_phases(guest, tag, samples)
    deltas = sorted((b[0]-a[0])/1e6 for a,b in zip(samples,samples[1:]))
    p95 = deltas[(95*len(deltas)+99)//100 - 1]
    print(f"{size} display-only AHB ({mode} run); guest commands={len(samples)}, elapsed={elapsed/1e9:.3f}s, skipped slots={skipped}, "
          f"p95 guest start interval={p95:.3f}ms. Physical FPS unmeasured.")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("directory", type=Path)
    p.add_argument("--mode", required=True, choices=("visual", "timing"))
    p.add_argument("--size", required=True, choices=("1080x2400", "1440x3200"))
    p.add_argument("--tag", required=True)
    p.add_argument("--seconds", type=int, choices=(8, 60, 600), default=8)
    p.add_argument("--commands-only", action="store_true", help="check guest and helper logs only, without a display claim")
    p.add_argument("--refresh", choices=("default", "60"), help="require this private display request; reported rates may differ")
    a = p.parse_args()
    require(re.fullmatch("[0-9a-f]{4}", a.tag), "expected four lowercase hex digits")
    verify(a.directory, a.mode, a.size, a.tag, a.seconds, a.commands_only, a.refresh)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(f"paced Metal verification failed: {error}")
