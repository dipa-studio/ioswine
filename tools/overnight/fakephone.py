"""Dry-run stand-in for tools/dev.sh used by hunt.py --dry-run.

Emulates the device side of push/pull/root for the commands hunt.py issues (ovn.sh install/status/
kill/clean/pack/drop/dropphome/teardown and run.sh @job) on a host directory that mirrors
/data/local/tmp/ioswine. Runs replay recorded logs and screenshots from earlier zeus sessions.
"""
import glob
import gzip
import hashlib
import io
import math
import os
import shlex
import shutil
import subprocess
import tarfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
DEV_DIR = "/data/local/tmp/ioswine"
CACHE = os.path.join(ROOT, "build/overnight/.dryrun-cache")
FAKE_HOMES = ["bundle-aidoku", "bundle-discord", "bundle-gemini", "bundle-opencode", "bundle-telegram"]
USER_LOG_APPS = {"spotube5": "Spotube5", "telegram": "Telegram", "discord": "Discord", "youtube": "YouTube",
                 "aidoku": "Aidoku", "duckduckgo": "DuckDuckGo", "gemini": "Gemini"}


def _read(p):
    try:
        with open(p, "rb") as f:
            return f.read().decode("utf-8", "replace")
    except OSError:
        return ""


def catalog():
    """app -> [source]; source = {name, guest, mh, trustd, sockets, pngs}."""
    S = {}

    def add(app, name, guest, mh="", trustd="", sockets="", pngs=()):
        if guest:
            S.setdefault(app, []).append({"name": name, "guest": guest, "mh": mh, "trustd": trustd,
                                          "sockets": sockets, "pngs": [p for p in pngs if os.path.exists(p)]})
    d = os.path.join(ROOT, "build/092-rc0/tg-rc1")
    for pfx in ("xiaomi", "official"):
        add("Telegram", "tg-rc1/" + pfx, _read("%s/%s-guest.log" % (d, pfx)), _read("%s/%s-mh.log" % (d, pfx)),
            _read("%s/%s-trustd.log" % (d, pfx)), _read("%s/%s-sockets.txt" % (d, pfx)),
            sorted(glob.glob("%s/%s-*.png" % (d, pfx))))
    d = os.path.join(ROOT, "build/092-spinner-diag")
    for pfx, app in (("discord", "Discord"), ("reddit", "RedditApp"), ("youtube", "YouTube"),
                     ("claude", "Claude"), ("chatgpt", "ChatGPT")):
        add(app, "spinner-diag/" + pfx, _read("%s/%s-guest.log" % (d, pfx)), "",
            _read("%s/%s-trustd.log" % (d, pfx)), _read("%s/%s-sockets.txt" % (d, pfx)), ["%s/%s.png" % (d, pfx)])
    d = os.path.join(ROOT, "build/092-realworld-repro")
    for pfx, app, pngs in (("telegram_chat", "Telegram", ["tg-before", "tg-after-tap1"]),
                           ("youtube_live", "YouTube", ["yt-10s", "yt-20s"]),
                           ("discord_live", "Discord", ["dc-12s"]),
                           ("speedtest_tap", "SpeedTest", ["st-consent", "st-after-reject", "st-after-go"])):
        add(app, "realworld/" + pfx, _read("%s/%s-guest.log" % (d, pfx)), pngs=["%s/%s.png" % (d, p) for p in pngs])
    for p in sorted(glob.glob(os.path.join(d, "user-logs/*.log"))):
        t = _read(p)
        first = t.split("\n", 1)[0]
        if "app=" not in first:
            continue
        key = first.split("app=", 1)[1].split()[0].replace("bundle-", "")
        if key in USER_LOG_APPS:
            add(USER_LOG_APPS[key], "user-logs/" + os.path.basename(p), t)
    # run.log keeps only log tails; borrow the [tlv] image anchors of the same Telegram 13.5 build (the loader
    # layout is deterministic: identical templates in every recorded run) so dry runs exercise app symbols.
    tlv = [ln for ln in _read(os.path.join(ROOT, "build/092-rc0/tg-rc1/official-guest.log")).splitlines()
           if ln.startswith("[tlv] ")]
    d = os.path.join(ROOT, "build/092-tg-chat-crash")
    cur, buf = None, list(tlv)
    for ln in _read(os.path.join(d, "run.log")).splitlines() + ["=== TG end"]:
        if ln.startswith("=== TG "):
            if cur:
                add("Telegram", "tg-chat-crash/" + cur, "\n".join(buf), pngs=["%s/%s.png" % (d, cur)])
            cur, buf = ln.split()[2], list(tlv)
        else:
            buf.append(ln)
    return S


