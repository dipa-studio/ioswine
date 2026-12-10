"""Host controls for the paced evidence reader. Generated PNGs are not guest/display evidence."""

from pathlib import Path
from contextlib import redirect_stdout
import io
import re
import struct
import tempfile
import unittest
import zlib

import verify


TAG, SIZE = "a6b3", "1080x2400"
DEVICE = "Turnip Adreno (TM) 730 | turnip Mesa driver Mesa 26.3.1 | test fixture"


def logs(mode="visual", size=SIZE, seconds=8, count=5):
    guest = ["MetalDrawableProbe: snapshot=0 carender=0", "MetalDrawableProbe: queue=ok class=Queue",
             "MetalDrawableProbe: layer=ok class=CAMetalLayer", "MetalDrawableProbe: paced pipeline begin",
             f"MetalDrawableProbe: device-name={DEVICE} registryID=0x1001",
             f"MetalPaced: start mode={mode} tag={TAG} size={size} seconds={seconds} "
             "clock=mach_absolute_time hz=60 inflight=1 framebufferOnly=1 solarium=off"]
    for i in range(count):
        slot = i*(seconds*60-1)//(count-1)
        start = (slot*10**9+59)//60
        guest.append(f"MetalPaced: seq={i+1} slot={slot} begin_ns={start} complete_ns={start+1000} status=4")
    guest.append(f"MetalPaced: end tag={TAG} elapsed_ns={seconds*10**9} completed={count} skipped_slots={seconds*60-count}")
    gpu = ["direct Android Vulkan HAL vk0: /fixture.so", f"IWM1 device: {DEVICE}", "library=1 frontend=mslc",
           "pipeline=2 vertex=position fragment=color", f"IWM2 AHB negotiated: guest=37 RGBA8 {size} stride=1536 buffers=2"]
    for n in [1, *range(120, count+1, 120)]:
        gpu.append(f"AHB submitted frame={n} draws=1 cpu_readback=false acquire_fd=true")
        if n < count:
            gpu.append(f"IWC1 complete generation=345 frame={n} released={n-1} latch_ns={221+n*40_000_000} present_fence=false")
    display = [f"private display=31 stack=31 guest=37 tag={TAG} mode={mode} viewport=360x800"]
    if mode == "visual":
        mid = (count+1)//2
        display += ["private image=first.png seq=1", "private content=1", f"private image=middle.png seq={mid}",
                    f"private content={mid}", f"private content={count}", f"private image=last.png seq={count}",
                    f"private end acquired=8 last={count} duplicates=2"]
    else:
        display += [f"private end acquired={count} last=0 duplicates=0"]
    return "\n".join(guest), "\n".join(gpu), "\n".join(display)


def png(path, seq, tag=int(TAG, 16), shift=0, alpha=255):
    # Independent integer formulation of the guest's pattern, rendered at the private display size.
    r, code = divmod(seq % 256, 64)
    left = (5 + (63-code if r % 2 else code))*4 + shift
    top = (12 + r*18)*8
    background = bytes((16 + (seq//4096 % 16)*6, 20 + (seq//256 % 16)*8, 32 + (seq//16 % 16)*8, alpha))
    tile = bytes((180 + tag//4096*4, (tag//64 % 64)*4, tag%64*4, alpha))
    empty = b"\0" + background*360
    band = b"\0" + background*left + tile*68 + background*(292-left)
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind+data))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 360, 800, 8, 6, 0, 0, 0)) +
                     chunk(b"IDAT", zlib.compress(empty*top + band*128 + empty*(672-top))) + chunk(b"IEND", b""))


