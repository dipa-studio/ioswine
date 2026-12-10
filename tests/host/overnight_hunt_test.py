"""Host tests for tools/overnight/hunt.py (parsing, safety rules, symbolication, --dry-run end to end).

Run from the repo root: python3 -B tests/host/overnight_hunt_test.py
No device access: the end-to-end test uses --dry-run, which replays recorded zeus logs.
"""
import json
import os
import random
import shutil
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "tools/overnight"))
import hunt  # noqa: E402

DIGEST = "4a958a8c3afb530cbbc2ea0a21b185e360940b6e75e948bc078190fd32b480c5"
LSK = os.path.join(ROOT, "build/092-rc0/lsk-rc1.dylib")
HAVE_VENDOR = os.path.isdir(os.path.join(ROOT, "vendor-local/apps"))
HAVE_RECORDED = os.path.exists(os.path.join(ROOT, "build/092-tg-chat-crash/run.log"))
TMP = os.path.join("/tmp/opencode" if os.path.isdir("/tmp/opencode") else tempfile.gettempdir())


def read(path):
    with open(path) as f:
        return f.read()


def tmpdir(name):
    d = tempfile.mkdtemp(prefix="ovn-%s-" % name, dir=TMP)
    return d


class Parsing(unittest.TestCase):
    def test_crash_block_with_trap(self):
        log = "\n".join([
            "[ca-layers] accepted frame=1 windows=1",
            "[lsk CRASH] sig=0x0000000000000005 pc=0x00000001a47db050 lr=0x00000001a47db050 sp=0x1 fp=0x2 "
            "tid=0x3 fault=0x00000001a47db050 x0=0x0",
            "  [lsk frame] lr=0x00000001a47631dc fp=0x1",
            "  [lsk frame] lr=0x00000001aa7c22f4 fp=0x2",
            "[lsk ALLREGS] x08=0x0",
            "  [lsk frame] lr=0x00000001be0281e4 fp=0x3",
            "[lsk TRAP msg] failed to find the main CADisplay",
            "*** Terminating app due to uncaught exception 'NSInvalidArgumentException', reason: 'invalid range (minimum: 30.00 maximum: 0.00)'",
            "[lsk] unimplemented: ___ptrace (caller: 0x0000000300012345)",
            "[gap] kind=sysctl name=kern.foo extra=1",
            "[gap] kind=mig name=task_info",
            "[ca-layers] declined reason=layer-transform layer=_ASDisplayLayer",
            "[trust-bridge] unsupported operation=0x0000000000000071",
            "[trust-bridge] op=8 result=5",
            "[trust-bridge] op=3 result=0",
            "[tlv] /data/local/tmp/ioswine/Telegram.app/Telegram: 3 descriptors, template 0x100d0f310 init 0 total 8",
        ])
        g = hunt.parse_guest(log)
        self.assertEqual(len(g["crashes"]), 1)
        c = g["crashes"][0]
        self.assertEqual(c["pc"], 0x1a47db050)
        self.assertEqual(c["frames"][:3], [0x1a47631dc, 0x1aa7c22f4, 0x1be0281e4])
        self.assertEqual(c["trap"], "failed to find the main CADisplay")
        self.assertEqual(g["exceptions"][0][0], "NSInvalidArgumentException")
        self.assertIn("___ptrace", g["unimpl"])
        self.assertIn("kind=sysctl name=kern.foo", g["gaps"])
        self.assertIn("kind=mig name=task_info", g["gaps"])
        self.assertIn("reason=layer-transform layer=_ASDisplayLayer", g["declines"])
        self.assertIn("0x0000000000000071", g["tb_unsup"])
        self.assertEqual(list(g["tb_op"]), ["op=8 result=5"])
        self.assertEqual(g["acc"], 1)
        self.assertEqual(g["tlv"][0][1], 0x100d0f310)

    def test_mh_and_timeline_hang(self):
        mh = hunt.parse_mh("IWM1 device: x\n[iwm-prof] frame=1 uploads=0 total_us=16000\n"
                           "[iwm-prof] frame=2 uploads=0 total_us=20000\nIWM1 device: again\n")
        self.assertEqual(mh["frame_ms"], [16.0, 20.0])
        self.assertEqual(mh["reinit"], 1)
        tl = "\n".join([
            "100.0 go acc=0 lines=1 alive=1 gf=0 mhf=0",
            "105.0 tap:1:1 acc=1 lines=9 alive=1 gf=1 mhf=40",
            "107.0 swipe:1:1:1:900:200 acc=1 lines=9 alive=1 gf=1 mhf=40",
            "109.0 tap:5:5 acc=1 lines=9 alive=1 gf=1 mhf=40",
            "111.0 swipe:6:900:1000:900:250 acc=1 lines=9 alive=1 gf=1 mhf=40",
            "112.0 tap:5:5 acc=1 lines=9 alive=1 gf=1 mhf=40",
            "116.0 sleep:4 acc=1 lines=9 alive=1 gf=1 mhf=40",
        ])
        marks = hunt.parse_timeline(tl)
        self.assertEqual(marks[1]["fr"], 40)
        h = hunt.detect_hang(marks)
        self.assertIsNotNone(h)
        self.assertTrue(h["log_quiet"])
        self.assertEqual(h["frame"], 40)
        # metal-helper frames advancing while the guest log stays silent: not a hang (validate-1 false positive)
        moving = tl.replace("112.0 tap:5:5 acc=1 lines=9 alive=1 gf=1 mhf=40", "112.0 tap:5:5 acc=1 lines=9 alive=1 gf=1 mhf=97")
        moving = moving.replace("116.0 sleep:4 acc=1 lines=9 alive=1 gf=1 mhf=40", "116.0 sleep:4 acc=1 lines=9 alive=1 gf=1 mhf=99")
        self.assertIsNone(hunt.detect_hang(hunt.parse_timeline(moving)))
        # taps alone on a static screen are not a hang
        self.assertIsNone(hunt.detect_hang(hunt.parse_timeline(tl.replace("swipe:1:1:1:900:200", "tap:9:9")
                                                               .replace("swipe:6:900:1000:900:250", "tap:8:8"))))
        # legacy timelines (no gf/mhf) only count sparse guest log lines: never a hang
        legacy = "\n".join(" ".join(ln.split()[:5]) for ln in tl.splitlines())
        self.assertIsNone(hunt.parse_timeline(legacy)[1]["fr"])
        self.assertIsNone(hunt.detect_hang(hunt.parse_timeline(legacy)))

    def test_run_frames_from_metal_helper(self):
        # validate-1 0001-aidoku-cold: one sparse guest line, three helper frames -> 3 frames, launch OK
        guest = "[ca-layers] accepted frame=1 windows=1 nodes=7 draws=2\n"
        mh = "IWM1 device: x\nIWM2 layer frame=1 draws=19\nIWM2 layer frame=2 draws=21\nIWM2 layer frame=3 draws=24\n"
        self.assertEqual(hunt.run_frames(guest, mh), 3)
        self.assertEqual(hunt.run_frames("[ca-layers] accepted frame=320 windows=2\n", ""), 320)
        self.assertEqual(hunt.run_frames("", "[iwm-prof] frame=7 uploads=0 total_us=1\n"), 7)
        self.assertEqual(hunt.run_frames("", ""), 0)

    def test_screens(self):
        white = bytes([250]) * (hunt.TW * hunt.TH)
        spin = bytearray(white)
        for y in range(95, 100):
            for x in range(43, 47):
                spin[y * hunt.TW + x] = 90
        res = hunt.classify_screens("NoSuchApp", [("a", white), ("b", bytes(spin)), ("c", white)])
        self.assertTrue(res["blank"])
        self.assertTrue(res["spinner"])
        res = hunt.classify_screens("NoSuchApp", [("a", white), ("b", white), ("c", white)])
        self.assertTrue(res["identical"])
        self.assertFalse(res["spinner"])
        # a single change (validate-1 monkey: caret blink / fade-out) is not a spinner
        res = hunt.classify_screens("NoSuchApp", [("a", white), ("b", white), ("c", bytes(spin))])
        self.assertFalse(res["spinner"])
        caret = bytearray(white)
        for y in range(10, 13):
            caret[y * hunt.TW + 20] = 0
        res = hunt.classify_screens("NoSuchApp", [("a", white), ("b", bytes(caret)), ("c", white)])
        self.assertFalse(res["spinner"])

    def test_png_roundtrip(self):
        d = tmpdir("png")
        try:
            w, h = 7, 5
            rgb = bytes(v for y in range(h) for x in range(w)
                        for v in (x * 30 % 256, y * 50 % 256, (x + y) * 20 % 256))
            p = os.path.join(d, "t.png")
            hunt.write_png(p, w, h, rgb)
            with open(p, "rb") as f:
                self.assertEqual(hunt._png_decode_py(f.read()), (w, h, rgb))
        finally:
            shutil.rmtree(d)


