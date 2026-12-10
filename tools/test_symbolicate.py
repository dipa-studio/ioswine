#!/usr/bin/env python3
"""Unit tests for tools/symbolicate.py and its integration with ca_prof_report.py and hunt.py."""
import io
import json
import os
import sys
import tempfile
import unittest

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, TOOLS_DIR)
sys.path.insert(0, os.path.join(TOOLS_DIR, "overnight"))

import symbolicate as sym_mod  # noqa: E402
import ca_prof_report as ca_rep  # noqa: E402
import hunt  # noqa: E402


SAMPLE_NEW_LOG = """\
=== ioswine launch start=1796833000 app=feather ===
classic GPU scanout requested; candidate=abd78d187849ac2ba54e34cf7b9f7be14859623a78fce9edc5cbd0afe0111bbf
[dyld] image base=0x100000000 end=0x101524000 slide=0x0 path=/data/local/tmp/ioswine/Feather.app/Feather
[dyld] image base=0x300000000 end=0x300300000 slide=0x300000000 path=/data/local/tmp/ioswine/libsystem_kernel.dylib
[dyld] image base=0x310000000 end=0x310200000 slide=0x310000000 path=/data/local/tmp/ioswine/Feather.app/Frameworks/Foo.framework/Foo
[lsk] ioswine-067 2026-11-18
[ca-prof] t_ms=1000 frame=1 gap_ms=0.0 pre_us=100 walk_us=100 encode_us=100 raster_us=0 pix_us=0 upload_us=0 upload_bytes=0 submit_us=10 wait_us=0 post_us=5 total_us=315 nodes=10 draws=5 fallback=0 declined=- anim=0 src=pump out=new scene=1 uploads=0 coalesced=0 rpc_us=100

[lsk CRASH] sig=0x000000000000000b pc=0x00000001834f68cc lr=0x000000018355cd58 sp=0x0000007b00001000 fp=0x0000007b00001080 tid=0x0000000000001234 fault=0x0000000000000008 x0=0x0 x8=0x0 x9=0x0 x16=0x0
[lsk PC] 0x00000001834f68cc (CoreFoundation base=0x1834f0000 +0x68cc)
[lsk LR] 0x000000018355cd58 (CoreFoundation base=0x1834f0000 +0x6cd58)
[lsk REGS] x19=0x0 x20=0x0 x21=0x0 x22=0x0 x23=0x0 x24=0x0 x25=0x0
  [lsk frame] lr=0x0000000310001234 fp=0x0000007b00001080 (Foo base=0x310000000 +0x1234)
  [lsk frame] lr=0x0000000100004560 fp=0x0000007b000010c0 (Feather base=0x100000000 +0x4560)
[lsk DUMP] tid=0x0000000000001234 tsd3=0x0000000000000303 pc=0x00000001834f68cc lr=0x000000018355cd58 x0=0x0 x1=0x0 x16=0x0
  lr=0x0000000310001234 (Foo base=0x310000000 +0x1234)
=== ioswine launch exit=139 duration=4s ===
"""

SAMPLE_TRUSTD_LOG = """\
=== ioswine launch start=1796748578 app=bundle-claude ===
trust-broker: app pid=100 uid=0 daemon pid=200 uid=282
[trust-launch] declare: helper-local listener
[lsk CRASH] sig=0x0000000000000005 pc=0x000000018f0db090 lr=0x000000018f0db090 sp=0x7000 fp=0x7010 tid=0x200 fault=0x18f0db090 x0=0x0
  [lsk frame] lr=0x0000ea81989a0c3c fp=0x7010
  [lsk frame] lr=0x2bb90100044c5c fp=0x7020
=== ioswine launch exit=133 duration=3s ===
"""