class PacedTests(unittest.TestCase):
    def test_sparse_commands_and_duration(self):
        for size in (SIZE, "1440x3200"):
            for seconds, count in ((8, 5), (60, 120), (600, 36000)):
                guest, helper, _ = logs("timing", size, seconds, count)
                samples, elapsed, skipped = verify.guest_samples(guest, "timing", size, TAG, seconds)
                self.assertEqual((len(samples), elapsed, skipped), (count, seconds*10**9, seconds*60-count))
                pid, latches = verify.backend(helper, guest, size, count)
                self.assertEqual(pid, 37)
                self.assertTrue(all(0 < n < count and t > 0 for n,t in latches))

    def test_bad_guest_records(self):
        guest = logs()[0]
        for old, new in [("seq=2", "seq=1"), ("status=4", "status=5"), ("complete_ns=1000", "complete_ns=99999999999"),
                         ("slot=0", "slot=1"), (SIZE, "1440x3200"), ("tag="+TAG, "tag=ffff"), ("skipped_slots=475", "skipped_slots=0"),
                         ("framebufferOnly=1", "framebufferOnly=0"), ("solarium=off", "solarium=on"), ("elapsed_ns=8000000000", "elapsed_ns=12")]:
            with self.subTest(new=new), self.assertRaises(ValueError):
                verify.guest_samples(guest.replace(old, new), "visual", SIZE, TAG, 8)
        for extra in (guest, "[snapshot] frame 16", "[carender] frame 22", "MetalPaced: STOP", "drawable-pixels=4096/4096"):
            with self.assertRaises(ValueError):
                verify.guest_samples(guest+"\n"+extra, "visual", SIZE, TAG, 8)

    def test_backend_evidence(self):
        guest, helper, _ = logs(count=180)
        for old, new in [("cpu_readback=false", "cpu_readback=true"), ("draws=1", "draws=0"), (SIZE, "64x64"),
                         ("stride=1536", "stride=64"), ("frame=120", "frame=119"), ("released=119", "released=118"),
                         ("guest=37", "guest=0"), ("generation=345 frame=120", "generation=346 frame=120"), ("Adreno", "Generic")]:
            with self.subTest(new=new), self.assertRaises(ValueError):
                verify.backend(helper.replace(old, new), guest, SIZE, 180)
        for extra in ("IWC1 unavailable: missing", "queue-wait=success BGRA8", "IWM1 op=15: error", helper):
            with self.assertRaises(ValueError):
                verify.backend(helper+"\n"+extra, guest, SIZE, 180)

    def test_two_credit_receipts_follow_ids(self):
        guest, helper, _ = logs(count=180)
        lines = helper.splitlines()
        acks = [i for i, line in enumerate(lines) if line.startswith('IWC1 complete')]
        lines[acks[0]], lines[acks[1]] = lines[acks[1]], lines[acks[0]]
        reversed_log = '\n'.join(lines)
        with self.assertRaises(ValueError):
            verify.backend(reversed_log, guest, SIZE, 180)  # impossible with one credit
        two = reversed_log.replace('buffers=2', 'buffers=3 credits=2')
        _, latches = verify.backend(two, guest, SIZE, 180)
        self.assertEqual([n for n,_ in latches], [1,120])
        with self.assertRaises(ValueError):
            verify.backend(two.replace('credits=2', 'credits=1'), guest, SIZE, 180)

    def test_display_requests_and_reported_modes(self):
        start = ("private rates phase=start time_ns=10 display=31 requested_hz=60.000 mode_id=4 size=360x800 "
                 "mode_hz=60.000 refresh_hz=24.000 primary_mode_id=14 primary_mode_hz=24.000 primary_refresh_hz=24.000")
        change = start.replace("start", "change").replace("ns=10", "ns=20").replace("id=4", "id=7")
        end = change.replace("phase=change", "phase=end").replace("ns=20", "ns=30")
        rows = "\n".join([start,change,end])
        with redirect_stdout(io.StringIO()) as out:
            verify.report_display_rates(rows, 31, "60") # a refused request / differing app-visible rate is data
            verify.report_display_rates(rows.replace("requested_hz=60", "requested_hz=0"), 31, "default")
            verify.report_display_rates("", 31, None) # archived run
        self.assertIn("id=4 mode=60Hz display=24Hz -> id=7", out.getvalue())
        self.assertIn("system default (0)", out.getvalue())
        self.assertIn("Primary logical display 0 (metadata only): id=14 mode=24Hz", out.getvalue())
        self.assertIn("unrecorded", out.getvalue())
        with redirect_stdout(io.StringIO()) as out:
            verify.report_display_rates(re.sub(r"primary_mode_id=.*$", "primary=unavailable", rows, flags=re.M), 31, "60")
        self.assertIn("(metadata only): unavailable", out.getvalue())
        for bad in ("", start, start+"\n"+start, rows.replace("60.000", "0.000"), rows.replace("ns=30", "ns=18"),
                    rows.replace("display=31", "display=0"), rows.replace("hz=24", "hz=0"), rows.replace("mode_id=4", "mode_id=0")):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                verify.report_display_rates(bad, 31, "60")
        with self.assertRaises(ValueError):
            verify.report_display_rates(rows, 31, "default")

    def test_latch_spacing_has_119_intervals(self):
        start = 221
        with redirect_stdout(io.StringIO()) as out:
            verify.report_latches([(1, start), (120, start+4_760_000_000)])
        self.assertIn("mean=40.000ms across 119 intervals (25.000 Hz)", out.getvalue())
        for pairs in ([(1, start)], [(1, -1), (120, 999)], [(1, start), (120, start)]):
            with redirect_stdout(io.StringIO()) as out:
                verify.report_latches(pairs)
            self.assertIn("unavailable", out.getvalue())

    def test_skipped_deadlines_during_commands(self):
        # One command crosses slots 1 and 2. The final one ends beyond the window:
        # slot 480 at 8s is not one of this run's 480 slots.
        samples = [(1, 35_000_000), (51_000_000, 55_000_000), (7_999_000_000, 8_009_000_000)]
        with redirect_stdout(io.StringIO()) as out:
            verify.report_guest(samples, 8, 477)
        self.assertIn("2/477 skipped slot boundaries", out.getvalue())

    def test_guest_phases(self):
        samples = [(1,1_000_001), (2_000_011,4_000_011)]
        phases = "MetalPacedPhases: tag=a6b3 commands=2 acquire_ns=10 encode_present_ns=200 commit_ns=2999590 after_commit_ns=200"
        with redirect_stdout(io.StringIO()) as out:
            verify.report_phases(phases, TAG, samples)
            verify.report_phases("", TAG, samples)
        self.assertIn("commit call=1.500ms", out.getvalue())
        self.assertIn("unrecorded", out.getvalue())
        for bad in (phases.replace(TAG, "0123"), phases.replace("commands=2", "commands=3"), phases.replace("acquire_ns=10", "acquire_ns=11")):
            with self.assertRaises(ValueError):
                verify.report_phases(bad, TAG, samples)

    def test_visual_and_timing(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp)
            guest, _, visual = logs(count=130)
            samples, _, _ = verify.guest_samples(guest, "visual", SIZE, TAG, 8)
            timing = logs("timing", count=130)[2]
            verify.output(stage, timing, "timing", TAG, 37, samples)
            for name, seq in (("first", 1), ("middle", 65), ("last", 130)):
                png(stage/(name+".png"), seq)
            with redirect_stdout(io.StringIO()):
                verify.output(stage, visual, "visual", TAG, 37, samples)
            with self.assertRaises(ValueError):
                verify.output(stage, timing, "timing", TAG, 37, samples)
            for old, new in [("display=31", "display=0"), ("guest=37", "guest=39"), ("content=65", "content=1"),
                             ("middle.png seq=65", "middle.png seq=1"), ("content=130", "content=131")]:
                with self.subTest(new=new), self.assertRaises(ValueError):
                    verify.output(stage, visual.replace(old, new), "visual", TAG, 37, samples)
            for kwargs in (dict(seq=1), dict(seq=130, tag=478), dict(seq=130, shift=4), dict(seq=130, alpha=128)):
                png(stage/"last.png", **kwargs)
                with self.subTest(kwargs=kwargs), self.assertRaises(ValueError):
                    verify.image(stage/"last.png", 130, int(TAG,16))
            for n in (64, 255, 256, 4096, 35999, 36000):
                png(stage/"high.png", n)
                verify.image(stage/"high.png", n, int(TAG,16))


if __name__ == "__main__":
    unittest.main()