class Safety(unittest.TestCase):
    def test_clone_rules(self):
        ok = ["sleep:1", "tap:720:480", "swipe:6:1600:1100:1600:250", "swipe:720:1800:720:900:300", "shot:x"]
        hunt.validate_actions(ok, clone=True, account=True)
        for bad in ("tap:720:2900", "swipe:700:700:700:700:900", "swipe:1300:600:200:600:200",
                    "swipe:720:2000:720:3000:200", "tap:1:1;rm", "type:hello"):
            with self.assertRaises(ValueError, msg=bad):
                hunt.validate_actions([bad], clone=True, account=True)
        hunt.validate_actions(["tap:720:2907"], clone=False, account=False)

    def test_flows_json_valid_and_clone_flows_safe(self):
        flows = hunt.load_flows(os.path.join(ROOT, "tools/overnight/flows.json"))
        names = {f["name"] for f in flows}
        for n in ("aidoku-add-source-sheet", "ddg-passwords-sheet", "telegram-three-chats", "speedtest-reject-go",
                  "youtube-use-without-login", "overcast-tabs", "spotify-welcome", "messenger-welcome"):
            self.assertIn(n, names)
        for f in flows:
            if f["home"]:
                for a in f["actions"]:
                    p = a.split(":")
                    if p[0] in ("tap", "swipe"):
                        ys = [int(p[2])] if p[0] == "tap" else [int(p[2]), int(p[4])]
                        self.assertTrue(all(y < hunt.BOTTOM_LIMIT for y in ys), a)
        for app in ("Spotify", "Messenger"):
            self.assertIsNone(hunt.APPS[app][2], "%s must only use fresh homes" % app)
            self.assertTrue(hunt.APPS[app][3])
            self.assertTrue(all(f["home"] is None for f in flows if f["app"] == app))

    def test_monkey_seeded_and_safe(self):
        a = hunt.monkey_actions(random.Random("1:1:Telegram:monkey"), True)
        b = hunt.monkey_actions(random.Random("1:1:Telegram:monkey"), True)
        self.assertEqual(a, b)
        n = sum(1 for x in a if hunt.is_input(x))
        self.assertTrue(40 <= n <= 80)
        for i in range(300):
            hunt.validate_monkey(hunt.monkey_actions(random.Random(i), True), True)
            hunt.validate_monkey(hunt.monkey_actions(random.Random(i), False), False)

    def test_plan_never_monkeys_on_clone(self):
        class A:
            scenarios = "cold,monkey,relaunch,flows"
        flows = hunt.load_flows(os.path.join(ROOT, "tools/overnight/flows.json"))
        for app in hunt.APPS:
            for p in hunt.plan_app(app, 1, A, flows, "1", {"bundle-telegram", "bundle-gemini", "bundle-discord",
                                                          "bundle-aidoku", "bundle-opencode"}):
                if p["scenario"] in ("monkey", "cold"):
                    self.assertIsNone(p["home"])
                if p["scenario"].startswith("relaunch"):
                    self.assertFalse(any(hunt.is_input(x) for x in p["actions"]))

    def test_phone_rejects_unsafe(self):
        for verb, args in (("shell", ("ls",)), ("root", ("rm -rf / ; reboot",)), ("root", ("cat a | sh",)),
                           ("root", ("echo 'x'",)), ("root", ("a", "b"))):
            with self.assertRaises(ValueError):
                hunt.phone(verb, *args)


