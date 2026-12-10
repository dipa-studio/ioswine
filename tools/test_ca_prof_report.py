#!/usr/bin/env python3
"""Unit test for tools/ca_prof_report.py: python3 tools/test_ca_prof_report.py"""
import io
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ca_prof_report as r  # noqa: E402


def frame(t_ms, n, gap, out="new", scene=0, total=3000, wait=0, declined="-", fb=0, src="displaylink"):
    return ("[ca-prof] t_ms=%d frame=%d gap_ms=%.1f pre_us=500 walk_us=1000 encode_us=300 raster_us=0 pix_us=0 "
            "upload_us=0 upload_bytes=0 submit_us=50 wait_us=%d post_us=20 total_us=%d nodes=100 draws=40 "
            "fallback=%d declined=%s anim=1 src=%s out=%s scene=%d uploads=0 coalesced=0 rpc_us=900"
            % (t_ms, n, gap, wait, total, fb, declined, src, out, scene))


def build_log():
    lines = ["lsk: boot", "[ca-prof] enabled clock=boottime"]
    t, n, scene = 100000.0, 0, 0
    # boot: a few frames
    for _ in range(3):
        n += 1; scene += 1
        lines.append(frame(t, n, 16.7 if n > 1 else 0, scene=scene)); t += 16.7
    lines.append("[ca-prof] skip t_ms=%d reason=idle n=1" % t)
    t = 101000.0  # tap issued at 101.0 s, modal animation: 60 Hz with one 50 ms hitch and a decline
    gap = 950.0
    for i in range(20):
        n += 1
        if i == 7:
            lines.append(frame(t, n, gap, out="declined", declined="presentation-animation", total=9000))
        else:
            scene += 1
            lines.append(frame(t, n, gap, scene=scene, total=12000 if i == 12 else 3000,
                               wait=8000 if i == 12 else 0, fb=1 if i == 12 else 0))
        gap = 50.0 if i == 11 else 16.7
        t += gap
    lines.append("[ca-prof] skip t_ms=%d reason=pump-busy n=3" % t)
    lines.append("[ca-prof-sum] t_ms=%d win_ms=1000 fps=19.0" % t)
    return "\n".join(lines) + "\n", scene


class ReportTest(unittest.TestCase):
    def test_parse(self):
        text, _ = build_log()
        frames, skips, sums = r.parse_guest(text)
        self.assertEqual(len(frames), 23)
        self.assertEqual([s["reason"] for s in skips], ["idle", "pump-busy"])
        self.assertEqual(len(sums), 1)
        self.assertEqual(frames[10]["declined"], "presentation-animation")

    def test_timeline_windows(self):
        text, last_scene = build_log()
        mh = "\n".join("[iwm-prof] frame=%d uploads=0 upload_us=0 decode_us=40 acquire_us=300 submit_us=700 "
                       "total_us=%d retire_us=1" % (i, 20000 if i == 15 else 4000) for i in range(1, last_scene + 1))
        tl = ("100.000 go acc=0 lines=1 alive=1\n"
              "101.000 waited acc=1 lines=9 alive=1\n"
              "101.002 tap:720:3000 acc=1 lines=10 alive=1 gf=3 mhf=3\n"
              "103.002 sleep:2 acc=2 lines=40 alive=1 gf=22 mhf=22\n"
              "103.100 shot:modal acc=2 lines=40 alive=1\n"
              "ctl-timeout tap 1 1\n")
        stats = r.report(text, mh, tl, worst_n=2)
        by = {w["window"]: w for w in stats}
        self.assertIn("#2 tap:720:3000", by)
        tap = by["#2 tap:720:3000"]
        self.assertEqual(tap["captures"], 20)
        self.assertEqual(tap["new"], 19)
        self.assertEqual(by["#1 waited"]["captures"], 3)
        self.assertGreater(tap["anim_fps"], 50.0)
        # the first frame after the idle run is not an interval; the decline
        # makes one 33.4 ms interval, the hitch one 50 ms interval
        self.assertAlmostEqual(tap["max_ms"], 50.0, places=3)
        self.assertAlmostEqual(tap["p50_ms"], 16.7, places=3)
        self.assertEqual(tap["declines"], {"presentation-animation": 1})
        self.assertEqual(tap["skips"], {"pump-busy": 3})
        self.assertEqual(tap["fallback_frames"], 1)
        self.assertEqual(round(tap["worst"][0]["interval_ms"], 1), 50.0)
        self.assertAlmostEqual(tap["worst"][1]["interval_ms"], 33.4, places=3)
        self.assertEqual(tap["slowest"][0]["total_us"], 12000)
        self.assertEqual(tap["slowest"][0]["helper"]["total_us"], 20000)
        self.assertEqual(tap["helper_max_us"], 20000)
        out = io.StringIO()
        r.render(stats, out)
        s = out.getvalue()
        self.assertIn("== #2 tap:720:3000", s)
        self.assertIn("interval=50.0ms", s)
        self.assertIn("declined=presentation-animation", s)
        self.assertIn("helper total=20000us", s)
        self.assertIn("wait=8000", s)

    def test_bursts_without_timeline(self):
        text, _ = build_log()
        stats = r.report(text)
        self.assertEqual(len(stats), 2)
        self.assertEqual(stats[0]["captures"], 3)
        self.assertEqual(stats[1]["captures"], 20)

    def test_main_no_frames(self):
        import tempfile
        with tempfile.NamedTemporaryFile("w", suffix=".log", delete=False) as fh:
            fh.write("nothing\n")
        try:
            self.assertEqual(r.main([fh.name]), 1)
        finally:
            os.unlink(fh.name)


if __name__ == "__main__":
    unittest.main()
