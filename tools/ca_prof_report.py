#!/usr/bin/env python3
"""Summarise IOSWINE_CA_PROFILE=1 guest frame timing per action window.

usage: tools/ca_prof_report.py GUEST_LOG [--mh MH_LOG] [--timeline TIMELINE] [--worst N] [--json]

GUEST_LOG  guest stderr with "[ca-prof] ..." lines (libsystem_kernel/src/ca_prof.c).
--mh       metal-helper log; "[iwm-prof] frame=N ..." rows are joined to guest
           frames by scene number (guest scene= is the IWLayerScene frame).
--timeline zeus-run timeline.txt ("<uptime> <action> acc=..."). Guest t_ms is
           CLOCK_BOOTTIME, the clock behind /proc/uptime, so the two line up.
           Each tap/swipe window runs from when it was issued (the previous mark)
           until the next tap/swipe is issued, absorbing sleep/shot steps.
           Without a timeline, windows are activity bursts split at 500 ms gaps.

Windows are half-open [start, end). Per window: captures, new scenes, fps
over the window, anim_fps (1000 / mean counted interval), new-scene interval
p50/p95/max, mean stage times, declines and skips, then the worst frames
(largest interval) with their stage breakdown, decline reason and the
helper's total_us. Intervals that span an idle run (a "skip reason=idle"
line) are not counted. Test: python3 tools/test_ca_prof_report.py
"""
import argparse
import json
import os
import re
import sys

_TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)
import symbolicate as _symbolicate  # noqa: E402

STAGES = ["pre", "walk", "encode", "raster", "pix", "upload", "submit", "wait", "post"]
INPUT_ACTIONS = ("tap:", "swipe:")
KV = re.compile(r"(\w+)=(\S+)")


def kv(line):
    return dict(KV.findall(line))


def num(d, k, default=0.0):
    try:
        return float(d.get(k, default))
    except ValueError:
        return default


def parse_guest(text):
    frames, skips, sums = [], [], []
    for ln in text.splitlines():
        i = ln.find("[ca-prof")
        if i < 0:
            continue
        ln = ln[i:]
        if ln.startswith("[ca-prof] skip "):
            d = kv(ln)
            skips.append({"t": num(d, "t_ms") / 1000.0, "reason": d.get("reason", "?"), "n": int(num(d, "n", 1))})
        elif ln.startswith("[ca-prof] t_ms="):
            d = kv(ln)
            f = {"t": num(d, "t_ms") / 1000.0, "frame": int(num(d, "frame")), "gap_ms": num(d, "gap_ms"),
                 "total_us": num(d, "total_us"), "out": d.get("out", "?"), "src": d.get("src", "?"),
                 "declined": d.get("declined", "-"), "scene": int(num(d, "scene")),
                 "nodes": int(num(d, "nodes")), "draws": int(num(d, "draws")), "fallback": int(num(d, "fallback")),
                 "anim": int(num(d, "anim")), "upload_bytes": int(num(d, "upload_bytes")),
                 "coalesced": int(num(d, "coalesced")), "rpc_us": num(d, "rpc_us"),
                 "model": d.get("model", "-"), "reuse": int(num(d, "reuse")),
                 "stale": int(num(d, "stale"))}
            for s in STAGES:
                f[s] = num(d, s + "_us")
            frames.append(f)
        elif ln.startswith("[ca-prof-sum]"):
            sums.append(kv(ln))
    return frames, skips, sums


def parse_mh(text):
    rows = {}
    for ln in text.splitlines():
        i = ln.find("[iwm-prof] frame=")
        if i < 0:
            continue
        d = kv(ln[i:])
        try:
            rows[int(d["frame"])] = {k: num(d, k) for k in d if k != "frame"}
        except (KeyError, ValueError):
            continue
    return rows


def parse_timeline(text):
    marks = []
    for ln in text.splitlines():
        s = ln.split()
        if len(s) < 2:
            continue
        try:
            marks.append((float(s[0]), s[1]))
        except ValueError:
            continue  # "ctl-timeout ..." lines
    return marks


