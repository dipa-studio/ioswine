#!/usr/bin/env python3
"""Differential triage of launcher run logs: root guest vs non-root guest.

Each run log (``runs/run-<ts>-<id>.log`` or ``last-run.log``) is classified by
its header: ``webkit: enabled uid=<n>`` means a non-root guest, anything else
is a root guest. For every app that has runs in both modes, the tool lists the
error signatures whose share of runs differs the most between the modes, plus
milestones (first presented frame, WebKit children, exit status).

Signatures come from lines the guest already prints:

* ``[gap] kind=errno name=E.. detail=lsk+0x..`` (``IOSWINE_ERRNO_LOG=1``),
* other ``[gap]`` lines,
* ``Error Domain=<domain> Code=<n>`` NSError descriptions,
* POSIX strerror texts (Permission denied, Operation not permitted, ...),
* Foundation file messages ("couldn't be saved", "doesn't exist", ...).

Usage:
  tools/nonroot_diff.py build/092-live/all/*.log
  tools/nonroot_diff.py --app bundle-speedtest --min-delta 0.3 logs/*.log
  tools/nonroot_diff.py --lsk build/libsystem_kernel.dylib logs/*.log
  tools/nonroot_diff.py --errno logs/*.log      # errno histogram only
"""
import argparse
import collections
import os
import re
import shutil
import subprocess
import sys

RE_APP = re.compile(r"^=== ioswine launch start=\d+ app=(\S+)")
RE_WEBKIT = re.compile(r"^webkit: (enabled|disabled) (?:uid=(\d+)|reason=(\S+))")
RE_EXIT = re.compile(r"^=== ioswine launch exit=(\d+)")
RE_CANDIDATE = re.compile(r" candidate=([0-9a-f]{64})")
RE_GAP = re.compile(r"\[gap\] kind=(\S+) name=(\S+)(?: detail=(\S+))?(?: (caller|count)=(\S+))?")
RE_NSERROR = re.compile(r"Error Domain=([\w.]+) Code=(-?\d+)(?: \"([^\"]{0,120})\")?")
POSIX = [
    "Permission denied", "Operation not permitted", "Read-only file system",
    "Operation not supported", "Bad file descriptor", "No space left on device",
    "Function not implemented", "Resource busy", "Cross-device link",
    "File exists", "Is a directory", "Not a directory", "Too many open files",
]
FOUNDATION = [
    "couldn\u2019t be saved", "couldn't be saved", "doesn\u2019t exist", "doesn't exist",
    "don\u2019t have permission", "don't have permission", "couldn\u2019t be opened",
    "couldn't be opened", "Could not create sandbox extension", "Broken pipe",
    "Connection reset", "status=133", "status=134",
]
FIRST_FRAME = ("IWC1 complete", "AHB submitted frame", "[ca-layers] accepted frame")


def normalize(text):
    text = re.sub(r"0x[0-9a-fA-F]+", "X", text)
    text = re.sub(r"[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}", "UUID", text)
    text = re.sub(r"/data/local/tmp/ioswine/home/[^/\s]+", "<home>", text)
    text = re.sub(r"\d+", "N", text)
    return text


class Run:
    def __init__(self, path):
        self.path = path
        self.app = None
        self.uid = 0
        self.webkit_note = None
        self.exit = None
        self.candidate = None
        self.sigs = collections.Counter()
        self.errno = collections.Counter()
        self.errno_caller = {}
        self.first_frame = False
        self.children = 0


def parse(path):
    run = Run(path)
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        for raw in fh:
            line = raw.rstrip("\n")
            if run.app is None:
                m = RE_APP.match(line)
                if m:
                    run.app = m.group(1)
                    continue
            m = RE_WEBKIT.match(line)
            if m:
                run.webkit_note = m.group(1) if m.group(2) is None else "uid=" + m.group(2)
                if m.group(1) == "enabled" and m.group(2):
                    run.uid = int(m.group(2))
                continue
            if run.candidate is None:
                m = RE_CANDIDATE.search(line)
                if m:
                    run.candidate = m.group(1)
            m = RE_EXIT.match(line)
            if m:
                run.exit = int(m.group(1))
                continue
            if not run.first_frame and any(k in line for k in FIRST_FRAME):
                run.first_frame = True
            if "[webkit] spawned " in line:
                run.children += 1
            m = RE_GAP.search(line)
            if m:
                kind, name, detail, tag, val = m.groups()
                if kind == "errno":
                    key = (name, detail or "-")
                    n = int(val) if tag == "count" and val.isdigit() else 1
                    run.errno[key] = max(run.errno[key], n)
                    if tag == "caller":
                        run.errno_caller.setdefault(key, val)
                    run.sigs["errno %s @%s" % key] += 1
                else:
                    run.sigs["gap %s %s" % (kind, normalize(name))] += 1
                continue
            for m in RE_NSERROR.finditer(line):
                desc = normalize(m.group(3) or "")
                run.sigs["NSError %s %s %s" % (m.group(1), m.group(2), desc)] += 1
            for text in POSIX + FOUNDATION:
                if text in line:
                    run.sigs["text %s" % text.replace("\u2019", "'")] += 1
    if run.app is None:
        run.app = os.path.basename(path)
    if run.exit is not None:
        run.sigs["exit %d" % run.exit] += 1
    return run


def symbolizer(lsk):
    tool = shutil.which("llvm-symbolizer")
    if not lsk or not tool:
        return lambda off: ""
    cache = {}

    def sym(off):
        if off not in cache:
            try:
                out = subprocess.run([tool, "--obj=" + lsk, "--functions=short", "--no-inlines", off],
                                     capture_output=True, text=True, timeout=20).stdout.split("\n")
                cache[off] = out[0].strip() if out and out[0].strip() != "??" else ""
            except (OSError, subprocess.SubprocessError):
                cache[off] = ""
        return cache[off]
    return sym