@unittest.skipUnless(HAVE_VENDOR and hunt.tool("llvm-objdump"), "vendor-local apps / llvm-objdump missing")
class Symbols(unittest.TestCase):
    def setUp(self):
        self.d = tmpdir("sym")
        self.sym = hunt.Symbolizer(os.path.join(self.d, "c.json"), LSK if os.path.exists(LSK) else None)

    def tearDown(self):
        shutil.rmtree(self.d)

    def test_tlv_anchor(self):
        imgs = self.sym.image_map([("/data/local/tmp/ioswine/Telegram.app/Frameworks/TelegramUIFramework.framework/"
                                    "TelegramUIFramework", 0x322466dc0)])
        self.assertEqual(self.sym.symbolize(0x31e9ff9d4, imgs)[1], "TelegramUIFramework+0x39ff9d4")

    def test_maps_anchor_new_apps(self):
        rows, want = [], []
        apps = {"Spotify": ["Spotify", "Frameworks/SpotifyShared.framework/SpotifyShared",
                            "Frameworks/RiveRuntime.framework/RiveRuntime"],
                "Messenger": ["Messenger", "Frameworks/LightSpeedCore.framework/LightSpeedCore",
                              "Frameworks/RTCAndSpark.framework/RTCAndSpark"]}
        lo = 0x340000000
        for app, rels in apps.items():
            ldir = os.path.join(ROOT, "vendor-local/apps", hunt.APPS[app][1][0])
            if not os.path.isdir(ldir):
                self.skipTest("%s host copy missing" % app)
            for rel in rels:
                info = self.sym.macho_info(os.path.join(ldir, rel))
                dev = "/data/local/tmp/ioswine/%s.app/%s" % (app, rel)
                rows.append("7000000000-7000100000 r--p 00000000 fd:2e 1 %s" % dev)
                rows.append("%x-%x r-xp 00000000 fd:2e 1 %s" % (lo, lo + info["text_size"], dev))
                want.append((lo + 0x1234, os.path.basename(rel)))
                lo += (info["end"] - info["start"] + 0x4000000) & ~0x3fff
        imgs = self.sym.image_map([], "\n".join(rows))
        self.assertEqual(len(imgs), 6)
        for addr, name in want:
            shown, tok = self.sym.symbolize(addr, imgs)
            self.assertTrue(shown.startswith(name), (shown, name))

    @unittest.skipUnless(os.path.exists(LSK), "lsk-rc1 missing")
    def test_lsk(self):
        shown, tok = self.sym.symbolize(0x300053028, [])
        self.assertTrue(tok.startswith("lsk!"), shown)