def timeline_windows(marks, t_first, t_last):
    """[(label, start, end)] in seconds."""
    wins = []
    if not marks:
        return wins
    if t_first is not None and t_first < marks[0][0]:
        wins.append(("boot", t_first, marks[0][0]))
    i = 0
    while i < len(marks):
        t, a = marks[i]
        start = marks[i - 1][0] if i else t
        if a.startswith(INPUT_ACTIONS):
            j = i + 1
            while j < len(marks) and not marks[j][1].startswith(INPUT_ACTIONS):
                j += 1
            # the next input is issued right after mark j-1
            end = marks[j - 1][0] if j < len(marks) else max(marks[-1][0], (t_last or 0) + 0.001)
            wins.append(("#%d %s" % (i, a), start, max(end, t)))
            i = j
        else:
            if i:
                wins.append(("#%d %s" % (i, a), start, t))
            i += 1
    return wins


def burst_windows(frames, skips, split_s=0.5):
    wins = []
    if not frames:
        return wins
    start = prev = frames[0]["t"]
    for f in frames[1:]:
        if f["t"] - prev > split_s:
            wins.append(("burst@%.3f" % start, start, prev + 0.001))
            start = f["t"]
        prev = f["t"]
    wins.append(("burst@%.3f" % start, start, prev + 0.001))
    return wins


