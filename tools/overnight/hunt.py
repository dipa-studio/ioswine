#!/usr/bin/env python3
"""Overnight bug hunter for zeus: loops the 18 target apps through cold launch, seeded monkey,
relaunch (persistence) and scripted flows, parses every run into findings with stable
signatures, symbolicates crashes and writes a deduplicated report.

All phone access goes through phone(); --dry-run swaps in a fake that replays recorded logs.
See tools/overnight/README.md.
"""
import argparse
import bisect
import datetime
import glob
import gzip
import json
import os
import random
import re
import shlex
import shutil
import signal
import statistics
import struct
import subprocess
import sys
import tarfile
import time
import zlib

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
HERE = os.path.dirname(os.path.abspath(__file__))
DEV_DIR = "/data/local/tmp/ioswine"
BASE = DEV_DIR + "/.ovn"
DSC = os.path.join(ROOT, "vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e")
DSC_LO, DSC_HI = 0x180000000, 0x180000000 + 0x140000000
LSK_BASE = 0x300000000
SCREEN_W, SCREEN_H = 1440, 3200
BOTTOM_LIMIT = int(SCREEN_H * 0.88)     # bottom 12% (send bars) never touched on clones
ACCOUNT_ZONE_MAX_Y = int(SCREEN_H * 0.58)  # monkey on account apps stays above keyboards/send bars
STOP_FILE = os.path.join(ROOT, "build/overnight/STOP")

# name -> device exe (relative to DEV_DIR), local .app dirs (symbolication), clone home, account app.
# Account apps: monkey stays in the top 58% (never reaches keyboards or send bars) and never long-presses
# (no Paste callouts), so no text can be typed or pasted.
APPS = {
    "Aidoku":      ("Aidoku.app/Aidoku", ["aidoku-0.9-4/x/Payload/Aidoku.app"], "bundle-aidoku", False),
    "YouTube":     ("YouTube.app/YouTube", ["com.google.ios.youtube-21.49.5/x/Payload/YouTube.app"], None, False),
    "Telegram":    ("Telegram.app/Telegram", ["ph.telegra.Telegraph-13.5/x/Payload/Telegram.app",
                                              "Telegram-10.0.3-build26855/x/Payload/Telegram.app"], "bundle-telegram", True),
    "Discord":     ("Discord.app/Discord", ["com.hammerandchisel.discord-357.0/x/Payload/Discord.app"], "bundle-discord", True),
    "DuckDuckGo":  ("DuckDuckGo.app/DuckDuckGo", ["com.duckduckgo.mobile.ios-7.249.0/x/Payload/DuckDuckGo.app"], None, False),
    "RedditApp":   ("RedditApp.app/RedditApp", ["com.reddit.Reddit-2026.48.1/x/Payload/RedditApp.app"], None, True),
    "Claude":      ("Claude.app/Claude", ["claude-1.261204.19/x/Payload/Claude.app"], None, True),
    "ChatGPT":     ("ChatGPT.app/ChatGPT", ["chatgpt-1.2026.328/x/Payload/ChatGPT.app"], None, True),
    "Gemini":      ("Gemini.app/Gemini", ["com.google.gemini-1.2026.4770304/x/Payload/Gemini.app"], "bundle-gemini", True),
    "OpenCode":    ("OpenCode.app/OpenCode", ["opencode-mobile-1.0.2/x/Payload/OpenCode.app"], "bundle-opencode", True),
    "Overcast":    ("Overcast.app/Overcast", ["fm.overcast.overcast-2026.12/x/Payload/Overcast.app"], None, False),
    "SpeedTest":   ("SpeedTest.app/SpeedTest", ["com.ookla.speedtest-7.1.3/x/Payload/SpeedTest.app"], None, False),
    "AIDA64":      ("AIDA64.app/AIDA64", ["com.finalwire.aida64-2.01/x/Payload/AIDA64.app"], None, False),
    "Feather":     ("Feather.app/Feather", ["feather-2.9.0/x/Payload/Feather.app"], None, False),
    "Yattee":      ("Yattee.app/Yattee", ["yattee-1.5.1/x/Payload/Yattee.app"], None, False),
    "Spotube5":    ("Spotube5.app/stable", ["spotube-5.1.2/x/Payload/stable.app"], None, False),
    "Spotube":     ("Spotube.app/Spotube", ["spotube-6.2.0/x/Payload/Spotube.app"], None, False),
    "PlatformCTS": ("PlatformCTS.app/PlatformCTS", [], None, False),
    "Spotify":     ("Spotify.app/Spotify", ["com.spotify.client-9.2.6/x/Payload/Spotify.app"], None, True),
    "Messenger":   ("Messenger.app/Messenger", ["com.facebook.Messenger-590.0.0/x/Payload/Messenger.app"], None, True),
}

SEVERITY = {
    "crash": 10, "uncaught-exception": 10, "trap": 9, "launch-fail": 8, "relaunch-regression": 8,
    "no-frames": 8, "hang": 7, "blank-screen": 6, "helper-reinit": 6, "helper-pipe": 6,
    "spinner": 5, "stuck": 3, "unimplemented": 3, "gap": 2, "trust-unsupported": 2,
    "trust-op-error": 2, "trust-service-error": 2, "dnssd-unsupported": 1, "ca-decline": 1,
    "runner": 2,
}

LOG = None
ARGS = None


def log(msg):
    line = "%s %s" % (datetime.datetime.now().strftime("%H:%M:%S"), msg)
    print(line, flush=True)
    if LOG:
        with open(LOG, "a") as f:
            f.write(line + "\n")


# --------------------------------------------------------------------------------------------
# Phone access: the ONLY place that talks to zeus.
# --------------------------------------------------------------------------------------------
SAFE_ROOT_CMD = re.compile(r"^[A-Za-z0-9_./@:=,&+ -]+$")
PHONE_FAKE = None
PHONE_AUDIT = None


def phone(verb, *args, timeout=300):
    """Run `bash tools/dev.sh <verb> <args...>` (push|pull|root). Returns (rc, output)."""
    if verb not in ("push", "pull", "root"):
        raise ValueError("phone(): verb %r not allowed" % verb)
    if verb == "root" and (len(args) != 1 or not SAFE_ROOT_CMD.match(args[0])):
        raise ValueError("phone(): unsafe root command %r" % (args,))
    argv = ["bash", "tools/dev.sh", verb] + list(args)
    t0 = time.time()
    if PHONE_FAKE is not None:
        rc, out = PHONE_FAKE.handle(verb, list(args))
    else:
        # own process group: on timeout the whole dev.sh/adb tree is killed, so no orphan adb holds the pipe
        p = subprocess.Popen(argv, cwd=ROOT, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, start_new_session=True)
        try:
            raw, _ = p.communicate(timeout=timeout)
            out = raw.decode("utf-8", "replace")
            rc = p.returncode
            m = re.search(r"\[exit (\d+)\]\s*$", out)
            if verb == "root" and m:
                rc = int(m.group(1))
        except subprocess.TimeoutExpired:
            try:
                os.killpg(p.pid, signal.SIGKILL)
            except OSError:
                pass
            raw, _ = p.communicate()
            out = raw.decode("utf-8", "replace") + "\n[hunt: timeout after %ds]" % timeout
            rc = 124
    if PHONE_AUDIT:
        with open(PHONE_AUDIT, "a") as f:
            f.write("%s rc=%d dt=%.1fs %s\n" % (datetime.datetime.now().isoformat(timespec="seconds"),
                                                rc, time.time() - t0, shlex.join(argv)))
    return rc, out


VSLEPT = 0.0  # seconds "slept" in --dry-run (sleeps are skipped there but still advance now())


def hsleep(sec):
    global VSLEPT
    if PHONE_FAKE is None:
        time.sleep(sec)
    else:
        VSLEPT += sec


def now():
    return time.time() + VSLEPT


def phone_retry(verb, *args, tries=3, backoff=5, timeout=120):
    """phone() for idempotent commands (status/pack/drop/pull/push/...): retries transient adb failures
    (rc 255, timeouts, device offline) with a linear backoff. Returns the last (rc, output)."""
    rc, out = 1, ""
    for k in range(tries):
        rc, out = phone(verb, *args, timeout=timeout)
        if rc == 0:
            return rc, out
        if k + 1 < tries:
            log("phone %s %s failed rc=%d (try %d/%d), retry in %ds: %s" % (
                verb, " ".join(args)[:80], rc, k + 1, tries, backoff * (k + 1), out.strip()[-120:].replace("\n", " ")))
            hsleep(backoff * (k + 1))
    return rc, out


# --------------------------------------------------------------------------------------------
# Images: PPM read, PNG read/write (stdlib), thumbnails and screen metrics
# --------------------------------------------------------------------------------------------
TW, TH = 90, 200


def read_ppm(data):
    parts = []
    i = 0
    while len(parts) < 4:
        while data[i:i + 1].isspace():
            i += 1
        if data[i:i + 1] == b"#":
            while data[i:i + 1] not in (b"\n", b""):
                i += 1
            continue
        j = i
        while not data[j:j + 1].isspace():
            j += 1
        parts.append(data[i:j])
        i = j
    i += 1
    if parts[0] != b"P6":
        raise ValueError("not P6")
    w, h = int(parts[1]), int(parts[2])
    return w, h, data[i:i + w * h * 3]