@unittest.skipUnless(HAVE_RECORDED, "recorded zeus logs missing")
class DryRun(unittest.TestCase):
    def run_hunt(self, out, *extra, env=None):
        old = dict(os.environ)
        if env:
            os.environ.update(env)
        try:
            return hunt.main(["--dry-run", "--payload-digest", DIGEST, "--lsk", LSK, "--seed", "5", "--out", out]
                             + list(extra))
        finally:
            os.environ.clear()
            os.environ.update(old)

    def test_end_to_end(self):
        out = tmpdir("dry")
        try:
            rc = self.run_hunt(out, "--apps", "Telegram,YouTube,SpeedTest,Aidoku,Spotube5,Spotify,Messenger",
                               "--rounds", "1")
            self.assertEqual(rc, 0)
            with open(os.path.join(out, "findings.json")) as f:
                data = json.load(f)
            report = read(os.path.join(out, "report.md"))
            self.assertIn("## Per-app health", report)
            self.assertEqual(data["meta"]["stop_reason"], "rounds done")
            apps = {h["app"] for h in data["health"]}
            self.assertEqual(apps, {"Telegram", "YouTube", "SpeedTest", "Aidoku", "Spotube5", "Spotify", "Messenger"})
            kinds = {f["kind"] for f in data["findings"]}
            for k in ("crash", "blank-screen", "trust-unsupported"):
                self.assertIn(k, kinds)
            crashes = [f for f in data["findings"] if f["kind"] == "crash"]
            self.assertTrue(all(len(f["frames"]) == 5 for f in crashes))
            scores = [f["score"] for f in data["findings"]]
            self.assertEqual(scores, sorted(scores, reverse=True))
            if hunt.shutil.which("ipsw") and os.path.exists(hunt.DSC):
                self.assertTrue(any("FBSDisplayMonitor" in fr for f in crashes for fr in f["frames"]), crashes)
                self.assertTrue(any("Flutter+0x" in fr for f in crashes for fr in f["frames"]), crashes)
            # every phone access went through dev.sh push/pull/root
            for ln in read(os.path.join(out, "phone-audit.log")).splitlines():
                self.assertRegex(ln, r" bash tools/dev\.sh (push|pull|root) ")
            # fake device left clean (stage dirs, job files, .ovn removed)
            self.assertTrue(read(os.path.join(out, "dryrun-device-check.txt")).startswith("runs="))
            self.assertIn("leftovers=0", read(os.path.join(out, "dryrun-device-check.txt")))
            # monkey never ran on a logged-in clone
            for r in json.loads(read(os.path.join(out, "runs.json"))):
                if r["scenario"] == "monkey":
                    self.assertEqual(r["home"], "fresh")
                self.assertTrue(r["shots"] or r.get("infra_fail"), r["label"])
        finally:
            shutil.rmtree(out)

    def test_low_battery_stops(self):
        out = tmpdir("bat")
        try:
            self.run_hunt(out, "--apps", "SpeedTest", "--rounds", "1", "--max-pause-min", "0",
                          env={"IOSWINE_OVN_FAKE_STATUS": "capacity=20,bstatus=Discharging"})
            data = json.loads(read(os.path.join(out, "findings.json")))
            self.assertIn("battery 20%", data["meta"]["stop_reason"])
            self.assertEqual(data["meta"]["runs"], 0)
            self.assertIn("leftovers=0", read(os.path.join(out, "dryrun-device-check.txt")))
        finally:
            shutil.rmtree(out)

    def test_hot_phone_and_stop_file(self):
        out = tmpdir("stop")
        stop = os.path.join(out, "STOP")
        old = hunt.STOP_FILE
        try:
            hunt.STOP_FILE = stop
            open(stop, "w").close()
            self.run_hunt(out, "--apps", "SpeedTest", "--rounds", "1")
            data = json.loads(read(os.path.join(out, "findings.json")))
            self.assertIn("stop file", data["meta"]["stop_reason"])
            os.remove(stop)
            out2 = os.path.join(out, "hot")
            self.run_hunt(out2, "--apps", "SpeedTest", "--rounds", "1", "--max-pause-min", "0",
                          env={"IOSWINE_OVN_FAKE_STATUS": "temp=455"})
            data = json.loads(read(os.path.join(out2, "findings.json")))
            self.assertIn("temp 45.5C", data["meta"]["stop_reason"])
        finally:
            hunt.STOP_FILE = old
            shutil.rmtree(out)


    def test_transient_adb_failures_are_retried(self):
        out = tmpdir("flaky")
        try:
            rc = self.run_hunt(out, "--apps", "SpeedTest", "--rounds", "1", "--scenarios", "cold,flows",
                               env={"IOSWINE_OVN_FAKE_FAIL": "status:5,pack:2,pull:1,push:1"})
            self.assertEqual(rc, 0)
            data = json.loads(read(os.path.join(out, "findings.json")))
            self.assertEqual(data["meta"]["stop_reason"], "rounds done")
            self.assertEqual(data["meta"]["runs"], 2)
            self.assertTrue(any("unreachable" in ev for ev in data["hygiene"]), data["hygiene"])
            self.assertTrue(any("reachable again" in ev for ev in data["hygiene"]), data["hygiene"])
            runs = json.loads(read(os.path.join(out, "runs.json")))
            self.assertTrue(all(r["shots"] and not r.get("infra_fail") for r in runs))
            self.assertIn("rc=255", read(os.path.join(out, "phone-audit.log")))
        finally:
            shutil.rmtree(out)

    def test_persistent_unreachable_stops_after_limit(self):
        out = tmpdir("down")
        try:
            hunt.VSLEPT = 0.0
            self.run_hunt(out, "--apps", "SpeedTest", "--rounds", "1",
                          env={"IOSWINE_OVN_FAKE_FAIL": "status:always"})
            data = json.loads(read(os.path.join(out, "findings.json")))
            self.assertIn("unreachable for >10 min", data["meta"]["stop_reason"])
            self.assertGreaterEqual(hunt.VSLEPT, 600)
        finally:
            shutil.rmtree(out)

    def test_reanalyze_offline(self):
        out = tmpdir("re")
        try:
            self.run_hunt(out, "--apps", "SpeedTest,Overcast", "--rounds", "1", "--scenarios", "cold,monkey")
            audit = read(os.path.join(out, "phone-audit.log"))
            before = json.loads(read(os.path.join(out, "findings.json")))
            old_fake = hunt.PHONE_FAKE
            self.assertIsNone(old_fake)
            rc = hunt.main(["--reanalyze", out])
            self.assertEqual(rc, 0)
            after = json.loads(read(os.path.join(out, "findings.json")))
            self.assertEqual(read(os.path.join(out, "phone-audit.log")), audit)  # no phone access
            self.assertTrue(os.path.exists(os.path.join(out, "report.orig.md")))
            self.assertIn("reanalyzed", after["meta"]["stop_reason"])
            self.assertEqual(after["meta"]["runs"], before["meta"]["runs"])
            self.assertEqual({f["sig"] for f in after["findings"]}, {f["sig"] for f in before["findings"]})
        finally:
            shutil.rmtree(out)