def _png_to_ppmgz(png):
    os.makedirs(CACHE, exist_ok=True)
    st = os.stat(png)
    key = hashlib.sha1(("%s|%d|%d" % (png, st.st_size, int(st.st_mtime))).encode()).hexdigest()[:16]
    out = os.path.join(CACHE, key + ".ppm.gz")
    if not os.path.exists(out):
        if shutil.which("magick"):
            ppm = subprocess.run(["magick", png, "-depth", "8", "ppm:-"], stdout=subprocess.PIPE, check=True).stdout
        else:
            import hunt  # stdlib decoder fallback
            w, h, rgb = hunt.read_png(png)
            ppm = b"P6\n%d %d\n255\n" % (w, h) + rgb
        with gzip.open(out + ".tmp", "wb", compresslevel=1) as f:
            f.write(ppm)
        os.replace(out + ".tmp", out)
    with open(out, "rb") as f:
        return f.read()


def _synthetic_ppmgz(app):
    os.makedirs(CACHE, exist_ok=True)
    out = os.path.join(CACHE, "synthetic-%s.ppm.gz" % app)
    if not os.path.exists(out):
        h = hashlib.sha1(app.encode()).digest()
        w, hgt = 1080, 2400
        rows = []
        for y in range(hgt):
            c = h[0:3] if (y // 120) % 2 else bytes((250, 250, 250))
            rows.append(bytes(c) * w)
        with gzip.open(out, "wb", compresslevel=1) as f:
            f.write(b"P6\n%d %d\n255\n" % (w, hgt) + b"".join(rows))
    with open(out, "rb") as f:
        return f.read()


class FakePhone:
    def __init__(self, devdir, apps, seed):
        self.dev = devdir
        self.apps = apps
        self.seed = str(seed)
        os.makedirs(self.dev, exist_ok=True)
        self.sources = catalog()
        self.use = {}
        self.runs = 0

    def path(self, remote):
        if not remote.startswith(DEV_DIR):
            raise ValueError("fake device path outside %s: %s" % (DEV_DIR, remote))
        return self.dev + remote[len(DEV_DIR):]

    @property
    def base(self):
        return os.path.join(self.dev, ".ovn")

    def fail(self, key):
        """IOSWINE_OVN_FAKE_FAIL="status:2,pack:1,pull:1" makes the first N such calls fail with rc 255
        (adb hiccup); a count of 'always' fails every call."""
        if not hasattr(self, "fails"):
            self.fails = {}
            for kv in os.environ.get("IOSWINE_OVN_FAKE_FAIL", "").split(","):
                if ":" in kv:
                    k, v = kv.split(":", 1)
                    self.fails[k] = 1 << 30 if v == "always" else int(v)
        if self.fails.get(key, 0) > 0:
            self.fails[key] -= 1
            return True
        return False

    def handle(self, verb, args):
        key = verb
        if verb == "root":
            c = shlex.split(args[0])
            key = c[2] if len(c) > 2 and c[1].endswith("/ovn.sh") else "root"
        if self.fail(key):
            return 255, "error: closed\n"
        if verb == "push":
            src, name = args[0], args[1] if len(args) > 1 else os.path.basename(args[0])
            shutil.copy(src, os.path.join(self.dev, name))
            return 0, "pushed %s/%s\n" % (DEV_DIR, name)
        if verb == "pull":
            src = self.path(args[0])
            if not os.path.exists(src):
                return 1, "adb: error: remote object '%s' does not exist\n" % args[0]
            shutil.copy(src, args[1])
            return 0, "1 file pulled\n"
        cmd = shlex.split(args[0])
        try:
            rc, out = self.root(cmd)
        except Exception as e:  # noqa: BLE001
            rc, out = 1, "fake error: %r\n" % (e,)
        return rc, out + "[exit %d]\n" % rc

    def root(self, cmd):
        if cmd[:2] == ["mkdir", "-p"] and "install" in cmd:
            os.makedirs(os.path.join(self.base, "out"), exist_ok=True)
            os.makedirs(os.path.join(self.base, "phome"), exist_ok=True)
            for p in glob.glob(os.path.join(self.dev, ".ovn-*")):
                n = os.path.basename(p)[5:]
                if not n.startswith("job-"):
                    os.replace(p, os.path.join(self.base, n))
            return 0, " ".join(sorted(os.listdir(self.base))) + "\n"
        if len(cmd) >= 3 and cmd[0] == "sh" and cmd[1].endswith("/.ovn/ovn.sh"):
            return self.ovn(cmd[2], cmd[3:])
        if cmd[:2] == ["cd", DEV_DIR + "/.ovn"] and cmd[3:5] == ["sh", "run.sh"]:
            return self.run(self.path(cmd[5][1:]))
        return 127, "fake: unsupported root command %s\n" % cmd

    def ovn(self, sub, a):
        b = self.base
        if sub == "status":
            st = {"capacity": "87", "bstatus": "Charging", "temp": "331", "free_kb": "9437184"}
            for kv in os.environ.get("IOSWINE_OVN_FAKE_STATUS", "").split(","):
                if "=" in kv:
                    k, v = kv.split("=", 1)
                    st[k] = v
            stages = [d for d in os.listdir(b) if os.path.isdir(os.path.join(b, d)) and d not in ("out", "phome")] \
                if os.path.isdir(b) else []
            lines = ["%s=%s" % kv for kv in st.items()]
            lines += ["leftovers=0", "stages=%d" % len(stages), "cand=1",
                      "apps= " + " ".join(sorted({e[0].split("/")[0] for e in self.apps.values()})),
                      "homes= " + " ".join(FAKE_HOMES)]
            return 0, "\n".join(lines) + "\n"
        if sub == "kill":
            return 0, ""
        if sub == "clean":
            for d in os.listdir(b):
                if os.path.isdir(os.path.join(b, d)) and d not in ("out", "phome"):
                    shutil.rmtree(os.path.join(b, d))
            return 0, ""
        if sub == "pack":
            label = a[0]
            files = sorted(glob.glob(os.path.join(b, "out", label + "-*")))
            with tarfile.open(os.path.join(b, "pk-%s.tgz" % label), "w:gz", compresslevel=1) as tf:
                for f in files:
                    tf.add(f, arcname="./" + os.path.basename(f))
            return 0, ""
        if sub == "drop":
            for f in glob.glob(os.path.join(b, "out", a[0] + "-*")) + [os.path.join(b, "pk-%s.tgz" % a[0])]:
                if os.path.exists(f):
                    os.remove(f)
            return 0, ""
        if sub == "dropphome":
            shutil.rmtree(os.path.join(b, "phome", a[0]), ignore_errors=True)
            return 0, ""
        if sub == "teardown":
            shutil.rmtree(b, ignore_errors=True)
            for p in glob.glob(os.path.join(self.dev, ".ovn-*")):
                os.remove(p)
            return 0, "teardown ok\n"
        return 2, "fake ovn: unknown %s\n" % sub

    def pick(self, app):
        srcs = self.sources.get(app)
        if not srcs:
            return None
        k = self.use.get(app, 0)
        self.use[app] = k + 1
        off = int(hashlib.sha1((self.seed + app).encode()).hexdigest(), 16) % len(srcs)
        return srcs[(k + off) % len(srcs)]

    def run(self, jobpath):
        env, actions = {}, []
        with open(jobpath) as f:
            job_lines = f.read().splitlines()
        for ln in job_lines:
            if ln.startswith("set -- "):
                actions = shlex.split(ln[7:])
            elif "=" in ln:
                k, v = ln.split("=", 1)
                env[k] = (shlex.split(v) or [""])[0]
        label = env["LABEL"]
        app = next(n for n, e in self.apps.items() if env["EXE"].endswith("/" + e[0]))
        stage = os.path.join(self.base, label)
        os.makedirs(os.path.join(stage, "r"), exist_ok=True)
        if env.get("PHOME"):
            ph = os.path.join(self.base, "phome", env["PHOME"])
            os.makedirs(ph, exist_ok=True)
            with open(os.path.join(ph, "launches"), "a") as f:
                f.write(label + "\n")
        src = self.pick(app)
        if src is None:
            frames = "\n".join("[ca-layers] accepted frame=%d windows=1 nodes=40 draws=12" % i for i in range(1, 9))
            src = {"name": "synthetic", "guest": "[lsk] ioswine-067 synthetic\n" + frames + "\n",
                   "mh": "\n".join("[iwm-prof] frame=%d uploads=1 upload_us=50 total_us=%d" % (i, 9000 + 700 * (i % 5))
                                   for i in range(1, 30)) + "\n",
                   "trustd": "", "sockets": "", "pngs": []}
        out = os.path.join(self.base, "out")
        os.makedirs(out, exist_ok=True)
        A = src["guest"].count("[ca-layers] accepted")
        crashed = "[lsk CRASH]" in src["guest"] or "*** Terminating app" in src["guest"]
        n = len(actions) + 1
        ramp = max(1, int(0.3 * n))
        die_at = int(0.6 * n) if crashed else n + 1
        t, k, shots, tl = 1000.0, 0, 0, []
        alive = True
        for i, a in enumerate(["go"] + actions):
            if a.startswith("sleep:"):
                t += float(a[6:])
            elif a.startswith("tap:") or a.startswith("swipe:"):
                t += 0.05
            if i >= die_at:
                alive = False
            if A >= 10 or src["name"] == "synthetic":
                acc = min(i, die_at)  # healthy source: a frame after every action
            else:
                acc = min(A, int(math.ceil(A * min(i, die_at) / float(ramp)))) if A else 0
            tl.append("%.2f %s acc=%d lines=%d alive=%d gf=%d mhf=%d" % (
                t, a, min(acc, 1), 50 + 3 * min(i, die_at), int(alive), acc, acc))
            if a.startswith("shot:"):
                if src["pngs"]:
                    data = _png_to_ppmgz(src["pngs"][shots % len(src["pngs"])])
                else:
                    data = _synthetic_ppmgz(app)
                shots += 1
                with open(os.path.join(out, "%s-%s.ppm.gz" % (label, a[5:])), "wb") as f:
                    f.write(data)
        tl.append("%.2f end acc=%d lines=%d alive=%d gf=%d mhf=%d" % (
            t + 0.5, min(acc, 1), 50 + 3 * n, int(alive), acc, acc))
        files = {"guest.log": src["guest"], "mh.log": src["mh"], "trustd.log": src["trustd"],
                 "sockets.txt": src["sockets"], "timeline.txt": "\n".join(tl) + "\n",
                 "hp.log": "", "relay.log": "replay source %s\n" % src["name"]}
        for k_, v in files.items():
            with io.open(os.path.join(out, "%s-%s" % (label, k_)), "w", encoding="utf-8") as f:
                f.write(v)
        shutil.rmtree(stage)
        os.remove(jobpath)
        self.runs += 1
        return 0, "=== %s alive=%d crash=%d acc=%d dec=%d ===\n" % (
            label, int(alive), src["guest"].count("lsk CRASH"), A, src["guest"].count("ca-layers] declined"))

    def close(self):
        leftovers = []
        for root, dirs, files in os.walk(self.dev):
            for n in dirs + files:
                leftovers.append(os.path.relpath(os.path.join(root, n), self.dev))
        with open(os.path.join(os.path.dirname(self.dev), "dryrun-device-check.txt"), "w") as f:
            f.write("runs=%d leftovers=%d\n" % (self.runs, len(leftovers)))
            for p in leftovers:
                f.write(p + "\n")
        shutil.rmtree(self.dev, ignore_errors=True)