def pct(vals, p):
    if not vals:
        return 0.0
    v = sorted(vals)
    rank = max(1, -(-p * len(v) // 100))
    return v[int(rank) - 1]


def window_stats(label, start, end, frames, skips, mh, worst_n):
    fs = [f for f in frames if start <= f["t"] < end]
    sk = [s for s in skips if start <= s["t"] < end]
    idle_t = sorted(s["t"] for s in skips if s["reason"] == "idle")
    new = [f for f in fs if f["out"] == "new"]
    intervals = []  # (interval_ms, frame)
    acc, have_prev, last_t = 0.0, False, None
    for f in frames:
        # gap_ms is tick-start to tick-start with 0.1 ms resolution; summing it
        # over the capture lines between two new scenes gives their interval.
        acc += f["gap_ms"]
        if f["out"] != "new":
            continue
        if have_prev and start <= f["t"] < end and not any(last_t <= t <= f["t"] for t in idle_t):
            intervals.append((acc, f))
        acc, have_prev, last_t = 0.0, True, f["t"]
    ivs = [iv for iv, _ in intervals]
    dur = max(end - start, 1e-3)
    declines, skipc, models = {}, {}, {}
    for f in fs:
        if f["out"] == "declined":
            declines[f["declined"]] = declines.get(f["declined"], 0) + 1
        if f["model"] != "-":
            models[f["model"]] = models.get(f["model"], 0) + 1
    for s in sk:
        skipc[s["reason"]] = skipc.get(s["reason"], 0) + s["n"]
    mean = {s: (sum(f[s] for f in fs) / len(fs) if fs else 0.0) for s in STAGES + ["total_us"]}
    helper = [mh[f["scene"]].get("total_us", 0.0) for f in new if f["scene"] in mh]
    worst = sorted(intervals, key=lambda x: -x[0])[:worst_n]
    slow = sorted(fs, key=lambda f: -f["total_us"])[:worst_n]
    return {
        "window": label, "start": start, "end": end, "dur_s": dur,
        "captures": len(fs), "new": len(new), "fps": len(new) / dur,
        "anim_fps": 1000.0 * len(ivs) / sum(ivs) if ivs else 0.0,
        "p50_ms": pct(ivs, 50), "p95_ms": pct(ivs, 95), "max_ms": max(ivs) if ivs else 0.0,
        "tick_p95_us": pct([f["total_us"] for f in fs], 95),
        "mean_us": mean, "declines": declines, "skips": skipc, "model_fallbacks": models,
        "reuse": sum(f["reuse"] for f in fs),
        "stale": sum(f["stale"] for f in fs),
        "main_us": sum(f["total_us"] for f in fs),
        "raster_us": sum(f["raster"] for f in fs),
        "fallback_frames": sum(1 for f in fs if f["fallback"]),
        "coalesced": sum(f["coalesced"] for f in fs),
        "upload_bytes": sum(f["upload_bytes"] for f in fs),
        "helper_p95_us": pct(helper, 95), "helper_max_us": max(helper) if helper else 0.0,
        "worst": [dict(f, interval_ms=iv, helper=mh.get(f["scene"])) for iv, f in worst],
        "slowest": [dict(f, helper=mh.get(f["scene"])) for f in slow],
    }


def stage_str(f):
    parts = ["%s=%d" % (s, f[s]) for s in STAGES if f[s] >= 100]
    return " ".join(parts) or "-"


def fmt_frame(f, iv=None):
    h = f.get("helper")
    s = "    frame=%d" % f["frame"]
    if iv is not None:
        s += " interval=%.1fms" % iv
    s += " total=%dus [%s] out=%s src=%s nodes=%d draws=%d fb=%d anim=%d up=%dB" % (
        f["total_us"], stage_str(f), f["out"], f["src"], f["nodes"], f["draws"], f["fallback"], f["anim"],
        f["upload_bytes"])
    if f["declined"] != "-":
        s += " declined=%s" % f["declined"]
    if f["model"] != "-":
        s += " model=%s" % f["model"]
    if f["reuse"]:
        s += " reuse=%d" % f["reuse"]
    if f["stale"]:
        s += " stale=%d" % f["stale"]
    if f["coalesced"]:
        s += " coalesced=%d" % f["coalesced"]
    if h:
        s += " | helper total=%dus" % h.get("total_us", 0)
        for k in ("upload_us", "acquire_us", "submit_us"):
            if h.get(k):
                s += " %s=%d" % (k, h[k])
    return s


def render(stats, out):
    for w in stats:
        out.write("== %s  [%.3f..%.3f] %.2fs\n" % (w["window"], w["start"], w["end"], w["dur_s"]))
        if not w["captures"]:
            out.write("   no captures\n")
            continue
        out.write("   captures=%d new=%d fps=%.1f anim_fps=%.1f interval p50=%.1fms p95=%.1fms max=%.1fms "
                  "tick_p95=%dus\n" % (
            w["captures"], w["new"], w["fps"], w["anim_fps"], w["p50_ms"], w["p95_ms"], w["max_ms"], w["tick_p95_us"]))
        m = w["mean_us"]
        out.write("   mean_us " + " ".join("%s=%d" % (s, m[s]) for s in STAGES) + " total=%d\n" % m["total_us"])
        extra = "   fallback_frames=%d coalesced=%d upload=%dKiB" % (
            w["fallback_frames"], w["coalesced"], w["upload_bytes"] // 1024)
        if w["helper_p95_us"]:
            extra += " helper_total p95=%dus max=%dus" % (w["helper_p95_us"], w["helper_max_us"])
        out.write(extra + "\n")
        if w["declines"]:
            out.write("   declines " + " ".join("%s:%d" % kv for kv in sorted(w["declines"].items(), key=lambda x: -x[1])) + "\n")
        if w["model_fallbacks"]:
            out.write("   model-fallbacks (animation not shown) " + " ".join(
                "%s:%d" % kv for kv in sorted(w["model_fallbacks"].items(), key=lambda x: -x[1])) + "\n")
        if w["dur_s"] >= 1.0:
            out.write("   main-thread capture %.1f%% (%.1f ms/s, raster %.1f ms/s)\n" % (
                w["main_us"] / w["dur_s"] / 1e4, w["main_us"] / w["dur_s"] / 1e3, w["raster_us"] / w["dur_s"] / 1e3))
        if w["reuse"] or w["stale"]:
            out.write("   raster-reuse hits=%d stale=%d\n" % (w["reuse"], w["stale"]))
        if w["skips"]:
            out.write("   skips " + " ".join("%s:%d" % kv for kv in sorted(w["skips"].items(), key=lambda x: -x[1])) + "\n")
        if w["worst"]:
            out.write("   worst intervals:\n")
            for f in w["worst"]:
                out.write(fmt_frame(f, f["interval_ms"]) + "\n")
        if w["slowest"]:
            out.write("   slowest ticks:\n")
            for f in w["slowest"]:
                out.write(fmt_frame(f) + "\n")


def read(path):
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        return fh.read()


def report(guest_text, mh_text=None, timeline_text=None, worst_n=5):
    frames, skips, _ = parse_guest(guest_text)
    mh = parse_mh(mh_text) if mh_text else {}
    t_first = frames[0]["t"] if frames else None
    t_last = frames[-1]["t"] if frames else None
    marks = parse_timeline(timeline_text) if timeline_text else []
    wins = timeline_windows(marks, t_first, t_last) if marks else burst_windows(frames, skips)
    return [window_stats(lbl, a, b, frames, skips, mh, worst_n) for lbl, a, b in wins]


def symbolicate_guest(guest_text, lsk_path=None, cache_path=None, maps_text="", include_dumps=False, path=None):
    """Parse and symbolicate any [lsk CRASH] / [lsk DUMP] entries in a guest log."""
    if "[lsk CRASH]" not in guest_text and (not include_dumps or "[lsk DUMP]" not in guest_text):
        return None
    sym = _symbolicate.Symbolizer(cache_path=cache_path, lsk_path=lsk_path)
    res = _symbolicate.symbolize_log(guest_text, sym=sym, maps_text=maps_text,
                                     include_dumps=include_dumps, path=path)
    sym.save()
    return res


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("guest")
    ap.add_argument("--mh")
    ap.add_argument("--timeline")
    ap.add_argument("--worst", type=int, default=5)
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--symbolicate", "--crashes", dest="symbolicate", action="store_true",
                    help="Also parse and symbolicate [lsk CRASH]/[lsk DUMP] entries via tools/symbolicate.py")
    ap.add_argument("--symcache", help="Path to local JSON symbol cache for --symbolicate")
    ap.add_argument("--lsk", help="Override libsystem_kernel.dylib path for --symbolicate")
    ap.add_argument("--maps", help="Optional /proc/<pid>/maps file for --symbolicate")
    ap.add_argument("--include-dumps", action="store_true", help="Include SIGQUIT [lsk DUMP] threads with --symbolicate")
    a = ap.parse_args(argv)
    guest_text = read(a.guest)
    stats = report(guest_text, read(a.mh) if a.mh else None, read(a.timeline) if a.timeline else None, a.worst)
    crashes = None
    if a.symbolicate:
        crashes = symbolicate_guest(
            guest_text,
            lsk_path=a.lsk,
            cache_path=a.symcache,
            maps_text=read(a.maps) if a.maps else "",
            include_dumps=a.include_dumps,
            path=a.guest,
        )
    if not stats and not (crashes and (crashes["crashes"] or crashes["dumps"])):
        sys.stderr.write("no [ca-prof] frame lines (run with IOSWINE_CA_PROFILE=1)\n")
        return 1
    if a.json:
        out_obj = {"windows": stats, "symbolicated": crashes} if a.symbolicate else stats
        json.dump(out_obj, sys.stdout, indent=1, default=str)
        sys.stdout.write("\n")
    else:
        if stats:
            render(stats, sys.stdout)
        if crashes and (crashes["crashes"] or crashes["dumps"]):
            if stats:
                sys.stdout.write("\n")
            sys.stdout.write(_symbolicate.format_log_report(crashes, include_dumps=a.include_dumps))
    return 0


if __name__ == "__main__":
    sys.exit(main())