def share(runs, sig):
    return sum(1 for r in runs if sig in r.sigs) / len(runs) if runs else 0.0


def label(sig, sym):
    if sig.startswith("errno ") and "@lsk+" in sig:
        off = sig.split("@lsk+", 1)[1]
        name = sym(off)
        if name:
            return "%s (%s)" % (sig, name)
    return sig


def report_app(app, root, nonroot, min_delta, sym, out):
    out.write("\n## %s: root runs=%d, non-root runs=%d (uid %s)\n" % (
        app, len(root), len(nonroot), ",".join(sorted({str(r.uid) for r in nonroot})) or "-"))
    def ff(rs):
        return "%d/%d" % (sum(r.first_frame for r in rs), len(rs))
    def codes(rs):
        c = collections.Counter(r.exit for r in rs)
        return " ".join("%s:%d" % (k, v) for k, v in sorted(c.items(), key=lambda kv: str(kv[0])))
    out.write("first frame: root %s, non-root %s; exit codes: root {%s} non-root {%s}; "
              "WebKit children (non-root runs with any): %d/%d\n" % (
                  ff(root), ff(nonroot), codes(root), codes(nonroot),
                  sum(1 for r in nonroot if r.children), len(nonroot)))
    sigs = set()
    for r in root + nonroot:
        sigs.update(r.sigs)
    # [gap] telemetry is newer than many baselines: compare a family only
    # when both modes contain it at all, so a version change is not a diff.
    families = []
    for fam in ("gap ", "errno "):
        if not any(s.startswith(fam) for r in root for s in r.sigs) or \
           not any(s.startswith(fam) for r in nonroot for s in r.sigs):
            families.append(fam)
    if families:
        out.write("skipped families absent in one mode (older build?): %s\n" % ", ".join(f.strip() for f in families))
    rows = []
    for sig in sigs:
        if sig.startswith("exit ") or any(sig.startswith(f) for f in families):
            continue
        a, b = share(root, sig), share(nonroot, sig)
        if abs(b - a) >= min_delta:
            rows.append((b - a, sig, a, b))
    rows.sort(key=lambda t: (-abs(t[0]), t[1]))
    if not rows:
        out.write("(no signature differs by >= %.2f)\n" % min_delta)
        return
    out.write("%-8s %-8s  %s\n" % ("root", "nonroot", "signature (share of runs)"))
    for delta, sig, a, b in rows[:40]:
        out.write("%-8.2f %-8.2f  %s%s\n" % (a, b, "+ " if delta > 0 else "- ", label(sig, sym)))


def report_errno(runs, sym, out):
    by_mode = {"root": collections.Counter(), "nonroot": collections.Counter()}
    callers = {}
    for r in runs:
        mode = "nonroot" if r.uid else "root"
        for key, n in r.errno.items():
            by_mode[mode][(r.app,) + key] += n
            if key in r.errno_caller:
                callers.setdefault((r.app,) + key, r.errno_caller[key])
    keys = set(by_mode["root"]) | set(by_mode["nonroot"])
    if not keys:
        out.write("\n(no [gap] kind=errno lines: run with IOSWINE_ERRNO_LOG=1)\n")
        return
    out.write("\n## errno histogram (IOSWINE_ERRNO_LOG): app errno site root nonroot first-caller\n")
    rows = sorted(keys, key=lambda k: (k[0], -(by_mode["nonroot"][k] - by_mode["root"][k])))
    for k in rows:
        a, b = by_mode["root"][k], by_mode["nonroot"][k]
        where = sym(k[2].split("+", 1)[1]) if k[2].startswith("lsk+") else ""
        out.write("%-22s %-12s %-14s %6d %6d %s %s\n" % (k[0], k[1], k[2], a, b, callers.get(k, "-"), where))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("logs", nargs="+")
    ap.add_argument("--app", action="append", help="only these apps (repeatable)")
    ap.add_argument("--min-delta", type=float, default=0.5, help="share-of-runs difference to report")
    ap.add_argument("--lsk", help="libsystem_kernel.dylib to symbolize lsk+ offsets")
    ap.add_argument("--errno", action="store_true", help="print only the errno histogram")
    ap.add_argument("--same-candidate", action="store_true",
                    help="per app, keep only runs of candidates that ran in both modes")
    args = ap.parse_args()
    runs = [parse(p) for p in args.logs if os.path.isfile(p)]
    if args.app:
        runs = [r for r in runs if r.app in args.app]
    sym = symbolizer(args.lsk)
    out = sys.stdout
    if not args.errno:
        apps = collections.defaultdict(lambda: ([], []))
        for r in runs:
            apps[r.app][1 if r.uid else 0].append(r)
        if args.same_candidate:
            for app, (ro, nr) in list(apps.items()):
                common = {r.candidate for r in ro} & {r.candidate for r in nr}
                apps[app] = ([r for r in ro if r.candidate in common], [r for r in nr if r.candidate in common])
        both = sorted(a for a, (ro, nr) in apps.items() if ro and nr)
        only_nr = sorted(a for a, (ro, nr) in apps.items() if nr and not ro)
        out.write("# root vs non-root run diff: %d runs, %d apps with both modes\n" % (len(runs), len(both)))
        if only_nr:
            out.write("non-root only (no root baseline): %s\n" % ", ".join(only_nr))
        for app in both:
            report_app(app, apps[app][0], apps[app][1], args.min_delta, sym, out)
    report_errno(runs, sym, out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