VALIDATE1 = os.path.join(ROOT, "build/overnight/validate-1")


@unittest.skipUnless(os.path.isdir(os.path.join(VALIDATE1, "runs")), "build/overnight/validate-1 missing")
class Validate1(unittest.TestCase):
    """First live zeus run: Aidoku/Overcast rendered fine, but sparse guest log lines were counted as
    frames (launch-fail frames=1, hangs) and a caret blink was called a spinner."""

    def test_false_positives_gone(self):
        out = tmpdir("v1")
        try:
            dst = os.path.join(out, "v1")
            shutil.copytree(VALIDATE1, dst)
            self.assertEqual(hunt.main(["--reanalyze", dst]), 0)
            data = json.loads(read(os.path.join(dst, "findings.json")))
            kinds = {f["kind"] for f in data["findings"]}
            for k in ("launch-fail", "hang", "spinner", "no-frames"):
                self.assertNotIn(k, kinds)
            # the real problem stays: the flow's '+' tap (y=290) missed, the sheet never opened
            stuck = [f for f in data["findings"] if f["kind"] == "stuck"]
            self.assertEqual([f["sig"] for f in stuck], ["stuck|Aidoku|flow"])
            for h in data["health"]:
                self.assertEqual(h["launch_ok_pct"], 100, h)
            runs = json.loads(read(os.path.join(dst, "runs.json")))
            self.assertTrue(all(r["frames"] >= 3 for r in runs), [(r["label"], r["frames"]) for r in runs])
        finally:
            shutil.rmtree(out)


@unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("sh"), "needs a Linux /proc")
class OvnScript(unittest.TestCase):
    """ovn.sh on the host with its paths rewritten into a temp dir: fast status, precise kill."""

    def test_status_kill_teardown_fast(self):
        import subprocess
        import time
        d = tmpdir("ovnsh")
        procs = []
        try:
            top = os.path.join(d, "top")
            base = os.path.join(top, ".ovn")
            os.makedirs(os.path.join(base, "st/r/home"))
            os.makedirs(os.path.join(base, "out"))
            os.makedirs(os.path.join(top, "home/bundle-x"))
            script = os.path.join(base, "ovn.sh")
            with open(script, "w") as f:
                f.write(read(os.path.join(ROOT, "tools/overnight/ovn.sh")).replace("/data/local/tmp/ioswine", top))
            procs.append(subprocess.Popen(["sleep", "300"], cwd=os.path.join(base, "st/r")))
            procs.append(subprocess.Popen(["sleep", "301"], env=dict(os.environ, HOME=os.path.join(base, "st/r/home"))))
            procs.append(subprocess.Popen([os.path.join(base, "hostpresent"), "302"], executable=shutil.which("sleep")))
            bystander = subprocess.Popen(["sleep", "303"], cwd=top)  # not ours: must survive
            procs.append(bystander)
            time.sleep(0.3)

            def ovn(*a):
                t0 = time.time()
                p = subprocess.run(["sh", script] + list(a), stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                return p.returncode, p.stdout.decode(), time.time() - t0
            rc, out, dt = ovn("status", "X")
            st = dict(ln.split("=", 1) for ln in out.splitlines() if "=" in ln)
            self.assertEqual(st["leftovers"], "3", out)
            self.assertEqual(st["stages"], "1")
            self.assertIn("bundle-x", st["homes"])
            self.assertLess(dt, 2.0)
            rc, out, dt = ovn("kill")
            self.assertEqual(out.count("killed pid="), 3, out)
            self.assertLess(dt, 2.0)
            time.sleep(0.1)
            for p in procs[:3]:
                self.assertIsNotNone(p.poll())
            self.assertIsNone(bystander.poll())
            rc, out, dt = ovn("status", "X")
            self.assertIn("leftovers=0", out)
            rc, out, dt = ovn("teardown")
            self.assertIn("teardown ok", out)
            self.assertLess(dt, 2.0)
            self.assertFalse(os.path.exists(base))
            self.assertTrue(os.path.isdir(os.path.join(top, "home/bundle-x")))
        finally:
            for p in procs:
                if p.poll() is None:
                    p.kill()
                p.wait()
            shutil.rmtree(d)


if __name__ == "__main__":
    unittest.main(verbosity=2)