def write_png(path, w, h, rgb):
    stride = w * 3
    raw = b"".join(b"\x00" + rgb[y * stride:(y + 1) * stride] for y in range(h))

    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def _png_decode_py(data):
    pos, idat, plte = 8, [], None
    w = h = depth = ctype = 0
    while pos < len(data):
        ln, = struct.unpack(">I", data[pos:pos + 4])
        t = data[pos + 4:pos + 8]
        d = data[pos + 8:pos + 8 + ln]
        pos += 12 + ln
        if t == b"IHDR":
            w, h, depth, ctype, _, _, inter = struct.unpack(">IIBBBBB", d)
            if inter:
                raise ValueError("interlaced png")
        elif t == b"PLTE":
            plte = d
        elif t == b"IDAT":
            idat.append(d)
    raw = zlib.decompress(b"".join(idat))
    ch = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    bpp = max(1, ch * depth // 8)
    stride = (w * ch * depth + 7) // 8
    out, prev, p = [], bytearray(stride), 0
    for _ in range(h):
        f = raw[p]
        line = bytearray(raw[p + 1:p + 1 + stride])
        p += 1 + stride
        if f == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 255
        elif f == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 255
        elif f == 3:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 255
        elif f == 4:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                pr = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 255
        out.append(bytes(line))
        prev = line
    rgb = bytearray()
    for line in out:
        if depth < 8:
            vals = []
            for byte in line:
                for k in range(8 // depth):
                    vals.append((byte >> (8 - depth * (k + 1))) & ((1 << depth) - 1))
            vals = vals[:w]
        else:
            vals = line
        if ctype == 3:
            for v in vals:
                rgb += plte[v * 3:v * 3 + 3]
        elif ctype == 0:
            scale = 255 // ((1 << depth) - 1)
            for v in vals:
                rgb += bytes((v * scale,) * 3)
        elif ctype == 4:
            for i in range(0, len(vals), 2):
                rgb += bytes((vals[i],) * 3)
        elif ctype == 2:
            rgb += vals
        else:
            for i in range(0, len(vals), 4):
                rgb += vals[i:i + 3]
    return w, h, bytes(rgb)


def read_png(path):
    """Returns (w, h, rgb). Uses ImageMagick when present (fast), else a stdlib decoder."""
    if shutil.which("magick"):
        p = subprocess.run(["magick", path, "-depth", "8", "ppm:-"], stdout=subprocess.PIPE,
                           stderr=subprocess.DEVNULL)
        if p.returncode == 0:
            return read_ppm(p.stdout)
    with open(path, "rb") as f:
        return _png_decode_py(f.read())


def thumb(w, h, rgb):
    """TW x TH grey grid; each cell averages 3x3 samples so small spinners still register."""
    out = bytearray(TW * TH)
    xs = [[(((gx * 3 + k) * w) // (TW * 3) + w // (TW * 6)) * 3 for k in range(3)] for gx in range(TW)]
    for gy in range(TH):
        rows = [(((gy * 3 + k) * h) // (TH * 3) + h // (TH * 6)) * w * 3 for k in range(3)]
        for gx in range(TW):
            acc = 0
            for row in rows:
                for x in xs[gx]:
                    o = row + x
                    acc += rgb[o] + rgb[o + 1] + rgb[o + 2]
            out[gy * TW + gx] = acc // 27
    return bytes(out)


def tdiff(a, b, thr=12):
    n, x0, y0, x1, y1 = 0, TW, TH, -1, -1
    for i in range(TW * TH):
        if abs(a[i] - b[i]) > thr:
            n += 1
            x, y = i % TW, i // TW
            x0, y0, x1, y1 = min(x0, x), min(y0, y), max(x1, x), max(y1, y)
    frac = n / float(TW * TH)
    bbox = (x0, y0, x1, y1) if n else None
    return frac, bbox


def uniform_frac(a):
    hist = [0] * 32
    for v in a:
        hist[v >> 3] += 1
    return max(hist) / float(len(a))


def bbox_area(bb):
    return 0 if not bb else (bb[2] - bb[0] + 1) * (bb[3] - bb[1] + 1) / float(TW * TH)


def bbox_overlap(a, b):
    return bool(a and b and a[0] <= b[2] + 2 and b[0] <= a[2] + 2 and a[1] <= b[3] + 2 and b[1] <= a[3] + 2)


IDLE_REFS = {}


def idle_refs(app):
    if app not in IDLE_REFS:
        refs = []
        for p in sorted(glob.glob(os.path.join(HERE, "idle", app, "*.png"))):
            try:
                refs.append((p, thumb(*read_png(p))))
            except Exception as e:  # noqa: BLE001
                log("idle ref %s unreadable: %s" % (p, e))
        IDLE_REFS[app] = refs
    return IDLE_REFS[app]


def classify_screens(app, thumbs):
    """thumbs: list of (name, thumb). Returns dict describing the final screen state."""
    res = {"blank": False, "spinner": False, "identical": False, "idle_ref": None, "bbox": None}
    if not thumbs:
        return res
    last = thumbs[-1][1]
    res["uniform"] = round(uniform_frac(last), 4)
    res["blank"] = res["uniform"] >= 0.97
    for p, ref in idle_refs(app):
        if tdiff(last, ref)[0] < 0.02:
            res["idle_ref"] = os.path.relpath(p, ROOT)
            break
    if len(thumbs) >= 3:
        d1, b1 = tdiff(thumbs[-3][1], thumbs[-2][1])
        d2, b2 = tdiff(thumbs[-2][1], thumbs[-1][1])
        res["d1"], res["d2"] = round(d1, 4), round(d2, 4)
        res["identical"] = d1 == 0 and d2 == 0
        # a spinner keeps animating: both pairs change, in one small region larger than a blinking caret
        small = all(d < 0.02 and bbox_area(b) < 0.03 for d, b in ((d1, b1), (d2, b2)))
        if d1 > 0 and d2 > 0 and small and bbox_overlap(b1, b2) and \
                all(b[2] - b[0] >= 2 and b[3] - b[1] >= 2 for b in (b1, b2)):
            res["spinner"] = True
            res["bbox"] = b1
    return res


# --------------------------------------------------------------------------------------------
# Symbolication (delegated to tools/symbolicate.py)
# --------------------------------------------------------------------------------------------
sys.path.insert(0, os.path.join(ROOT, "tools"))
import symbolicate as _sym  # noqa: E402

tool = _sym.tool
strip_pac = _sym.strip_pac
devkey = _sym.devkey
Symbolizer = _sym.Symbolizer
demangle = _sym.demangle


# --------------------------------------------------------------------------------------------
# Log parsing
# --------------------------------------------------------------------------------------------
RE_CRASH = re.compile(r"\[lsk CRASH\] sig=(0x[0-9a-f]+) pc=(0x[0-9a-f]+) lr=(0x[0-9a-f]+).*?fault=(0x[0-9a-f]+)")
RE_FRAME = re.compile(r"^\s*\[lsk frame\] lr=(0x[0-9a-f]+)")
RE_TRAP = re.compile(r"\[lsk TRAP msg\] (.*)")
RE_EXC = re.compile(r"\*\*\* Terminating app due to uncaught exception '([^']*)', reason: '(.*?)'?\s*$")
RE_UNIMPL = re.compile(r"\[lsk\] unimplemented: (\S+)")
RE_GAP = re.compile(r"\[gap\]\s+(.*)")
RE_KV = re.compile(r"(\w[\w.-]*)=(\"[^\"]*\"|\S+)")
RE_DECL = re.compile(r"\[ca-layers\] declined reason=(\S+)(?: layer=(\S+))?")
RE_ACC = re.compile(r"\[ca-layers\] accepted frame=")
RE_TB_UNSUP = re.compile(r"\[trust-bridge\] unsupported operation=(0x[0-9a-f]+)")
RE_TB_OP = re.compile(r"\[trust-bridge\] op=(\d+) result=(\d+)")
RE_TLV = re.compile(r"\[tlv\] (\S+): \d+ descriptors, template (0x[0-9a-f]+)")
RE_DYLD_IMG = _sym.RE_DYLD_IMG
RE_PROF = re.compile(r"\[iwm-prof\] frame=\d+ .*?total_us=(\d+)")
RE_HEX = re.compile(r"0x[0-9a-fA-F]+")
RE_NUM = re.compile(r"\d+(\.\d+)?")


def norm(s, n=160):
    s = RE_HEX.sub("0x?", s)
    s = RE_NUM.sub("N", s)
    return s.strip()[:n]


RE_CTRL = re.compile(r"[\x00-\x08\x0b-\x1f\x7f\ufffd]")


def printable(s):
    return RE_CTRL.sub("?", s)


def read_text(path):
    try:
        with open(path, "rb") as f:
            return f.read().decode("utf-8", "replace")
    except OSError:
        return ""


def pct(vals, p):
    if not vals:
        return None
    v = sorted(vals)
    return v[min(len(v) - 1, int(round(p / 100.0 * (len(v) - 1))))]


def parse_guest(text):
    lines = text.splitlines()
    r = {"crashes": [], "traps": [], "exceptions": [], "unimpl": {}, "gaps": {}, "declines": {},
         "tb_unsup": {}, "tb_op": {}, "tb_svcerr": 0, "dnssd": 0, "tlv": [], "dyld": [], "acc": 0, "pipe": 0}
    i = 0
    n = len(lines)
    while i < n:
        ln = lines[i]
        m = RE_CRASH.search(ln)
        if m:
            c = {"sig": m.group(1), "pc": int(m.group(2), 16), "lr": int(m.group(3), 16),
                 "fault": int(m.group(4), 16), "frames": [], "trap": None, "line": i}
            j = i + 1
            while j < n and j < i + 80:
                fm = RE_FRAME.match(lines[j])
                if fm:
                    if len(c["frames"]) < 16:
                        c["frames"].append(int(fm.group(1), 16))
                elif c["frames"] and not lines[j].lstrip().startswith("[lsk"):
                    break
                if RE_CRASH.search(lines[j]):
                    break
                tm = RE_TRAP.search(lines[j])
                if tm and not c["trap"]:
                    c["trap"] = tm.group(1).strip()
                j += 1
            # a TRAP message may follow the frame dump
            for k in range(j, min(n, j + 20)):
                if RE_CRASH.search(lines[k]):
                    break
                tm = RE_TRAP.search(lines[k])
                if tm and not c["trap"]:
                    c["trap"] = tm.group(1).strip()
            c["excerpt"] = "\n".join(lines[max(0, i - 4):min(n, i + 12)])
            r["crashes"].append(c)
            i += 1
            continue
        tm = RE_TRAP.search(ln)
        if tm:
            r["traps"].append((tm.group(1).strip(), "\n".join(lines[max(0, i - 6):i + 2])))
        em = RE_EXC.search(ln)
        if em:
            r["exceptions"].append((em.group(1), em.group(2), "\n".join(lines[max(0, i - 3):i + 8])))
        um = RE_UNIMPL.search(ln)
        if um:
            r["unimpl"].setdefault(um.group(1), [0, ln])[0] += 1
        gm = RE_GAP.search(ln)
        if gm:
            kv = dict((k, v.strip('"')) for k, v in RE_KV.findall(gm.group(1)))
            key = "kind=%s name=%s" % (kv.get("kind", "?"), kv.get("name", norm(gm.group(1), 60)))
            r["gaps"].setdefault(key, [0, ln])[0] += 1
        dm = RE_DECL.search(ln)
        if dm:
            key = "reason=%s layer=%s" % (dm.group(1), dm.group(2) or "?")
            r["declines"].setdefault(key, [0, ln])[0] += 1
        if RE_ACC.search(ln):
            r["acc"] += 1
        bm = RE_TB_UNSUP.search(ln)
        if bm:
            r["tb_unsup"].setdefault(bm.group(1), [0, ln])[0] += 1
        om = RE_TB_OP.search(ln)
        if om and om.group(2) != "0":
            key = "op=%s result=%s" % (om.group(1), om.group(2))
            r["tb_op"].setdefault(key, [0, ln])[0] += 1
        if "[trust-bridge] local service error" in ln:
            r["tb_svcerr"] += 1
        if "[dnssd] unsupported" in ln:
            r["dnssd"] += 1
        if "Broken pipe" in ln or "Connection reset" in ln:
            r["pipe"] += 1
        lm = RE_TLV.search(ln)
        if lm:
            r["tlv"].append((lm.group(1), int(lm.group(2), 16)))
        di = RE_DYLD_IMG.search(ln)
        if di:
            r["dyld"].append({
                "base": int(di.group(1), 16),
                "end": int(di.group(2), 16) if di.group(2) else None,
                "slide": int(di.group(3), 16) if di.group(3) else None,
                "path": di.group(4),
            })
        i += 1
    return r


def parse_mh(text):
    prof = [int(m.group(1)) / 1000.0 for m in RE_PROF.finditer(text)]
    reinit = 0
    seen_frame = False
    for ln in text.splitlines():
        if ln.startswith("IWM2 layer frame=") or ln.startswith("[iwm-prof]"):
            seen_frame = True
        elif ln.startswith("IWM1 device:") and seen_frame:
            reinit += 1
    pipe = text.count("Broken pipe") + text.count("Connection reset")
    return {"frame_ms": prof, "reinit": reinit, "pipe": pipe}


def parse_timeline(text):
    """timeline.txt: `<uptime> <action> acc=N lines=N alive=0|1 [gf=N mhf=N]` per step.

    acc counts sparse guest `[ca-layers] accepted` lines (not frames). gf/mhf are the highest frame
    numbers seen so far in the guest log and in the metal-helper log; their max is the step's frame
    counter ("fr"). Legacy timelines without gf/mhf get fr=None."""
    marks = []
    for ln in text.splitlines():
        s = ln.split()
        if len(s) < 5 or not s[2].startswith("acc="):
            continue
        kv = dict(x.split("=", 1) for x in s[2:] if "=" in x)
        try:
            m = {"t": float(s[0]), "a": s[1], "acc": int(kv.get("acc") or 0),
                 "lines": int(kv.get("lines") or 0), "alive": kv.get("alive") == "1", "fr": None}
            if "gf" in kv or "mhf" in kv:
                m["fr"] = max(int(kv.get("gf") or 0), int(kv.get("mhf") or 0))
        except ValueError:
            continue
        marks.append(m)
    return marks


def is_input(a):
    return a.startswith("tap:") or a.startswith("swipe:")


RE_GUEST_FRAME = re.compile(r"\[ca-layers\] accepted frame=(\d+)")
RE_MH_FRAME = re.compile(r"^(?:IWM2 layer|\[iwm-prof\]) frame=(\d+)", re.M)


def run_frames(guest_text, mh_text):
    """Frames the run actually presented: highest frame number in the guest `accepted frame=N` lines
    or the metal-helper `IWM2 layer frame=N` / `[iwm-prof] frame=N` lines, or the number of
    `[iwm-prof]` samples (what tools/zeus-app-smoke.py reports as profile frames)."""
    g = max([int(x) for x in RE_GUEST_FRAME.findall(guest_text)] or [0])
    m = max([int(x) for x in RE_MH_FRAME.findall(mh_text)] or [0])
    return max(g, m, mh_text.count("[iwm-prof] frame="))


def detect_hang(marks, window=10.0, min_inputs=4):
    """Alive, >= window seconds after an input with an unchanged frame counter although >= min_inputs
    further inputs (at least one a swipe/scroll/back gesture) were delivered. Needs the per-step
    frame counter (gf/mhf); legacy timelines only have sparse guest log lines and return None."""
    if not marks or all(m["fr"] is None for m in marks):
        return None
    for i, m in enumerate(marks):
        if not is_input(m["a"]) or not m["alive"] or m["fr"] is None:
            continue
        inputs = swipes = 0
        for j in range(i + 1, len(marks)):
            mj = marks[j]
            if not mj["alive"] or mj["fr"] != m["fr"]:
                break
            if is_input(mj["a"]):
                inputs += 1
                swipes += mj["a"].startswith("swipe:")
            if mj["t"] - m["t"] >= window and inputs >= min_inputs and swipes:
                quiet = mj["lines"] == m["lines"]
                return {"after": m["a"], "t0": m["t"], "secs": round(mj["t"] - m["t"], 1),
                        "inputs": inputs, "log_quiet": quiet, "idx": i, "frame": m["fr"]}
    return None


# --------------------------------------------------------------------------------------------
# Scenario generation and safety
# --------------------------------------------------------------------------------------------
def expand_steps(steps, suffix=""):
    out = []
    for s in steps:
        if isinstance(s, dict) and "repeat" in s:
            for k in range(int(s["repeat"])):
                out += expand_steps(s["steps"], "%s-%d" % (suffix, k + 1))
        elif isinstance(s, str):
            if s.startswith("shot:"):
                out.append(s + suffix)
            elif s == "back":
                out.append("swipe:6:1600:1100:1600:250")
            elif s.startswith("long:"):
                _, x, y = s.split(":")
                out.append("swipe:%s:%s:%s:%s:900" % (x, y, x, y))
            else:
                out.append(s)
        else:
            raise ValueError("bad step %r" % (s,))
    return out


RE_ACTION = re.compile(r"^(tap:\d+:\d+|swipe:\d+:\d+:\d+:\d+:\d+|sleep:\d+(\.\d+)?|shot:[a-z0-9-]+)$")


def validate_actions(actions, clone, account):
    """Raises ValueError when an action list is not allowed for the given home kind."""
    for a in actions:
        if not RE_ACTION.match(a):
            raise ValueError("malformed action %r" % a)
        p = a.split(":")
        if p[0] == "tap":
            x, y = int(p[1]), int(p[2])
            if not (0 <= x < SCREEN_W and 0 <= y < SCREEN_H):
                raise ValueError("tap outside screen %r" % a)
            if clone and y >= BOTTOM_LIMIT:
                raise ValueError("tap in bottom 12%% on logged-in clone: %r" % a)
        elif p[0] == "swipe":
            x1, y1, x2, y2, ms = map(int, p[1:])
            if clone:
                if max(y1, y2) >= BOTTOM_LIMIT:
                    raise ValueError("swipe touching bottom 12%% on logged-in clone: %r" % a)
                if x1 == x2 and y1 == y2:
                    raise ValueError("long-press not allowed on logged-in clone: %r" % a)
                if abs(x2 - x1) > 120 and not (x1 <= 40 and x2 > x1):
                    raise ValueError("horizontal swipe (row actions) not allowed on clone: %r" % a)
    return actions


def validate_monkey(actions, account):
    """Account apps: every touch point stays above ACCOUNT_ZONE_MAX_Y and there are no long-presses."""
    validate_actions(actions, False, account)
    if not account:
        return actions
    for a in actions:
        p = a.split(":")
        if p[0] == "tap" and int(p[2]) > ACCOUNT_ZONE_MAX_Y:
            raise ValueError("monkey tap below account zone: %r" % a)
        if p[0] == "swipe":
            x1, y1, x2, y2, _ms = map(int, p[1:])
            if max(y1, y2) > ACCOUNT_ZONE_MAX_Y:
                raise ValueError("monkey swipe below account zone: %r" % a)
            if (x1, y1) == (x2, y2):
                raise ValueError("monkey long-press on account app: %r" % a)
    return actions


def monkey_actions(rng, account):
    ymin, ymax = 160, (ACCOUNT_ZONE_MAX_Y if account else SCREEN_H - 60)
    n = rng.randint(40, 80)
    acts = ["sleep:12", "shot:m000"]
    shot_every = rng.randint(4, 7)
    for k in range(1, n + 1):
        r = rng.random()
        x = rng.randint(60, SCREEN_W - 60)
        y = rng.randint(ymin, ymax)
        if r < 0.50:
            acts.append("tap:%d:%d" % (x, y))
        elif r < 0.72:
            d = rng.choice([-1, 1]) * rng.randint(400, 1400)
            if not ymin <= y + d <= ymax:
                d = -d
            y2 = min(ymax, max(ymin, y + d))
            if abs(y2 - y) < 200:
                y, y2 = ymin + 100, ymax - 100
            acts.append("swipe:%d:%d:%d:%d:%d" % (x, y, x, y2, rng.randint(120, 400)))
        elif r < 0.78:
            x2 = min(SCREEN_W - 40, max(40, x + rng.choice([-1, 1]) * rng.randint(400, 900)))
            acts.append("swipe:%d:%d:%d:%d:%d" % (x, y, x2, y, rng.randint(150, 350)))
        elif r < 0.90 or account:
            by = rng.randint(max(ymin, 600), min(ymax, 2200))
            acts.append("swipe:6:%d:%d:%d:250" % (by, rng.randint(900, 1200), min(ymax, by + rng.randint(-60, 60))))
        else:
            acts.append("swipe:%d:%d:%d:%d:900" % (x, y, x, y))
        acts.append("sleep:%s" % rng.choice(["0.4", "0.7", "1", "1.5", "2"]))
        if k % shot_every == 0:
            acts.append("shot:m%03d" % k)
    acts += ["sleep:2", "shot:final1", "sleep:1.5", "shot:final2", "sleep:1.5", "shot:final3"]
    # back-swipe end may drift; clamp everything into the screen
    return acts


def cold_actions(secs=25):
    acts = []
    for s in range(1, secs + 1):
        acts.append("sleep:1")
        if s in (5, 15, secs - 2, secs - 1, secs):
            acts.append("shot:c%02d" % s)
    return acts


def relaunch_actions(secs=20):
    acts = []
    for s in range(1, secs + 1):
        acts.append("sleep:1")
        if s in (8, secs - 2, secs - 1, secs):
            acts.append("shot:p%02d" % s)
    return acts


def est_seconds(actions):
    t = 30.0
    for a in actions:
        if a.startswith("sleep:"):
            t += float(a[6:])
        elif is_input(a):
            t += 0.3
            if a.startswith("swipe:"):
                t += int(a.split(":")[5]) / 1000.0
        elif a.startswith("shot:"):
            t += 0.6
    return t


def load_flows(path):
    with open(path) as f:
        data = json.load(f)
    flows = []
    for fl in data.get("flows", []):
        if fl.get("disabled"):
            continue
        app = fl["app"]
        if app not in APPS:
            raise ValueError("flow %s: unknown app %s" % (fl["name"], app))
        home = fl.get("home", "fresh")
        clone = home != "fresh"
        if home == "clone":
            home = APPS[app][2]
            if not home:
                raise ValueError("flow %s: %s has no clone home" % (fl["name"], app))
        acts = expand_steps(fl["steps"])
        validate_actions(acts, clone, APPS[app][3])
        flows.append({"name": fl["name"], "app": app, "home": home if clone else None, "actions": acts,
                      "wait_re": fl.get("wait_re", "-"), "verified": bool(fl.get("verified"))})
    return flows


# --------------------------------------------------------------------------------------------
# Device operations
# --------------------------------------------------------------------------------------------
class Device:
    def __init__(self, args, outdir):
        self.args = args
        self.outdir = outdir
        self.events = []
        self.status = {}

    def ovn(self, *a, timeout=60, tries=3):
        return phone_retry("root", "sh %s/ovn.sh %s" % (BASE, " ".join(a)), timeout=timeout, tries=tries)

    def install(self):
        files = [(os.path.join(HERE, "zeus-run.sh"), ".ovn-run.sh"), (os.path.join(HERE, "ovn.sh"), ".ovn-ovn.sh"),
                 (self.args.hostpresent, ".ovn-hostpresent"), (self.args.relay, ".ovn-relay")]
        if self.args.lsk:
            files.append((self.args.lsk, ".ovn-lsk.dylib"))
        if self.args.metal_helper:
            files.append((self.args.metal_helper, ".ovn-metal-helper"))
        for src, name in files:
            rc, out = phone_retry("push", src, name)
            if rc:
                raise RuntimeError("push %s failed: %s" % (src, out.strip()[-300:]))
        rc, out = phone_retry("root", "mkdir -p %s && sh %s/.ovn-ovn.sh install" % (BASE, DEV_DIR))
        if rc:
            raise RuntimeError("install failed: %s" % out.strip()[-300:])

    def get_status(self):
        rc, out = self.ovn("status", self.args.payload_digest)
        st = {}
        for ln in out.splitlines():
            if "=" in ln and not ln.startswith("["):
                k, v = ln.split("=", 1)
                st[k.strip()] = v.strip()
        self.status = st
        return rc, st

    def event(self, msg):
        log("[hygiene] " + msg)
        self.events.append("%s %s" % (datetime.datetime.now().strftime("%H:%M:%S"), msg))

    def hygiene(self):
        """Returns None to continue, or a stop reason string."""
        waited = 0.0
        down_since = None
        while True:
            if os.path.exists(STOP_FILE):
                return "stop file %s" % os.path.relpath(STOP_FILE, ROOT)
            rc, st = self.get_status()
            if rc or "capacity" not in st:
                # transient adb trouble (rc 255, offline, timeout): wait and retry, stop only if persistent
                if down_since is None:
                    down_since = now()
                down = now() - down_since
                if down >= self.args.max_unreachable_min * 60:
                    self.event("device unreachable for %.0f min (rc=%d) -> stop" % (down / 60, rc))
                    return "device unreachable for >%g min (last rc=%d)" % (self.args.max_unreachable_min, rc)
                self.event("status failed rc=%d after retries; device unreachable %.0fs, retry in 60s" % (rc, down))
                hsleep(60)
                continue
            if down_since is not None:
                self.event("device reachable again after %.0fs" % (now() - down_since))
                down_since = None
            try:
                cap = int(st.get("capacity") or 0)
                temp = int(st.get("temp") or 0) / 10.0
                free_gb = int(st.get("free_kb") or 0) / 1048576.0
            except ValueError:
                return "unparseable status %r" % st
            charging = st.get("bstatus", "") in ("Charging", "Full")
            if int(st.get("leftovers") or 0) or int(st.get("stages") or 0):
                self.event("leftovers=%s stages=%s -> clean" % (st.get("leftovers"), st.get("stages")))
                self.ovn("clean")
            if free_gb < self.args.min_free_gb:
                self.event("free %.2f GB < %.1f GB -> clean" % (free_gb, self.args.min_free_gb))
                self.ovn("clean")
                rc, st = self.get_status()
                if int(st.get("free_kb") or 0) / 1048576.0 < self.args.min_free_gb:
                    return "free space below %.1f GB" % self.args.min_free_gb
            reason = None
            if cap < self.args.min_battery and not charging:
                reason = "battery %d%% not charging" % cap
            elif temp >= self.args.max_temp:
                reason = "battery temp %.1fC" % temp
            if reason is None:
                return None
            if waited >= self.args.max_pause_min * 60:
                return "paused too long: " + reason
            self.event("pause 5 min: " + reason)
            hsleep(300)
            waited += 300

    def run(self, label, app, home, phome, wait_re, actions, rundir):
        exe = "%s/%s" % (DEV_DIR, APPS[app][0])
        home_src = "%s/home/%s" % (DEV_DIR, home) if home else "-"
        lsk = BASE + "/lsk.dylib" if self.args.lsk else "-"
        mh = BASE + "/metal-helper" if self.args.metal_helper else ""
        job = os.path.join(rundir, "job.sh")
        with open(job, "w") as f:
            f.write("DIGEST=%s\nLSK=%s\nLABEL=%s\nEXE=%s\nHOME_SRC=%s\nWAITRE=%s\nPHOME=%s\nMH=%s\nEXTRA_ENV=%s\n"
                    % tuple(shlex.quote(x) for x in (self.args.payload_digest, lsk, label, exe, home_src,
                                                     wait_re or "-", phome or "", mh, self.args.extra_env)))
            f.write("set -- %s\n" % " ".join(shlex.quote(a) for a in actions))
        jname = ".ovn-job-%s.sh" % label
        rc, out = phone_retry("push", job, jname)
        if rc:
            return {"rc": rc, "runner": out, "timeout": False}
        tmo = int(est_seconds(actions) + 150)
        rc, out = phone("root", "cd %s && sh run.sh @%s/%s" % (BASE, DEV_DIR, jname), timeout=tmo)
        res = {"rc": rc, "runner": out, "timeout": rc == 124}
        if rc == 124:
            self.event("%s: runner timeout after %ds -> kill" % (label, tmo))
            self.ovn("kill")
        elif rc:
            self.event("%s: runner rc=%d: %s" % (label, rc, out.strip()[-160:].replace("\n", " ")))
        self.ovn("pack", label)
        local = os.path.join(rundir, "pk.tgz")
        prc, pout = phone_retry("pull", "%s/pk-%s.tgz" % (BASE, label), local)
        self.ovn("drop", label)
        if prc == 0 and os.path.exists(local):
            with tarfile.open(local) as tf:
                for mbr in tf.getmembers():
                    nm = os.path.basename(mbr.name)
                    if not mbr.isfile() or not nm.startswith(label + "-"):
                        continue
                    data = tf.extractfile(mbr).read()
                    with open(os.path.join(rundir, "raw-" + nm[len(label) + 1:]), "wb") as f:
                        f.write(data)
            os.remove(local)
        else:
            res["pull_error"] = pout.strip()[-300:]
        return res

    def teardown(self):
        t0 = time.time()
        rc, out = self.ovn("teardown", timeout=300)
        log("teardown rc=%d in %.1fs" % (rc, time.time() - t0))
        return rc


# --------------------------------------------------------------------------------------------
# Per-run analysis
# --------------------------------------------------------------------------------------------
def inputs_had_no_effect(marks, shots):
    """The last 3 inputs changed nothing: the screenshot taken before the 3rd-last input equals the
    final one and (when the timeline has frame counters) no frame was presented since then."""
    inputs = [i for i, mk in enumerate(marks) if is_input(mk["a"])]
    if len(inputs) < 3:
        return False
    i3 = inputs[-3]
    before = [mk["a"][5:] for mk in marks[:i3] if mk["a"].startswith("shot:")]
    thumbs = {n: t for n, _, t in shots}
    if not before or before[-1] not in thumbs or not shots:
        return False
    if tdiff(thumbs[before[-1]], shots[-1][2])[0] > 0:
        return False
    fr0, fr1 = marks[i3]["fr"], marks[-1]["fr"]
    return fr0 is None or fr1 is None or fr0 == fr1


def finalize_shots(rundir):
    """raw-<name>.ppm.gz -> shots/<name>.png + thumbs. Returns [(name, relpath, thumb)]."""
    shots = []
    os.makedirs(os.path.join(rundir, "shots"), exist_ok=True)
    for p in sorted(glob.glob(os.path.join(rundir, "raw-*.ppm.gz")), key=os.path.getmtime):
        name = os.path.basename(p)[4:-7]
        try:
            with gzip.open(p) as f:
                w, h, rgb = read_ppm(f.read())
            png = os.path.join(rundir, "shots", name + ".png")
            write_png(png, w, h, rgb)
            shots.append((name, os.path.relpath(png, ROOT), thumb(w, h, rgb)))
        except (OSError, ValueError, IndexError, EOFError) as e:
            log("bad screenshot %s: %s" % (p, e))
        os.remove(p)
    have = {n for n, _, _ in shots}
    for png in sorted(glob.glob(os.path.join(rundir, "shots", "*.png"))):
        name = os.path.basename(png)[:-4]
        if name in have:
            continue
        try:  # reanalysis: shots were converted by an earlier pass
            shots.append((name, os.path.relpath(png, ROOT), thumb(*read_png(png))))
        except (OSError, ValueError, IndexError, zlib.error) as e:
            log("bad screenshot %s: %s" % (png, e))
    order = []
    tl = read_text(os.path.join(rundir, "timeline.txt"))
    for ln in tl.splitlines():
        s = ln.split()
        if len(s) > 1 and s[1].startswith("shot:"):
            order.append(s[1][5:])
    if order:
        rank = {n: i for i, n in enumerate(order)}
        shots.sort(key=lambda s: rank.get(s[0], 1 << 20))
    return shots


def analyze_run(meta, rundir, sym):
    for f in glob.glob(os.path.join(rundir, "raw-*")):
        if not f.endswith(".ppm.gz"):
            os.replace(f, os.path.join(rundir, os.path.basename(f)[4:]))
    guest_t = read_text(os.path.join(rundir, "guest.log"))
    mh_t = read_text(os.path.join(rundir, "mh.log"))
    trustd_t = read_text(os.path.join(rundir, "trustd.log"))
    socks = [ln for ln in read_text(os.path.join(rundir, "sockets.txt")).splitlines() if "ESTAB" in ln]
    marks = parse_timeline(read_text(os.path.join(rundir, "timeline.txt")))
    g = parse_guest(guest_t)
    mh = parse_mh(mh_t)
    shots = finalize_shots(rundir)
    scr = classify_screens(meta["app"], [(n, t) for n, _, t in shots])
    m = re.search(r"=== \S+ alive=(\d) crash=(\d+) acc=(\d+) dec=(\d+)", meta.get("runner", ""))
    alive = bool(int(m.group(1))) if m else (marks[-1]["alive"] if marks else False)
    acc = int(m.group(3)) if m else g["acc"]  # sparse guest log lines, not frames
    frames = run_frames(guest_t, mh_t)
    maps_t = read_text(os.path.join(rundir, "maps.txt"))
    images = sym.image_map(g["tlv"], maps_t, dyld_entries=g["dyld"], app_hint=meta["app"]) if g["crashes"] else []
    if g["crashes"]:
        batch_addrs = []
        for c in g["crashes"]:
            batch_addrs.extend([c["pc"], c["lr"]] + c["frames"][:3])
        sym.dsc_batch(batch_addrs)
    app, scen = meta["app"], meta["scenario"]
    shot_paths = [p for _, p, _ in shots]
    last_shots = shot_paths[-3:]
    findings = []

    def add(kind, sig, title, excerpt="", frames=None, shots_=None, count=1, extra=None):
        f = {"kind": kind, "sig": "%s|%s" % (kind, sig), "severity": SEVERITY[kind], "title": printable(title),
             "excerpt": printable(excerpt[:1500]), "frames": frames or [], "shots": shots_ or [], "count": count}
        if extra:
            f.update(extra)
        findings.append(f)

    if not guest_t and not marks:
        add("runner", "no-logs|%s" % app, "%s: run produced no logs (runner rc=%s)" % (app, meta.get("runner_rc")),
            meta.get("runner", "")[-500:])
        return {
            "label": meta["label"], "app": app, "scenario": scen, "flow": meta.get("flow"), "home": meta.get("home"),
            "dir": os.path.relpath(rundir, ROOT), "alive": False, "crashed": False, "acc": 0, "frames": 0,
            "launch_ok": False,
            "infra_fail": True, "hang": False, "first_frame_s": None, "frame_ms_p50": None, "frame_ms_p95": None,
            "sockets": 0, "declines": 0, "screen": {}, "shots": shot_paths, "findings": findings}

    for c in g["crashes"]:
        addrs = [c["pc"], c["lr"]] + c["frames"][:3]
        shown, toks = [], []
        for a in addrs:
            d, t = sym.symbolize(a, images)
            shown.append("0x%x %s" % (a, d))
            toks.append(t)
        dm = demangle([s.split(" ", 1)[1] for s in shown])
        shown = ["%s %s" % (s.split(" ", 1)[0], d) for s, d in zip(shown, dm)]
        sig = "sig=%s pc=%s lr=%s f=%s" % (c["sig"], toks[0], toks[1], ",".join(toks[2:]))
        title = "%s at %s" % ("SIGTRAP" if c["sig"].endswith("5") else "signal " + c["sig"], dm[0])
        if c["trap"]:
            title += " — %s" % c["trap"]
        add("crash", sig, title, c["excerpt"], shown, last_shots, extra={"trap": c["trap"]})
    crash_traps = {c["trap"] for c in g["crashes"] if c["trap"]}
    for msg, ex in g["traps"]:
        if msg not in crash_traps:
            add("trap", norm(msg), "TRAP: " + msg, ex)
    for name, reason, ex in g["exceptions"]:
        add("uncaught-exception", "%s|%s" % (name, norm(reason, 100)), "%s: %s" % (name, reason[:200]), ex, None,
            last_shots)
    for k, (cnt, ln) in g["unimpl"].items():
        add("unimplemented", k, "unimplemented syscall/stub %s" % k, ln, count=cnt)
    for k, (cnt, ln) in g["gaps"].items():
        add("gap", k, "[gap] %s" % k, ln, count=cnt)
    for k, (cnt, ln) in g["declines"].items():
        add("ca-decline", k, "CA layer declined %s" % k, ln, count=cnt)
    for k, (cnt, ln) in g["tb_unsup"].items():
        add("trust-unsupported", k, "[trust-bridge] unsupported operation=%s" % k, ln, count=cnt)
    for k, (cnt, ln) in g["tb_op"].items():
        add("trust-op-error", k, "[trust-bridge] %s" % k, ln, count=cnt)
    if g["tb_svcerr"]:
        add("trust-service-error", "local", "[trust-bridge] local service error", "", count=g["tb_svcerr"])
    if g["dnssd"]:
        add("dnssd-unsupported", "local-only", "[dnssd] unsupported local-only", "", count=g["dnssd"])
    if mh["reinit"]:
        add("helper-reinit", "turnip", "metal-helper Vulkan device re-initialised after first frame",
            "", count=mh["reinit"])
    pipe = g["pipe"] + mh["pipe"] + trustd_t.count("Broken pipe") + trustd_t.count("Connection reset")
    if pipe:
        add("helper-pipe", "broken-pipe", "helper Broken pipe / Connection reset", "", count=pipe)

    crashed = bool(g["crashes"] or g["exceptions"])
    hang = None
    if alive and scen in ("monkey", "flow"):
        hang = detect_hang(marks)
        if hang:
            shot_ctx = shot_paths[-4:]
            add("hang", "%s|%s" % (app, scen if scen != "flow" else "flow:" + meta.get("flow", "")),
                "%s: frame counter stuck at %d for %.0fs after %s (%d inputs%s; %s)" % (
                    app, hang["frame"], hang["secs"], hang["after"], hang["inputs"],
                    ", log quiet" if hang["log_quiet"] else "",
                    scen if scen != "flow" else "flow " + meta.get("flow", "")),
                "", shots_=shot_ctx, extra={"hang": hang})
    if alive and frames == 0 and not crashed:
        add("no-frames", "%s|%s" % (app, scen), "%s: process alive but no presented frame (%s)" % (app, scen), guest_t[-800:],
            shots_=last_shots)
    if scr.get("idle_ref") is None and shots:
        if scr["blank"] and alive:
            add("blank-screen", "%s|%s" % (app, "spinner" if scr["spinner"] else "plain"),
                "%s: final screen %.1f%% uniform%s (%s)" % (app, 100 * scr["uniform"],
                                                            " with spinner" if scr["spinner"] else "", scen),
                "", shots_=last_shots)
        elif scr["spinner"] and alive:
            b = scr["bbox"]
            add("spinner", "%s|%d,%d" % (app, b[0] // 10, b[1] // 20),
                "%s: small region still animating in the last 3 shots (%s)" % (app, scen), "", shots_=last_shots)
        elif scr["identical"] and alive and scen in ("monkey", "flow") and len(marks) > 3 and \
                inputs_had_no_effect(marks, shots):
                add("stuck", "%s|%s" % (app, scen), "%s: last 3 shots identical and last inputs drew nothing (%s)" % (
                    app, scen if scen != "flow" else "flow " + meta.get("flow", "")),
                    "", shots_=last_shots)
    first_frame = None
    go = next((mk["t"] for mk in marks if mk["a"] == "go"), marks[0]["t"] if marks else None)
    for mk in marks:
        if (mk["fr"] if mk["fr"] is not None else mk["acc"]) > 0 and go is not None:
            first_frame = round(mk["t"] - go, 1)
            break
    launch_ok = alive and not crashed and frames >= 2 and not scr["blank"]
    if scen in ("cold", "relaunch1") and not launch_ok:
        why = "crash" if crashed else ("dead" if not alive else ("blank" if scr["blank"] else "frames=%d" % frames))
        add("launch-fail", "%s|%s" % (app, why if why in ("crash", "dead", "blank") else "few-frames"),
            "%s: %s launch not OK (%s)" % (app, "cold" if scen == "cold" else "first relaunch-pair", why), guest_t[-600:], shots_=last_shots)
    if meta.get("runner_timeout"):
        add("runner", "timeout|%s" % app, "%s: runner timed out (device side killed)" % app, meta.get("runner", "")[-500:])
    return {
        "label": meta["label"], "app": app, "scenario": scen, "flow": meta.get("flow"), "home": meta.get("home"),
        "dir": os.path.relpath(rundir, ROOT), "alive": alive, "crashed": crashed, "acc": acc, "frames": frames,
        "launch_ok": launch_ok, "hang": bool(hang), "first_frame_s": first_frame,
        "hang_check": "skipped-legacy-timeline" if marks and all(mk["fr"] is None for mk in marks) else "ok",
        "frame_ms_p50": pct(mh["frame_ms"], 50), "frame_ms_p95": pct(mh["frame_ms"], 95),
        "sockets": len(socks), "declines": sum(v[0] for v in g["declines"].values()),
        "screen": {k: v for k, v in scr.items() if k != "bbox"}, "shots": shot_paths, "findings": findings,
    }


# --------------------------------------------------------------------------------------------
# Aggregation + report
# --------------------------------------------------------------------------------------------
class Night:
    def __init__(self, outdir, meta):
        self.outdir = outdir
        self.meta = meta
        self.runs = []
        self.db = {}

    def add(self, run):
        self.runs.append(run)
        seen = set()
        for f in run["findings"]:
            e = self.db.get(f["sig"])
            if e is None:
                e = self.db[f["sig"]] = {
                    "sig": f["sig"], "kind": f["kind"], "severity": f["severity"], "title": f["title"],
                    "apps": [], "scenarios": [], "occurrences": 0, "lines": 0, "first_seen": run["dir"],
                    "runs": [], "frames": f["frames"], "excerpt": f["excerpt"], "shots": []}
            if run["app"] not in e["apps"]:
                e["apps"].append(run["app"])
            sc = run["scenario"] if run["scenario"] != "flow" else "flow:%s" % run["flow"]
            if sc not in e["scenarios"]:
                e["scenarios"].append(sc)
            if f["sig"] not in seen:
                e["occurrences"] += 1
                if len(e["runs"]) < 12:
                    e["runs"].append(run["dir"])
                seen.add(f["sig"])
            e["lines"] += f["count"]
            for s in f["shots"]:
                if len(e["shots"]) < 6 and s not in e["shots"]:
                    e["shots"].append(s)

    def ranked(self):
        out = []
        for e in self.db.values():
            e = dict(e)
            e["score"] = e["severity"] * len(e["apps"]) * e["occurrences"]
            out.append(e)
        out.sort(key=lambda e: (-e["score"], -e["severity"], e["sig"]))
        return out

    def health(self):
        rows = []
        for app in sorted({r["app"] for r in self.runs}):
            rs = [r for r in self.runs if r["app"] == app]
            launches = [r for r in rs if r["scenario"] in ("cold", "relaunch1", "relaunch2") and not r.get("infra_fail")]
            ok = [r for r in launches if r["launch_ok"]]
            p50s = [r["frame_ms_p50"] for r in rs if r["frame_ms_p50"] is not None]
            ffs = [r["first_frame_s"] for r in rs if r["first_frame_s"] is not None]
            rows.append({
                "app": app, "runs": len(rs), "launches": len(launches),
                "launch_ok_pct": round(100.0 * len(ok) / len(launches)) if launches else None,
            "median_frames": statistics.median([r.get("frames", 0) for r in rs]) if rs else None,
                "crashes": sum(1 for r in rs if r["crashed"]), "hangs": sum(1 for r in rs if r["hang"]),
                "median_frame_ms": round(statistics.median(p50s), 2) if p50s else None,
                "median_first_frame_s": round(statistics.median(ffs), 1) if ffs else None,
                "max_sockets": max([r["sockets"] for r in rs] or [0]),
                "declines": sum(r["declines"] for r in rs),
            })
        return rows

    def write(self, stop_reason=None, events=()):
        ranked = self.ranked()
        health = self.health()
        meta = dict(self.meta, runs=len(self.runs), stop_reason=stop_reason,
                    updated=datetime.datetime.now().isoformat(timespec="seconds"))
        with open(os.path.join(self.outdir, "findings.json"), "w") as f:
            json.dump({"meta": meta, "findings": ranked, "health": health, "hygiene": list(events)}, f, indent=1)
        with open(os.path.join(self.outdir, "runs.json"), "w") as f:
            json.dump(self.runs, f, indent=1)
        rel = lambda p: os.path.relpath(os.path.join(ROOT, p), self.outdir)  # noqa: E731
        L = ["# Overnight hunt report", ""]
        L.append("- payload digest: `%s`" % meta["payload_digest"])
        L.append("- lsk: `%s`" % (meta.get("lsk") or "candidate default"))
        L.append("- started: %s, updated: %s, mode: %s" % (meta["started"], meta["updated"],
                                                         "DRY-RUN (replayed logs)" if meta["dry_run"] else "zeus"))
        L.append("- seed %s, rounds done %s, runs %d, stop reason: %s" % (meta["seed"], meta.get("rounds_done"),
                                                                        len(self.runs), stop_reason or "-"))
        L.append("- apps: %s" % ", ".join(meta["apps"]))
        if meta.get("reanalyzed"):
            L.append("- reanalyzed offline: %s" % meta["reanalyzed"])
        legacy = sum(1 for r in self.runs if r.get("hang_check") == "skipped-legacy-timeline")
        if legacy:
            L.append("- hang detection skipped for %d run(s): their timeline.txt predates the per-step frame "
                     "counters (gf=/mhf=); launch/blank/spinner/stuck checks use metal-helper frames and "
                     "screenshots instead" % legacy)
        L += ["", "## Ranked findings", "",
              "Score = severity x apps x runs-with-finding (`runs`); `lines` counts raw log lines. Findings with",
              "severity >= 5 (crashes, hangs, launch failures, blank/spinner screens, helper faults) are listed",
              "first; telemetry-level findings follow in their own table.", ""]
        for head, part in (("### Bugs (severity >= 5)", [e for e in ranked if e["severity"] >= 5]),
                           ("### Telemetry and low severity", [e for e in ranked if e["severity"] < 5])):
            L += [head, "", "| # | score | sev | kind | apps | runs | lines | title |", "|---|---|---|---|---|---|---|---|"]
            for e in part:
                L.append("| %d | %d | %d | %s | %s | %d | %d | %s |" % (
                    ranked.index(e) + 1, e["score"], e["severity"], e["kind"], ", ".join(e["apps"]), e["occurrences"],
                    e["lines"], e["title"].replace("|", "\\|")[:140]))
            L.append("")
        L += ["", "## Per-app health", "",
              "| app | runs | launch ok % | crashes | hangs | median frames/run | median frame ms (p50) | median first frame s | max sockets | CA declines |",
              "|---|---|---|---|---|---|---|---|---|---|"]
        for h in health:
            L.append("| %s | %d | %s | %d | %d | %s | %s | %s | %d | %d |" % (
                h["app"], h["runs"], "-" if h["launch_ok_pct"] is None else "%d%% (%d)" % (h["launch_ok_pct"], h["launches"]),
                h["crashes"], h["hangs"], "-" if h.get("median_frames") is None else h["median_frames"],
                "-" if h["median_frame_ms"] is None else h["median_frame_ms"],
                "-" if h["median_first_frame_s"] is None else h["median_first_frame_s"], h["max_sockets"], h["declines"]))
        L += ["", "## Finding details", ""]
        for e in [e for e in ranked if e["severity"] >= 3][:60]:
            L.append("### %d. [%s] %s" % (ranked.index(e) + 1, e["kind"], e["title"].replace("\n", " ")[:200]))
            L.append("")
            L.append("- signature: `%s`" % e["sig"])
            L.append("- apps: %s; scenarios: %s; runs: %d; score %d" % (
                ", ".join(e["apps"]), ", ".join(e["scenarios"]), e["occurrences"], e["score"]))
            L.append("- first seen: [%s](%s)" % (e["first_seen"], rel(e["first_seen"])))
            if e["frames"]:
                L.append("- frames (pc, lr, fp-chain 1..3):")
                for fr in e["frames"]:
                    L.append("  - `%s`" % fr)
            if e["shots"]:
                L.append("- screenshots: " + ", ".join("[%s](%s)" % (os.path.basename(s), rel(s)) for s in e["shots"]))
            if e["excerpt"]:
                L += ["", "```", e["excerpt"].rstrip()[:1200], "```"]
            L.append("")
        if events:
            L += ["## Phone hygiene events", ""] + ["- %s" % ev for ev in events] + [""]
        if os.path.exists(os.path.join(self.outdir, "contact-sheet.png")):
            L += ["## Contact sheet", "", "![contact sheet](contact-sheet.png)", ""]
        with open(os.path.join(self.outdir, "report.md"), "w") as f:
            f.write("\n".join(L) + "\n")

    def contact_sheet(self):
        if not shutil.which("magick"):
            return
        picks = []
        for app in sorted({r["app"] for r in self.runs}):
            for r in reversed([r for r in self.runs if r["app"] == app and r["shots"]]):
                picks.append((app, r["scenario"], os.path.join(ROOT, r["shots"][-1])))
                break
        if not picks:
            return
        rows = [picks[i:i + 6] for i in range(0, len(picks), 6)]
        row_files = []
        for k, row in enumerate(rows):
            rf = os.path.join(self.outdir, ".cs-row%d.png" % k)
            c = ["magick"] + sum([["(", p, "-resize", "270x600", "-background", "white", "-extent", "274x604", ")"]
                                  for _, _, p in row], []) + ["+append", rf]
            if subprocess.run(c, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
                row_files.append(rf)
        if row_files:
            subprocess.run(["magick"] + row_files + ["-append", os.path.join(self.outdir, "contact-sheet.png")],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for rf in row_files:
            os.remove(rf)
        with open(os.path.join(self.outdir, "contact-sheet.txt"), "w") as f:
            for i, (app, sc, p) in enumerate(picks):
                f.write("%d %s %s %s\n" % (i, app, sc, os.path.relpath(p, ROOT)))


# --------------------------------------------------------------------------------------------
# Main loop
# --------------------------------------------------------------------------------------------
class StopHunt(Exception):
    """Orderly stop (STOP file, battery, heat, unreachable device) before the first run."""


def relaunch_check(night, run, rundir):
    if run["scenario"] == "relaunch2" and night.runs and night.runs[-1]["scenario"] == "relaunch1" and \
            night.runs[-1]["app"] == run["app"]:
        first = night.runs[-1]
        if first["launch_ok"] and not run["launch_ok"]:
            app = run["app"]
            run["findings"].append({
                "kind": "relaunch-regression", "sig": "relaunch-regression|%s" % app,
                "severity": SEVERITY["relaunch-regression"], "count": 1, "frames": [],
                "title": "%s: first launch OK, relaunch with same home failed" % app,
                "excerpt": read_text(os.path.join(rundir, "guest.log"))[-600:],
                "shots": run["shots"][-2:]})


def reanalyze(outdir, args):
    """Offline: re-run log/screenshot analysis over an existing night and rewrite its report.
    The previous report/findings/runs files are kept once as *.orig.*. Never touches the phone."""
    global LOG
    runs_dir = os.path.join(outdir, "runs")
    if not os.path.isdir(runs_dir):
        print("no runs/ in %s" % outdir, file=sys.stderr)
        return 2
    LOG = os.path.join(outdir, "reanalyze.log")
    old = {}
    fj = os.path.join(outdir, "findings.json")
    if os.path.exists(fj):
        with open(fj) as f:
            old = json.load(f)
    for n in ("report.md", "findings.json", "runs.json"):
        src = os.path.join(outdir, n)
        base, ext = os.path.splitext(src)
        if os.path.exists(src) and not os.path.exists(base + ".orig" + ext):
            shutil.copy(src, base + ".orig" + ext)
    meta = dict(old.get("meta") or {})
    meta.setdefault("payload_digest", args.payload_digest or "?")
    meta.setdefault("seed", "?")
    meta.setdefault("dry_run", False)
    meta.setdefault("started", "?")
    meta["reanalyzed"] = datetime.datetime.now().isoformat(timespec="seconds")
    lsk_sym = args.lsk_symbols or args.lsk or meta.get("lsk_symbols") or \
        (find_local_lsk(meta["payload_digest"]) if meta.get("payload_digest") else None)
    sym = Symbolizer(args.symcache, lsk_sym)
    night = Night(outdir, meta)
    apps = []
    for rundir in sorted(glob.glob(os.path.join(runs_dir, "*"))):
        aj = os.path.join(rundir, "analysis.json")
        if not os.path.isdir(rundir) or not os.path.exists(aj):
            continue
        with open(aj) as f:
            prev = json.load(f)
        meta_r = {"label": prev["label"], "app": prev["app"], "scenario": prev["scenario"], "flow": prev.get("flow"),
                  "home": prev.get("home"), "runner": read_text(os.path.join(rundir, "runner.txt")),
                  "runner_timeout": False, "runner_rc": None}
        run = analyze_run(meta_r, rundir, sym)
        relaunch_check(night, run, rundir)
        night.add(run)
        with open(aj, "w") as f:
            json.dump(run, f, indent=1)
        if run["app"] not in apps:
            apps.append(run["app"])
        log("reanalyzed %s: alive=%s frames=%d hang=%s findings=%d" % (
            run["label"], run["alive"], run["frames"], run["hang"], len(run["findings"])))
    night.meta.setdefault("apps", apps)
    sym.save()
    night.contact_sheet()
    reason = re.sub(r"( \(reanalyzed\))+$", "", meta.get("stop_reason") or "-")
    night.write(reason + " (reanalyzed)", (old.get("hygiene") or []))
    log("report %s" % os.path.join(outdir, "report.md"))
    return 0


def sanitize(s):
    return re.sub(r"[^a-z0-9-]+", "-", s.lower()).strip("-")[:40]


def find_local_lsk(digest):
    for d in sorted(glob.glob(os.path.join(ROOT, "build/*/digest.txt"))):
        if read_text(d).strip() == digest:
            p = os.path.join(os.path.dirname(d), "payload/libsystem_kernel.dylib")
            if os.path.exists(p):
                return p
    return None


def plan_app(app, rnd, args, flows, rng_seed, homes_on_device):
    exe, _l, clone, account = APPS[app]
    plan = []
    scen = set(args.scenarios.split(","))
    if "cold" in scen:
        plan.append({"scenario": "cold", "home": None, "actions": cold_actions()})
    if "monkey" in scen:
        rng = random.Random("%s:%d:%s:monkey" % (rng_seed, rnd, app))
        acts = validate_monkey(monkey_actions(rng, account), account)
        plan.append({"scenario": "monkey", "home": None, "actions": acts})
    if "relaunch" in scen:
        rh = clone if (clone and clone in homes_on_device) else None
        ph = sanitize("%s-r%d" % (app, rnd))
        plan.append({"scenario": "relaunch1", "home": rh, "phome": ph, "actions": relaunch_actions()})
        plan.append({"scenario": "relaunch2", "home": rh, "phome": ph, "actions": relaunch_actions(), "drop_phome": ph})
    if "flows" in scen:
        for fl in flows:
            if fl["app"] != app:
                continue
            if fl["home"] and fl["home"] not in homes_on_device:
                log("skip flow %s: home %s missing on device" % (fl["name"], fl["home"]))
                continue
            plan.append({"scenario": "flow", "flow": fl["name"], "home": fl["home"], "actions": fl["actions"],
                         "wait_re": fl["wait_re"]})
    for p in plan:
        validate_actions(p["actions"], bool(p["home"]), account)
        if p["home"] and p["scenario"] == "monkey":
            raise AssertionError("monkey on a logged-in clone")
    return plan


def main(argv=None):
    global LOG, ARGS, PHONE_FAKE, PHONE_AUDIT
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--payload-digest", help="classic-gpu/<digest> candidate on zeus (required unless --reanalyze)")
    ap.add_argument("--lsk", help="local libsystem_kernel.dylib to push and use (also used for symbols)")
    ap.add_argument("--lsk-symbols", help="local LSK for symbolication only (default: --lsk or build/*/payload match)")
    ap.add_argument("--metal-helper", help="local metal-helper to push and use")
    ap.add_argument("--hostpresent", default=os.path.join(ROOT, "build/081-zeus-picker-bn8soDYU/hostpresent"))
    ap.add_argument("--relay", default=os.path.join(ROOT, "build/zeus-smoke/iwm-ppm-relay-android"))
    ap.add_argument("--hours", type=float, default=8.0)
    ap.add_argument("--rounds", type=int, default=0, help="max rounds (0 = until --hours)")
    ap.add_argument("--apps", default=",".join(APPS), help="comma list (default: all 18)")
    ap.add_argument("--scenarios", default="cold,monkey,relaunch,flows")
    ap.add_argument("--flows", default=os.path.join(HERE, "flows.json"))
    ap.add_argument("--seed", default="1")
    ap.add_argument("--out", help="output dir (default build/overnight/<stamp>)")
    ap.add_argument("--symcache", default=os.path.join(ROOT, "build/overnight/symcache.json"))
    ap.add_argument("--extra-env", default="", help="EXTRA_ENV for the guest (space separated K=V)")
    ap.add_argument("--min-battery", type=int, default=30)
    ap.add_argument("--max-temp", type=float, default=42.0, help="pause at/above this battery temp (C)")
    ap.add_argument("--max-pause-min", type=float, default=90)
    ap.add_argument("--min-free-gb", type=float, default=2.0)
    ap.add_argument("--max-unreachable-min", type=float, default=10,
                    help="stop only after the device has been unreachable this long (transient adb errors retry)")
    ap.add_argument("--reanalyze", metavar="DIR",
                    help="rebuild report.md/findings.json from DIR/runs/* without touching the phone")
    ap.add_argument("--dry-run", action="store_true", help="replay recorded logs instead of using zeus")
    args = ap.parse_args(argv)
    ARGS = args
    if args.reanalyze:
        return reanalyze(os.path.abspath(args.reanalyze), args)
    if not args.payload_digest:
        ap.error("--payload-digest is required")
    for k in ("lsk", "lsk_symbols", "metal_helper", "hostpresent", "relay", "flows", "symcache"):
        if getattr(args, k):
            setattr(args, k, os.path.abspath(getattr(args, k)))
    if args.extra_env and not re.match(r"^[A-Za-z0-9_=:,./ -]*$", args.extra_env):
        ap.error("--extra-env has unsafe characters")
    apps = [a for a in args.apps.split(",") if a]
    for a in apps:
        if a not in APPS:
            ap.error("unknown app %s (known: %s)" % (a, ", ".join(APPS)))
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    outdir = os.path.abspath(args.out or os.path.join(ROOT, "build/overnight", stamp))
    os.makedirs(os.path.join(outdir, "runs"), exist_ok=True)
    LOG = os.path.join(outdir, "hunt.log")
    PHONE_AUDIT = os.path.join(outdir, "phone-audit.log")
    if args.dry_run:
        sys.path.insert(0, HERE)
        import fakephone  # noqa: E402
        PHONE_FAKE = fakephone.FakePhone(os.path.join(outdir, ".dryrun-device"), APPS, args.seed)
    for p in (args.hostpresent, args.relay) + ((args.lsk,) if args.lsk else ()) + \
            ((args.metal_helper,) if args.metal_helper else ()):
        if not os.path.exists(p):
            ap.error("missing local file %s" % p)
    flows = load_flows(args.flows)
    lsk_sym = args.lsk_symbols or args.lsk or find_local_lsk(args.payload_digest)
    sym = Symbolizer(args.symcache, lsk_sym)
    night = Night(outdir, {"payload_digest": args.payload_digest, "lsk": args.lsk, "lsk_symbols": lsk_sym,
                           "seed": args.seed, "apps": apps, "dry_run": args.dry_run,
                           "started": datetime.datetime.now().isoformat(timespec="seconds")})
    dev = Device(args, outdir)
    log("out=%s apps=%d dry_run=%s lsk_symbols=%s" % (outdir, len(apps), args.dry_run, lsk_sym))
    deadline = now() + args.hours * 3600
    stop_reason = None
    counter = 0
    rnd = 0
    try:
        dev.install()
        stop = dev.hygiene()  # waits out transient adb trouble, battery and heat like before every run
        if stop:
            raise StopHunt(stop)
        st = dev.status
        if st.get("cand") != "1":
            raise RuntimeError("candidate classic-gpu/%s missing on device" % args.payload_digest)
        on_dev = set(st.get("apps", "").split())
        homes = set(st.get("homes", "").split())
        missing = [a for a in apps if APPS[a][0].split("/")[0] not in on_dev]
        for a in missing:
            dev.event("app %s not on device, skipped" % a)
        apps_live = [a for a in apps if a not in missing]
        while stop_reason is None:
            rnd += 1
            if args.rounds and rnd > args.rounds:
                stop_reason = "rounds done"
                break
            order = list(apps_live)
            random.Random("%s:%d:order" % (args.seed, rnd)).shuffle(order)
            for app in order:
                for p in plan_app(app, rnd, args, flows, args.seed, homes):
                    if now() > deadline:
                        stop_reason = "time budget (%.1f h) used" % args.hours
                        break
                    stop_reason = dev.hygiene()
                    if stop_reason:
                        break
                    counter += 1
                    label = sanitize("%04d-%s-%s" % (counter, app, p.get("flow") or p["scenario"]))
                    rundir = os.path.join(outdir, "runs", label)
                    os.makedirs(rundir, exist_ok=True)
                    log("run %s home=%s actions=%d est=%.0fs" % (label, p["home"] or "fresh", len(p["actions"]),
                                                                  est_seconds(p["actions"])))
                    res = dev.run(label, app, p["home"], p.get("phome"), p.get("wait_re"), p["actions"], rundir)
                    with open(os.path.join(rundir, "runner.txt"), "w") as f:
                        f.write(res["runner"])
                    meta = {"label": label, "app": app, "scenario": p["scenario"], "flow": p.get("flow"),
                            "home": p["home"] or "fresh", "runner": res["runner"], "runner_timeout": res["timeout"], "runner_rc": res["rc"]}
                    run = analyze_run(meta, rundir, sym)
                    relaunch_check(night, run, rundir)
                    if p.get("drop_phome"):
                        dev.ovn("dropphome", p["drop_phome"])
                    night.add(run)
                    with open(os.path.join(rundir, "analysis.json"), "w") as f:
                        json.dump(run, f, indent=1)
                    log("  -> alive=%s crash=%s acc=%d hang=%s screen=%s findings=%d" % (
                        run["alive"], run["crashed"], run["acc"], run["hang"],
                        "blank" if run["screen"].get("blank") else ("spinner" if run["screen"].get("spinner") else "ok"),
                        len(run["findings"])))
                    sym.save()
                    night.meta["rounds_done"] = rnd - 1
                    night.write(None, dev.events)
                if stop_reason:
                    break
            if stop_reason is None:
                night.meta["rounds_done"] = rnd
    except KeyboardInterrupt:
        stop_reason = "interrupted"
    except StopHunt as e:
        stop_reason = str(e)
    except (RuntimeError, ValueError) as e:
        stop_reason = "error: %s" % e
        log(stop_reason)
    finally:
        try:
            dev.teardown()
        except Exception as e:  # noqa: BLE001
            log("teardown failed: %s" % e)
        sym.save()
        night.contact_sheet()
        night.write(stop_reason, dev.events)
        if PHONE_FAKE is not None:
            PHONE_FAKE.close()
            PHONE_FAKE = None
    log("done: %s; report %s" % (stop_reason, os.path.join(outdir, "report.md")))
    return 0 if not (stop_reason or "").startswith("error") else 1


if __name__ == "__main__":
    sys.exit(main())
