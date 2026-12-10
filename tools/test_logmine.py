#!/usr/bin/env python3
"""Host unit tests for tools/logmine.py."""

import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import logmine


class LogMineTests(unittest.TestCase):
    def test_normalize_shields_nserror_and_strips_dynamic(self):
        raw = (
            "2026-12-09 16:18:06.609 DuckDuckGo[10926:11101] Could not create sandbox extension. "
            'Error: Error Domain=NSPOSIXErrorDomain Code=45 "Operation not supported" '
            "ptr=0x51b53b6e0 uuid=12345678-1234-5678-1234-567812345678"
        )
        tmpl, kind = logmine.normalize_line(raw)
        self.assertEqual(kind, "nserror")
        self.assertIn("Error Domain=NSPOSIXErrorDomain Code=45", tmpl)
        self.assertIn("<UUID>", tmpl)
        self.assertNotIn("10926", tmpl)
        self.assertNotIn("0x51b53b6e0", tmpl)

    def test_normalize_crash_and_exception(self):
        cr = "[lsk CRASH] sig=0x000000000000000b pc=0x00000001834f68cc lr=0x000000018355cd58 sp=0x74ce3df910"
        tmpl, kind = logmine.normalize_line(cr)
        self.assertEqual(kind, "crash_pc")
        self.assertEqual(tmpl, "[lsk CRASH] sig=0xb pc=0x1834f68cc")

        exc = (
            "*** Terminating app due to uncaught exception 'NSInvalidArgumentException', "
            "reason: '-[IOSwineMetalCommandQueue getGPUPriority]: unrecognized selector sent to instance 0x51b53b6e0'"
        )
        tmpl2, kind2 = logmine.normalize_line(exc)
        self.assertEqual(kind2, "exception")
        self.assertIn("getGPUPriority", tmpl2)
        self.assertIn("<ADDR>", tmpl2)

    def test_normalize_gap_and_decline(self):
        g = "[gap] kind=syscall name=mach.task_info detail=flavor:18 caller=0x18001234"
        tmpl, kind = logmine.normalize_line(g)
        self.assertEqual(kind, "gap")
        self.assertEqual(tmpl, "[gap] kind=syscall name=mach.task_info detail=flavor:18")

        d = "[ca-layers] declined reason=shadow layer=CALayer"
        tmpl2, kind2 = logmine.normalize_line(d)
        self.assertEqual(kind2, "decline")
        self.assertEqual(tmpl2, "[ca-layers] declined reason=shadow class=CALayer")

    def test_end_to_end_scoring_and_synthetic_turnip(self):
        with tempfile.TemporaryDirectory() as td:
            p1 = os.path.join(td, "run-1796800001.log")
            p2 = os.path.join(td, "run-1796800002.log")
            with open(p1, "w") as fh:
                fh.write("=== ioswine launch start=1796800001 app=bundle-testapp ===\n")
                fh.write("direct Android Vulkan HAL vk0: /data/local/tmp/ioswine/.iwm.AAA/turnip.so\n")
                fh.write("direct Android Vulkan HAL vk0: /data/local/tmp/ioswine/.iwm.AAA/turnip.so\n")
                for _ in range(40):
                    fh.write("kIOSurfaceMethodRemoveValue failed: e00002c7\n")
                fh.write("[lsk CRASH] sig=0x000000000000000b pc=0x00000001834f68cc lr=0x1\n")
                fh.write("=== ioswine launch exit=139 duration=5s ===\n")
            with open(p2, "w") as fh:
                fh.write("=== ioswine launch start=1796800002 app=bundle-testapp ===\n")
                fh.write("direct Android Vulkan HAL vk0: /data/local/tmp/ioswine/.iwm.BBB/turnip.so\n")
                fh.write("IWC1 complete generation=1 frame=1 released=0 latch_ns=1000000000 present_fence=true\n")
                fh.write("IWC1 complete generation=1 frame=2 released=1 latch_ns=1016666666 present_fence=true\n")
                fh.write("=== ioswine launch exit=143 duration=40s ===\n")

            runs = logmine.discover_runs(td, {"all"}, [p1, p2])
            self.assertEqual(len(runs), 2)
            clusters, _, _, _ = logmine.process_runs(runs)
            scored = logmine.score_clusters(runs, clusters)
            tmpls = [r["template"] for r in scored]
            self.assertIn("[lsk CRASH] sig=0xb pc=0x1834f68cc", tmpls)
            self.assertIn("[synthetic] metal-helper Turnip Vulkan HAL re-initialized mid-run (>=2x)", tmpls)
            self.assertTrue(any("kIOSurfaceMethodRemoveValue failed" in t for t in tmpls))
            r1 = next(r for r in runs if r.exit_code == 139)
            r2 = next(r for r in runs if r.exit_code == 143)
            self.assertTrue(r1.crashed)
            self.assertTrue(r1.zero_frames)
            self.assertFalse(r2.crashed)
            self.assertAlmostEqual(r2.fps_median, 60.0, delta=1.0)


if __name__ == "__main__":
    unittest.main()