class SymbolicateTest(unittest.TestCase):
    def _make_cached_sym(self, tmpdir):
        cpath = os.path.join(tmpdir, "symcache.json")
        seed = {
            "dsc": {
                "0x1834f68cc": {"module": "CoreFoundation", "sym": "___CFCheckCFInfoPACSignature", "off": 4},
                "0x18355cd58": {"module": "CoreFoundation", "sym": "__CFBundleCopyLocalizedString", "off": 88},
                "0x18f0db090": {"module": "libsystem_c.dylib", "sym": "___abort", "off": 184},
                "0x1989a0c3c": {"module": "CFNetwork", "sym": "+[NSURLSession _sessionWithConfiguration:]", "off": 2156},
            },
            "macho": {},
        }
        with open(cpath, "w", encoding="utf-8") as f:
            json.dump(seed, f)
        return sym_mod.Symbolizer(cache_path=cpath, jobs=1), cpath

    def test_strip_pac(self):
        self.assertEqual(sym_mod.strip_pac(0x000000018f0db090), 0x18f0db090)
        self.assertEqual(sym_mod.strip_pac(0x4dfe81989a0c3c), 0x1989a0c3c)
        # 48-bit PAC pointer with top 16 bits zero (bits 39..47 hold PAC)
        self.assertEqual(sym_mod.strip_pac(0x0000ea81989a0c3c), 0x1989a0c3c)
        self.assertEqual(sym_mod.strip_pac(0x0000f4818f0dafd8), 0x18f0dafd8)
        # Loader base must stay untouched
        self.assertEqual(sym_mod.strip_pac(0x7000012990), 0x7000012990)

    def test_parse_and_symbolicate_new_format(self):
        with tempfile.TemporaryDirectory() as td:
            sym, _ = self._make_cached_sym(td)
            res = sym_mod.symbolize_log(SAMPLE_NEW_LOG, sym=sym, include_dumps=True, path="test.log")
            self.assertEqual(res["meta"]["app"], "feather")
            self.assertEqual(len(res["crashes"]), 1)
            c = res["crashes"][0]
            self.assertEqual(c["sig_name"], "SIGSEGV")
            self.assertEqual(c["sym_frames"][0]["display"], "CoreFoundation!___CFCheckCFInfoPACSignature+4")
            self.assertEqual(c["sym_frames"][1]["display"], "CoreFoundation!__CFBundleCopyLocalizedString+88")
            self.assertEqual(c["sym_frames"][2]["display"], "Foo+0x1234")
            self.assertEqual(c["sym_frames"][3]["display"], "Feather+0x4560")
            self.assertEqual(len(res["dumps"]), 1)
            self.assertEqual(res["dumps"][0]["sym_frames"][2]["display"], "Foo+0x1234")
            txt = sym_mod.format_log_report(res, include_dumps=True)
            self.assertIn("SIGSEGV", txt)
            self.assertIn("Foo+0x1234", txt)
            self.assertIn("SIGQUIT thread dumps (1 threads)", txt)

    def test_trustd_detection_and_index(self):
        with tempfile.TemporaryDirectory() as td:
            sym, cpath = self._make_cached_sym(td)
            p1 = os.path.join(td, "run-1.log")
            p2 = os.path.join(td, "run-2.log")
            with open(p1, "w", encoding="utf-8") as f:
                f.write(SAMPLE_NEW_LOG)
            with open(p2, "w", encoding="utf-8") as f:
                f.write(SAMPLE_TRUSTD_LOG)
            out_md = os.path.join(td, "crash-index.md")
            ranked, md = sym_mod.build_crash_index([p1, p2], sym, out_md=out_md)
            self.assertEqual(len(ranked), 2)
            self.assertIn("trustd+0x44c5c", md)
            self.assertIn("CFNetwork!+[NSURLSession _sessionWithConfiguration:]", md)
            self.assertTrue(os.path.exists(out_md))

    def test_ca_prof_report_integration(self):
        with tempfile.TemporaryDirectory() as td:
            _sym, cpath = self._make_cached_sym(td)
            logp = os.path.join(td, "guest.log")
            with open(logp, "w", encoding="utf-8") as f:
                f.write(SAMPLE_NEW_LOG)
            buf = io.StringIO()
            old_out = sys.stdout
            try:
                sys.stdout = buf
                rc = ca_rep.main([logp, "--symbolicate", "--symcache", cpath, "--json"])
            finally:
                sys.stdout = old_out
            self.assertEqual(rc, 0)
            data = json.loads(buf.getvalue())
            self.assertIn("windows", data)
            self.assertIn("symbolicated", data)
            self.assertEqual(len(data["symbolicated"]["crashes"]), 1)
            self.assertEqual(data["symbolicated"]["crashes"][0]["sig_name"], "SIGSEGV")

    def test_hunt_integration(self):
        parsed = hunt.parse_guest(SAMPLE_NEW_LOG)
        self.assertEqual(len(parsed["dyld"]), 3)
        self.assertEqual(parsed["dyld"][2]["base"], 0x310000000)
        self.assertEqual(len(parsed["crashes"]), 1)
        self.assertIs(hunt.Symbolizer, sym_mod.Symbolizer)
        self.assertIs(hunt.demangle, sym_mod.demangle)


if __name__ == "__main__":
    unittest.main()
