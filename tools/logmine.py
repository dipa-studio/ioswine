#!/usr/bin/env python3
"""Log-mining bug hunter for ioswine phone, overnight, smoke, and UX test logs.

Normalizes guest/helper/presenter log lines into templates, clusters them,
computes per-app/per-build rarity and novelty, detects retry/loop storms, and
correlates clusters with bad outcomes (crashes, zero presented frames, low FPS,
short "user gave up" runs, hangs).

Usage:
    python3 tools/logmine.py --root . --top 40
    python3 tools/logmine.py --root . --corpus 092-live --json build/logmine.json
    python3 tools/logmine.py path/to/run1.log path/to/run2.log
"""

from __future__ import annotations

import argparse
import functools
import glob
import json
import math
import os
import re
import statistics
import sys
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from typing import Any


# ---------------------------------------------------------------------------
# Compiled regexes for metadata & line normalization
# ---------------------------------------------------------------------------

RE_LAUNCH_START = re.compile(r"=== ioswine launch start=(\d+) app=(\S+) ===")
RE_LAUNCH_EXIT = re.compile(r"=== ioswine launch exit=(-?\d+) duration=(\d+)s ===")
RE_CANDIDATE = re.compile(r"\bcandidate=([0-9a-fA-F]{8,64})\b")
RE_CRASH_LINE = re.compile(r"\[lsk CRASH\]\s+sig=(0x[0-9a-fA-F]+)\s+pc=(0x[0-9a-fA-F]+)")
RE_UNCAUGHT_EXC = re.compile(
    r"Terminating app due to uncaught exception '([^']+)', reason: '(.+?)'(?:\s*$|\s*\*\*\*)"
)
RE_CA_PROF = re.compile(r"\[ca-prof\]\s+t_ms=(\d+)\s+(.*)")
RE_CA_PROF_SKIP = re.compile(r"\[ca-prof\]\s+skip\s+(.*)")
RE_IWC_COMPLETE = re.compile(r"IWC1 complete generation=(\d+).*?latch_ns=(\d+)")
RE_SNAP_OK = re.compile(r"\[snapshot\] frame \d+ .* rc=0\b")
RE_CA_LAYERS_ACC = re.compile(r"\[ca-layers\]\s+accepted\b")
RE_KV = re.compile(r"([a-zA-Z0-9_.-]+)=([^\s,;]+)")
RE_NSERROR = re.compile(r"Error Domain=([^\s,}\"']+)\s+Code=(-?\d+)")

# Skip raw crash register/stack hex dumps (crash itself is captured via [lsk CRASH])
RE_SKIP_DUMP = re.compile(
    r"^\[lsk (?:STACK|ALLREGS|REGS|DUMP|HOOKS|frame)\]|^\s*0x[0-9a-fA-F]{8,16}:|^\s*\d+\s+\S+\s+0x[0-9a-fA-F]{8,16}\s"
)

# Routine operational / config / diagnostic lines that carry no error signal
# (only surfaced if --include-benign is passed)
RE_ROUTINE_SKIP = re.compile(
    r"^(?:=== ioswine launch |settings: |webkit: enabled|classic GPU scanout|IWM1 listening:|"
    r"IWM2 AHB negotiated:|trustd broker active;|\[lsk\] ioswine-|\[dyld\] Swift conformance|"
    r"\[dyld\] alias:|\[tlv\] |\[notifyd\] handshake ok|\[rl\] \+\[UIApplication|"
    r"\[touch\] (?:reader started|gestures |down |up |move |tap |hit |sender id|fetcher thread|direct |hid-built |sendEvent:|window sendEvent:)|"
    r"\[ca-layers\] armed|"
    r"\[snapshot\] (?:pump armed|nav top=|frame \d+ .* rc=0\b|backdrop \d+|png written:|png write |UIView animations disabled|frames pump=)|"
    r"\[cadisplay\] |\[mainscreen\] |\[att\] |\[corelocation\] |\[photos\] (?:bridge bound|hooked )|\[uttype\] |"
    r"\[fakeboard\] workspace connect: scene create rc=0|\[present\] geometry|"
    r"\[webkit\] (?:BrowserEngineKit|bridge start=1)|\[trust-bridge\] helper proxy listening|"
    r"\[bg-urlsession\] hooked |\[tcc\] installed )"
)

# Normalization patterns
RE_NSLOG_PREFIX = re.compile(
    r"^\d{4}-\d{2}-\d{2}\s+\d{2}:\d{2}:\d{2}(?:\.\d+)?\s+[^\s\[]+\[\d+:\d+\]\s*"
)
RE_ISO_TS = re.compile(r"\b\d{4}-\d{2}-\d{2}[T ]\d{2}:\d{2}:\d{2}(?:\.\d+)?(?:Z|[+-]\d{2}:?\d{2})?\b")
RE_TIME_ONLY = re.compile(r"\b\d{2}:\d{2}:\d{2}(?:\.\d{1,6})?\b")
RE_UUID = re.compile(r"\b[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\b")
RE_TMP_SOCK = re.compile(r"\.(?:iwm|iwt|iwwk)\.[A-Za-z0-9_.-]+")
RE_UX_DIR = re.compile(r"ux085-[a-zA-Z0-9_-]+")
RE_RUN_ID = re.compile(r"\brun-\d+(?:-\d+)?\b")
RE_URL = re.compile(r"\b(https?|wss?|ftp)://[^\s\"'<>)\]}]+")
RE_IPV4 = re.compile(r"\b\d{1,3}(?:\.\d{1,3}){3}(?::\d+)?\b")
RE_IPV6 = re.compile(r"\b(?:[0-9a-fA-F]{1,4}:){3,7}[0-9a-fA-F]{0,4}\b")
RE_HEX_ADDR = re.compile(r"\b0x[0-9a-fA-F]+\b")
RE_LONG_HEX = re.compile(r"\b[0-9a-fA-F]{16,}\b")
RE_HOST_LIKE = re.compile(
    r"\b(?:[a-zA-Z0-9-]+\.)+(?:com|net|org|io|ai|dev|co|me|tv|gg|edu|gov|cloud|cdn|edge|apple|google|reddit|youtube|discord|telegram|spotify|anthropic|openai|duckduckgo|ookla|speedtest|cloudflare|amazonaws|googleapis|gstatic|akamaized|fastly|cloudfront)\b",
    re.IGNORECASE,
)
RE_DIM = re.compile(r"\b\d+x\d+(?:@\d+)?\b")
RE_KV_DYNAMIC = re.compile(
    r"\b(pid|tid|uid|gid|daemon_pid|daemon_uid|presenter_uid|guest|frame|scene|generation|released|latch_ns|t_ms|win_ms|p50_ms|p95_ms|max_ms|gap_ms|total_us|pre_us|walk_us|encode_us|raster_us|pix_us|upload_us|submit_us|wait_us|post_us|rpc_us|tick_p95_us|tick_max_us|upload_bytes|bytes|size|len|stride|offset|scale|port|fd|id|seq|count|nodes|draws|textures|uploaded|reused|images|surfaces|stores|coalesced|captures|frames|duration|start|time|ms|us|ns|elapsed|addr|ptr|base|end|sp|fp|lr|fault|x\d+)=([^\s,;\]\)\}]+)"
)
RE_NUM_UNIT = re.compile(r"\b-?\d+(?:\.\d+)?\s*(?:ms|us|ns|fps|MB|KB|GB|B|KiB|MiB|%|s)\b")
RE_BARE_NUM = re.compile(r"(?<![a-zA-Z0-9_.-])-?\d+(?:\.\d+)?(?![a-zA-Z0-9_.-])")
RE_MULTI_SPACE = re.compile(r"\s+")

# Shield meaningful diagnostic codes before generic number stripping
RE_SHIELD_PATTERNS = [
    re.compile(r"Error Domain=[^\s,}\"']+\s+Code=-?\d+"),
    re.compile(r"\bioctl\.0x[0-9a-fA-F]+\b"),
    re.compile(r"\bfcntl\.\d+\b"),
    re.compile(r"\bsysctl\.mib\.[0-9.]+\b"),
    re.compile(r"\bflavor:\d+\b"),
    re.compile(r"\bapi slot \d+\b"),
    re.compile(r"\b(?:errno|rc|status|result|err|exit|sig|code)[=:]\s*-?\d{1,6}\b", re.IGNORECASE),
    re.compile(r"\bHTTP/\d\.\d\s+\d{3}\b"),
    re.compile(r"\bstatus[ _]?code[=:]?\s*\d{3}\b", re.IGNORECASE),
]

# Lexical severity markers
CRITICAL_PATTERNS = [
    (re.compile(r"\[lsk CRASH\]|SIGTRAP|SIGSEGV|SIGABRT|SIGBUS|SIGILL", re.I), 3.0, "crash"),
    (re.compile(r"Terminating app due to uncaught exception|unrecognized selector", re.I), 3.0, "exception"),
    (re.compile(r"Assertion failure|assertion failed|fatal error|fatalError|panic\b|abort\b", re.I), 2.8, "fatal"),
    (re.compile(r"trustd exited status=|trustd crash-looping|trust-broker: respawned", re.I), 2.7, "trustd-crash"),
    (re.compile(r"org\.ioswine\.metal.*Code=\d+|metal.*(?:error|fail|lost|hang|reset)", re.I), 2.6, "metal-err"),
    (re.compile(r"Broken pipe|Connection reset|turnip.*re-?init|helper-reinit|helper.*(?:died|crash|exit|eof|disconnect)", re.I), 2.6, "ipc-break"),
    (re.compile(r"deadlock|watchdog|corrupt|use-after-free|overflow|out of memory|\bOOM\b", re.I), 2.5, "memory/hang"),
]

ERROR_PATTERNS = [
    (re.compile(r"Error Domain=[^\s,}\"']+\s+Code=-?\d+"), 1.8, "nserror"),
    (re.compile(r"\b(?:failed|failure|fail)\b", re.I), 1.3, "failed"),
    (re.compile(r"\b(?:timeout|timed out|deadline|stall)\b", re.I), 1.6, "timeout"),
    (re.compile(r"\b(?:denied|permission|EACCES|EPERM|EROFS|read-only|read only)\b", re.I), 1.6, "denied/ro"),
    (re.compile(r"\b(?:unsupported|not supported|EOPNOTSUPP|unimplemented|\(stub\))\b", re.I), 1.3, "unsupported"),
    (re.compile(r"\b(?:invalid|malformed|illegal|mismatch|unexpected)\b", re.I), 1.2, "invalid"),
    (re.compile(r"\b(?:refused|unreachable|reset|closed|broken|disconnected|invalidated|interrupted)\b", re.I), 1.4, "conn-err"),
    (re.compile(r"\b(?:cannot|couldn't|could not|unable to|missing|not found|no such)\b", re.I), 1.2, "missing"),
    (re.compile(r"\b(?:error|err=|errno=|OSStatus|KERN_|MACH_|rc=-1)\b", re.I), 1.1, "error"),
    (re.compile(r"\bdeclined\b", re.I), 1.1, "declined"),
    (re.compile(r"\[gap\]\s+kind=", re.I), 0.7, "gap"),
]


# ---------------------------------------------------------------------------
# Data structures
# ---------------------------------------------------------------------------

@dataclass
class RunInfo:
    run_id: str
    corpus: str
    app: str
    build: str
    timestamp: float
    files: list[str]
    exit_code: int | None = None
    duration_s: float | None = None
    crashed: bool = False
    crash_reasons: list[str] = field(default_factory=list)
    crash_pcs: list[str] = field(default_factory=list)
    presented_frames: int = 0
    fps_samples: list[float] = field(default_factory=list)
    fps_median: float | None = None
    hang: bool = False
    declines: int = 0
    total_lines: int = 0
    has_gap_telemetry: bool = False
    has_ca_prof: bool = False
    turnip_inits: int = 0

    @property
    def zero_frames(self) -> bool:
        return self.presented_frames == 0

    @property
    def low_fps(self) -> bool | None:
        if self.fps_median is None:
            return None
        return self.fps_median < 15.0

    @property
    def short_run(self) -> bool | None:
        if self.corpus != "092-live" or self.duration_s is None:
            return None
        return self.exit_code == 143 and self.duration_s <= 15.0


@dataclass
class ClusterStats:
    template: str
    kind: str = "log"  # log, crash_pc, exception, decline, prof_skip, gap, nserror, synthetic
    total_count: int = 0
    run_counts: dict[str, int] = field(default_factory=dict)
    apps: Counter = field(default_factory=Counter)
    corpora: Counter = field(default_factory=Counter)
    builds: set[str] = field(default_factory=set)
    max_in_run: int = 0
    max_consecutive: int = 0
    loop_runs: int = 0
    examples: list[tuple[str, str]] = field(default_factory=list)


# ---------------------------------------------------------------------------
# Normalization engine
# ---------------------------------------------------------------------------

def normalize_app_name(name: str) -> str:
    n = name.strip().lower()
    if n.startswith("bundle-"):
        n = n[len("bundle-"):]
    return n or "unknown"


@functools.lru_cache(maxsize=16384)
def _normalize_general(s: str) -> tuple[str, str]:
    line = RE_NSLOG_PREFIX.sub("<NSLOG> ", s)
    if "-" in line and ":" in line:
        line = RE_ISO_TS.sub("<TS>", line)
    if ":" in line:
        line = RE_TIME_ONLY.sub("<TIME>", line)

    shields: list[str] = []

    def _shield(match: re.Match) -> str:
        idx = len(shields)
        shields.append(match.group(0))
        return f"@@SHIELD{idx}@@"

    for pat in RE_SHIELD_PATTERNS:
        line = pat.sub(_shield, line)

    if "-" in line:
        line = RE_UUID.sub("<UUID>", line)
        line = RE_UX_DIR.sub("ux085-<RUN>", line)
        line = RE_RUN_ID.sub("run-<N>", line)
    if ".iw" in line:
        line = RE_TMP_SOCK.sub(".<TMP>", line)
    if "://" in line:
        line = RE_URL.sub(lambda m: f"{m.group(1)}://<URL>", line)
    if "." in line:
        line = RE_IPV4.sub("<IP>", line)
    if ":" in line:
        line = RE_IPV6.sub("<IP6>", line)
    if "0x" in line or "0X" in line:
        line = RE_HEX_ADDR.sub("<ADDR>", line)
    line = RE_LONG_HEX.sub("<HEX>", line)
    if "x" in line:
        line = RE_DIM.sub("<DIM>", line)
    if "=" in line:
        line = RE_KV_DYNAMIC.sub(lambda m: f"{m.group(1)}=<N>", line)
    line = RE_NUM_UNIT.sub("<N>", line)

    if "." in line:
        def _host_repl(m: re.Match) -> str:
            tok = m.group(0)
            low = tok.lower()
            if low.startswith(("com.", "org.", "net.", "io.", "gov.", "edu.", "app.")):
                return tok
            return "<HOST>"

        line = RE_HOST_LIKE.sub(_host_repl, line)
    line = RE_BARE_NUM.sub("<N>", line)

    for idx, val in enumerate(shields):
        line = line.replace(f"@@SHIELD{idx}@@", val)

    line = RE_MULTI_SPACE.sub(" ", line).strip()
    if len(line) > 220:
        line = line[:220] + "…"

    kind = "nserror" if "Error Domain=" in line else "log"
    return line, kind


def normalize_line(raw: str, include_benign: bool = False) -> tuple[str | None, str]:
    """Return (normalized_template, kind) or (None, '') if line is skipped."""
    s = raw.strip()
    if not s:
        return None, ""

    if RE_SKIP_DUMP.match(s):
        return None, ""

    # High-frequency normal frame lines handled as metrics (only surface anomalies)
    if s.startswith("IWC1 complete "):
        return None, ""
    if s.startswith("AHB submitted "):
        if "cpu_readback=true" in s:
            return "AHB submitted cpu_readback=true", "perf"
        return None, ""
    if s.startswith("[iwm-prof] "):
        return None, ""
    if s.startswith("[ca-layers] accepted "):
        return None, ""
    if s.startswith("[ca-prof] t_ms="):
        m = RE_CA_PROF.match(s)
        if m:
            kv = dict(RE_KV.findall(m.group(2)))
            dec = kv.get("declined", "-")
            if dec not in ("-", "", "none"):
                return f"[ca-prof] declined={dec}", "decline"
            out = kv.get("out", "")
            if out not in ("new", "same", ""):
                return f"[ca-prof] out={out}", "perf"
        return None, ""
    if s.startswith("[ca-prof] skip "):
        m = RE_CA_PROF_SKIP.match(s)
        if m:
            kv = dict(RE_KV.findall(m.group(1)))
            reason = kv.get("reason", "?")
            if reason == "idle":
                return None, ""
            return f"[ca-prof] skip reason={reason}", "prof_skip"
        return None, ""
    if s.startswith("[ca-prof-sum] "):
        return None, ""

    if not include_benign and RE_ROUTINE_SKIP.match(s):
        return None, ""

    # Structured special events
    m_crash = RE_CRASH_LINE.search(s)
    if m_crash:
        sig_s = hex(int(m_crash.group(1), 16))
        pc_s = hex(int(m_crash.group(2), 16))
        return f"[lsk CRASH] sig={sig_s} pc={pc_s}", "crash_pc"

    m_exc = RE_UNCAUGHT_EXC.search(s)
    if m_exc:
        exc_name = m_exc.group(1)
        reason = RE_HEX_ADDR.sub("<ADDR>", m_exc.group(2))
        reason = RE_UUID.sub("<UUID>", reason)
        return f"UNCAUGHT_EXCEPTION {exc_name}: {reason[:160]}", "exception"

    if s.startswith("[ca-layers] declined"):
        kv = dict(RE_KV.findall(s))
        reason = kv.get("reason", "?")
        cls = RE_HEX_ADDR.sub("<ADDR>", kv.get("class", kv.get("layer", "")))
        return f"[ca-layers] declined reason={reason} class={cls}", "decline"

    if s.startswith("[gap] "):
        kv = dict(RE_KV.findall(s))
        kind = kv.get("kind", "?")
        name = kv.get("name", "?")
        detail = kv.get("detail", "")
        if detail:
            detail = RE_HEX_ADDR.sub("<ADDR>", detail)
            detail = RE_UUID.sub("<UUID>", detail)
            return f"[gap] kind={kind} name={name} detail={detail}", "gap"
        return f"[gap] kind={kind} name={name}", "gap"

    return _normalize_general(s)


# ---------------------------------------------------------------------------
# Run discovery & parsing across all 4 corpora
# ---------------------------------------------------------------------------

def discover_runs(root: str, corpora: set[str], explicit_paths: list[str]) -> list[RunInfo]:
    runs: list[RunInfo] = []

    if explicit_paths:
        files: list[str] = []
        for p in explicit_paths:
            if os.path.isdir(p):
                files.extend(sorted(glob.glob(os.path.join(p, "**", "*.log"), recursive=True)))
            else:
                files.extend(sorted(glob.glob(p)))
        for fp in files:
            st = os.stat(fp)
            runs.append(
                RunInfo(
                    run_id=os.path.relpath(fp, root) if fp.startswith(root) else fp,
                    corpus="custom",
                    app="unknown",
                    build="custom",
                    timestamp=st.st_mtime,
                    files=[fp],
                )
            )
        return runs

    # 1. build/092-live/all/*.log
    if "all" in corpora or "092-live" in corpora:
        for fp in sorted(glob.glob(os.path.join(root, "build", "092-live", "all", "*.log"))):
            st = os.stat(fp)
            runs.append(
                RunInfo(
                    run_id="092-live/" + os.path.basename(fp),
                    corpus="092-live",
                    app="unknown",
                    build="unknown",
                    timestamp=st.st_mtime,
                    files=[fp],
                )
            )

    # 2. build/overnight/*/runs/*
    if "all" in corpora or "overnight" in corpora:
        for rdir in sorted(glob.glob(os.path.join(root, "build", "overnight", "*", "runs", "*"))):
            if not os.path.isdir(rdir):
                continue
            suite = os.path.basename(os.path.dirname(os.path.dirname(rdir)))
            label = os.path.basename(rdir)
            log_files = [
                os.path.join(rdir, fn)
                for fn in ("guest.log", "mh.log", "hp.log", "trustd.log", "relay.log")
                if os.path.isfile(os.path.join(rdir, fn)) and os.path.getsize(os.path.join(rdir, fn)) > 0
            ]
            if not log_files:
                continue
            app = "unknown"
            crashed = False
            hang = False
            frames = 0
            analysis_path = os.path.join(rdir, "analysis.json")
            ts = os.stat(log_files[0]).st_mtime
            if os.path.isfile(analysis_path):
                try:
                    meta = json.load(open(analysis_path, errors="replace"))
                    app = normalize_app_name(str(meta.get("app", "unknown")))
                    crashed = bool(meta.get("crashed", False))
                    hang = bool(meta.get("hang", False))
                    frames = int(meta.get("frames", 0) or 0)
                except Exception:
                    pass
            runs.append(
                RunInfo(
                    run_id=f"overnight/{suite}/{label}",
                    corpus="overnight",
                    app=app,
                    build=f"overnight-{suite}",
                    timestamp=ts,
                    files=log_files,
                    crashed=crashed,
                    hang=hang,
                    presented_frames=frames,
                )
            )

    # 3. build/zeus-smoke/*/results/*
    if "all" in corpora or "zeus-smoke" in corpora:
        for bdir in sorted(glob.glob(os.path.join(root, "build", "zeus-smoke", "*"))):
            res_dir = os.path.join(bdir, "results")
            if not os.path.isdir(res_dir):
                continue
            build_tag = os.path.basename(bdir)
            by_app: dict[str, list[str]] = defaultdict(list)
            statuses: dict[str, str] = {}
            for fn in sorted(os.listdir(res_dir)):
                fp = os.path.join(res_dir, fn)
                if not os.path.isfile(fp):
                    continue
                if fn.endswith(".status"):
                    app = normalize_app_name(fn[: -len(".status")])
                    statuses[app] = fp
                elif fn.endswith(".log"):
                    m = re.match(r"^(.+?)-(?:guest|helper|present|trustd|relay)\.log$", fn)
                    if m:
                        app = normalize_app_name(m.group(1))
                        if os.path.getsize(fp) > 0:
                            by_app[app].append(fp)
            for app in sorted(set(by_app.keys()) | set(statuses.keys())):
                files = by_app.get(app, [])
                if not files:
                    continue
                exit_code = None
                crashed = False
                if app in statuses:
                    try:
                        st_txt = open(statuses[app], errors="replace").read()
                        m_ex = re.search(r"exit=(-?\d+)", st_txt)
                        if m_ex:
                            exit_code = int(m_ex.group(1))
                        if "alive_end=0" in st_txt or (exit_code not in (None, 0, 143)):
                            crashed = True
                    except Exception:
                        pass
                ts = os.stat(files[0]).st_mtime
                runs.append(
                    RunInfo(
                        run_id=f"zeus-smoke/{build_tag}/{app}",
                        corpus="zeus-smoke",
                        app=app,
                        build=f"smoke-{build_tag}",
                        timestamp=ts,
                        files=files,
                        exit_code=exit_code,
                        crashed=crashed,
                    )
                )

    # 4. build/ux085-*
    if "all" in corpora or "ux085" in corpora:
        for udir in sorted(glob.glob(os.path.join(root, "build", "ux085-*"))):
            if not os.path.isdir(udir):
                continue
            tag = os.path.basename(udir)
            files = [
                os.path.join(udir, fn)
                for fn in ("guest.log", "helper.log", "control.log")
                if os.path.isfile(os.path.join(udir, fn)) and os.path.getsize(os.path.join(udir, fn)) > 0
            ]
            if not files:
                continue
            ts = os.stat(files[0]).st_mtime
            crashed = False
            eval_p = os.path.join(udir, "eval.json")
            if os.path.isfile(eval_p):
                try:
                    ev = json.load(open(eval_p, errors="replace"))
                    if ev.get("crashed"):
                        crashed = True
                except Exception:
                    pass
            runs.append(
                RunInfo(
                    run_id=f"ux085/{tag}",
                    corpus="ux085",
                    app="aidoku",
                    build=tag,
                    timestamp=ts,
                    files=files,
                    crashed=crashed,
                )
            )

    return runs


def process_runs(
    runs: list[RunInfo],
    include_benign: bool = False,
) -> tuple[dict[str, ClusterStats], Counter, Counter, Counter]:
    clusters: dict[str, ClusterStats] = {}
    nserror_counts: Counter = Counter()
    gap_counts: Counter = Counter()
    exc_counts: Counter = Counter()

    for run in runs:
        per_run_counts: Counter = Counter()
        per_run_max_consec: Counter = Counter()
        per_run_examples: dict[str, tuple[str, str]] = {}
        per_run_kind: dict[str, str] = {}
        prev_tmpl: str | None = None
        cur_consec = 0
        iwc_latches: list[tuple[str, int]] = []
        turnip_example: tuple[str, str] | None = None

        for fp in run.files:
            try:
                fh = open(fp, errors="replace")
            except OSError:
                continue
            with fh:
                for raw in fh:
                    run.total_lines += 1
                    s = raw.rstrip("\r\n")

                    # Header/footer/build metadata
                    if run.corpus in ("092-live", "custom"):
                        m = RE_LAUNCH_START.search(s)
                        if m:
                            run.timestamp = float(m.group(1))
                            run.app = normalize_app_name(m.group(2))
                            continue
                        m = RE_LAUNCH_EXIT.search(s)
                        if m:
                            run.exit_code = int(m.group(1))
                            run.duration_s = float(m.group(2))
                            if run.exit_code in (133, 139, 134, 132, 135, 138, 1, 127):
                                run.crashed = True
                                run.crash_reasons.append(f"exit={run.exit_code}")
                            continue
                        m = RE_CANDIDATE.search(s)
                        if m and run.build == "unknown":
                            run.build = "cand-" + m.group(1)[:12]

                    # Telemetry capability flags
                    if s.startswith("[gap] "):
                        run.has_gap_telemetry = True
                    if s.startswith("[ca-prof"):
                        run.has_ca_prof = True
                    if "direct Android Vulkan HAL" in s and "turnip" in s.lower():
                        run.turnip_inits += 1
                        if turnip_example is None:
                            turnip_example = (fp, s[:300])

                    # Frame & FPS metrics (GPU scanout + CPU snapshot mode)
                    m_iwc = RE_IWC_COMPLETE.search(s)
                    if m_iwc:
                        run.presented_frames += 1
                        iwc_latches.append((m_iwc.group(1), int(m_iwc.group(2))))
                    elif (
                        s.startswith("AHB submitted ")
                        or RE_CA_LAYERS_ACC.search(s)
                        or RE_SNAP_OK.search(s)
                    ):
                        run.presented_frames += 1

                    if s.startswith("[ca-prof] t_ms=") and "out=new" in s:
                        run.presented_frames += 1

                    if s.startswith("[ca-prof-sum] "):
                        kv = dict(RE_KV.findall(s))
                        if "fps" in kv:
                            try:
                                run.fps_samples.append(float(kv["fps"]))
                            except ValueError:
                                pass
                        if "declines" in kv:
                            try:
                                run.declines += int(kv["declines"])
                            except ValueError:
                                pass

                    if s.startswith("[ca-layers] declined"):
                        run.declines += 1

                    # Crash & exception extraction
                    m_cr = RE_CRASH_LINE.search(s)
                    if m_cr:
                        run.crashed = True
                        pc_s = hex(int(m_cr.group(2), 16))
                        sig_s = hex(int(m_cr.group(1), 16))
                        run.crash_pcs.append(f"{sig_s}:{pc_s}")
                        run.crash_reasons.append(f"crash:{sig_s}:{pc_s}")

                    m_ex = RE_UNCAUGHT_EXC.search(s)
                    if m_ex:
                        run.crashed = True
                        exc_key = (m_ex.group(1), RE_HEX_ADDR.sub("<ADDR>", m_ex.group(2))[:120])
                        exc_counts[exc_key] += 1
                        run.crash_reasons.append(f"exc:{m_ex.group(1)}")

                    for em in RE_NSERROR.finditer(s):
                        nserror_counts[(em.group(1), em.group(2))] += 1

                    if s.startswith("[gap] "):
                        kv = dict(RE_KV.findall(s))
                        gap_counts[(kv.get("kind", "?"), kv.get("name", "?"))] += 1

                    # Normalize & cluster
                    tmpl, kind = normalize_line(s, include_benign=include_benign)
                    if tmpl is None:
                        prev_tmpl = None
                        cur_consec = 0
                        continue

                    per_run_counts[tmpl] += 1
                    per_run_kind[tmpl] = kind
                    if tmpl not in per_run_examples:
                        per_run_examples[tmpl] = (fp, s[:300])

                    if tmpl == prev_tmpl:
                        cur_consec += 1
                    else:
                        prev_tmpl = tmpl
                        cur_consec = 1
                    if cur_consec > per_run_max_consec[tmpl]:
                        per_run_max_consec[tmpl] = cur_consec

        # Synthetic signal: repeated Turnip Vulkan HAL re-init inside a single run (>=2 times)
        if run.turnip_inits >= 2 and turnip_example is not None:
            syn_tmpl = "[synthetic] metal-helper Turnip Vulkan HAL re-initialized mid-run (>=2x)"
            per_run_counts[syn_tmpl] = run.turnip_inits
            per_run_kind[syn_tmpl] = "synthetic"
            per_run_examples[syn_tmpl] = turnip_example
            per_run_max_consec[syn_tmpl] = 1

        # Compute FPS: prefer [ca-prof-sum] fps=, else same-generation IWC1 latch_ns median dt
        if run.fps_samples:
            run.fps_median = statistics.median(run.fps_samples)
        elif len(iwc_latches) >= 2:
            dts = []
            for (g1, l1), (g2, l2) in zip(iwc_latches, iwc_latches[1:]):
                if g1 == g2:
                    dt_ms = (l2 - l1) / 1e6
                    if 4.0 <= dt_ms <= 1000.0:
                        dts.append(dt_ms)
            if dts:
                run.fps_median = 1000.0 / statistics.median(dts)

        # Merge per-run counts into global clusters
        for tmpl, cnt in per_run_counts.items():
            cs = clusters.get(tmpl)
            if cs is None:
                cs = ClusterStats(template=tmpl, kind=per_run_kind.get(tmpl, "log"))
                clusters[tmpl] = cs
            cs.total_count += cnt
            cs.run_counts[run.run_id] = cnt
            cs.apps[run.app] += 1
            cs.corpora[run.corpus] += 1
            cs.builds.add(run.build)
            if cnt > cs.max_in_run:
                cs.max_in_run = cnt
            mc = per_run_max_consec[tmpl]
            if mc > cs.max_consecutive:
                cs.max_consecutive = mc
            if cnt >= 25 or mc >= 15:
                cs.loop_runs += 1
            if len(cs.examples) < 5:
                cs.examples.append(per_run_examples[tmpl])

    return clusters, nserror_counts, gap_counts, exc_counts


# ---------------------------------------------------------------------------
# Scoring & ranking
# ---------------------------------------------------------------------------

def lexical_severity(tmpl: str, kind: str) -> tuple[float, list[str]]:
    score = 0.0
    tags: list[str] = []
    for pat, w, tag in CRITICAL_PATTERNS:
        if pat.search(tmpl):
            score = max(score, w)
            tags.append(tag)
    err_w = 0.0
    for pat, w, tag in ERROR_PATTERNS:
        if pat.search(tmpl):
            err_w = max(err_w, w)
            if tag not in tags:
                tags.append(tag)
    if kind in ("crash_pc", "exception"):
        score = max(score, 3.0)
    elif kind == "synthetic":
        score = max(score, 2.5)
        tags.append("helper-reinit")
    elif kind == "nserror":
        err_w = max(err_w, 1.8)
    elif kind == "decline":
        err_w = max(err_w, 1.2)
    elif kind == "prof_skip":
        err_w = max(err_w, 1.1)
    return score + 0.5 * err_w if score > 0 else err_w, tags


def smoothed_lift(k_bad: int, n_with: int, base_rate: float, alpha: float = 2.0) -> tuple[float, float]:
    if n_with <= 0 or base_rate <= 0:
        return 0.0, 1.0
    p = (k_bad + alpha * base_rate) / (n_with + alpha)
    return p, p / base_rate


def score_clusters(
    runs: list[RunInfo],
    clusters: dict[str, ClusterStats],
    min_runs: int = 1,
) -> list[dict[str, Any]]:
    run_map = {r.run_id: r for r in runs}
    n_runs = len(runs)
    if n_runs == 0:
        return []

    # Recent window = newest 25% of runs by timestamp
    timestamps = sorted(r.timestamp for r in runs)
    recent_cutoff = timestamps[int(len(timestamps) * 0.75)]
    recent_ids = {r.run_id for r in runs if r.timestamp >= recent_cutoff}

    all_ids = set(run_map.keys())
    gap_scope_ids = {r.run_id for r in runs if r.has_gap_telemetry}
    prof_scope_ids = {r.run_id for r in runs if r.has_ca_prof}

    crash_runs = {r.run_id for r in runs if r.crashed}
    zero_runs = {r.run_id for r in runs if r.zero_frames}
    fps_eligible = {r.run_id for r in runs if r.low_fps is not None}
    low_fps_runs = {r.run_id for r in runs if r.low_fps is True}
    short_eligible = {r.run_id for r in runs if r.short_run is not None}
    short_runs = {r.run_id for r in runs if r.short_run is True}
    hang_runs = {r.run_id for r in runs if r.hang}

    def scope_rates(scope: set[str]) -> tuple[float, float, float, float, set[str], int, int]:
        sn = max(1, len(scope))
        bc = len(crash_runs & scope) / sn
        bz = len(zero_runs & scope) / sn
        fe = fps_eligible & scope
        bf = len(low_fps_runs & fe) / max(1, len(fe)) if fe else 0.0
        se = short_eligible & scope
        bs = len(short_runs & se) / max(1, len(se)) if se else 0.0
        # Recent within scope
        sc_ts = sorted(run_map[rid].timestamp for rid in scope)
        cut = sc_ts[int(len(sc_ts) * 0.75)] if sc_ts else recent_cutoff
        sc_rec = {rid for rid in scope if run_map[rid].timestamp >= cut}
        return bc, bz, bf, bs, sc_rec, max(1, len(sc_rec)), max(1, len(scope) - len(sc_rec))

    global_rates = scope_rates(all_ids)
    gap_rates = scope_rates(gap_scope_ids) if len(gap_scope_ids) >= 5 else global_rates
    prof_rates = scope_rates(prof_scope_ids) if len(prof_scope_ids) >= 5 else global_rates

    results: list[dict[str, Any]] = []
    for tmpl, cs in clusters.items():
        df = len(cs.run_counts)
        if df < min_runs:
            continue
        rids = set(cs.run_counts.keys())

        # Use telemetry-scoped baselines for [gap] and [ca-prof] so newly-enabled
        # ubiquitous telemetry does not falsely look 100x novel or 7x low-FPS
        if cs.kind == "gap" and rids <= gap_scope_ids:
            scope = gap_scope_ids
            base_crash, base_zero, base_low_fps, base_short, sc_recent, n_recent, n_old = gap_rates
        elif cs.kind == "prof_skip" and rids <= prof_scope_ids:
            scope = prof_scope_ids
            base_crash, base_zero, base_low_fps, base_short, sc_recent, n_recent, n_old = prof_rates
        else:
            scope = all_ids
            base_crash, base_zero, base_low_fps, base_short, sc_recent, n_recent, n_old = global_rates

        scope_n = max(1, len(scope))
        k_crash = len(rids & crash_runs)
        k_zero = len(rids & zero_runs)
        n_fps = len(rids & fps_eligible & scope)
        k_low_fps = len(rids & low_fps_runs & scope)
        n_short = len(rids & short_eligible & scope)
        k_short = len(rids & short_runs & scope)
        k_hang = len(rids & hang_runs)

        p_crash, lift_crash = smoothed_lift(k_crash, df, base_crash, alpha=2.5)
        p_zero, lift_zero = smoothed_lift(k_zero, df, base_zero, alpha=2.5)
        p_low_fps, lift_low_fps = smoothed_lift(k_low_fps, n_fps, base_low_fps, alpha=2.0) if n_fps else (0.0, 1.0)
        p_short, lift_short = smoothed_lift(k_short, n_short, base_short, alpha=2.0) if n_short else (0.0, 1.0)

        idf = math.log((scope_n + 1.0) / (df + 1.0))
        df_recent = len(rids & sc_recent)
        df_old = df - df_recent
        recent_rate = df_recent / n_recent
        old_rate = df_old / n_old
        novelty_ratio = (recent_rate + 0.008) / (old_rate + 0.008)
        novelty_score = max(0.0, min(2.0, math.log2(novelty_ratio) * 0.45)) if df_recent >= 1 else 0.0

        sev_score, tags = lexical_severity(tmpl, cs.kind)

        loop_score = 0.0
        if cs.max_in_run >= 20 or cs.max_consecutive >= 10:
            loop_score = min(3.5, 0.55 * math.log10(max(1, cs.max_in_run)) + 0.4 * math.log1p(cs.loop_runs))
            if cs.max_consecutive >= 15:
                loop_score += 0.6
                tags.append("loop-storm")
            else:
                tags.append("repeated")

        def lift_pts(lift: float, k: int, weight: float) -> float:
            if lift <= 1.10 or k == 0:
                return 0.0
            return weight * math.log(lift) * min(2.2, math.log1p(k) * 0.85)

        corr_crash = lift_pts(lift_crash, k_crash, 3.0)
        corr_zero = lift_pts(lift_zero, k_zero, 2.3)
        corr_fps = lift_pts(lift_low_fps, k_low_fps, 2.0)
        corr_short = lift_pts(lift_short, k_short, 1.8)
        corr_hang = 0.9 * math.log1p(k_hang) if k_hang else 0.0
        outcome_score = corr_crash + corr_zero + corr_fps + corr_short + corr_hang

        support_bonus = min(1.8, 0.45 * math.log1p(df))
        if df == 1 and sev_score < 2.5 and loop_score < 1.5:
            support_bonus -= 0.8

        ubiquity_penalty = 0.0
        if df / scope_n > 0.35 and sev_score < 1.2 and outcome_score < 0.8 and loop_score < 1.0:
            ubiquity_penalty = 2.5

        app_count = len(cs.apps)
        rarity_score = min(1.0, idf * 0.14) + (0.25 if 1 <= app_count <= 3 and df >= 2 else 0.0)

        total_score = (
            sev_score * 1.45
            + outcome_score * 1.35
            + loop_score * 1.15
            + novelty_score * 0.6
            + rarity_score * 0.5
            + support_bonus
            - ubiquity_penalty
        )

        top_runs = sorted(
            cs.run_counts.items(),
            key=lambda kv: (run_map[kv[0]].crashed, kv[1]),
            reverse=True,
        )[:4]

        results.append(
            {
                "template": tmpl,
                "kind": cs.kind,
                "score": round(total_score, 3),
                "components": {
                    "sev": round(sev_score, 2),
                    "outcome": round(outcome_score, 2),
                    "loop": round(loop_score, 2),
                    "novelty": round(novelty_score, 2),
                    "rarity": round(rarity_score, 2),
                },
                "tags": sorted(set(tags)),
                "df": df,
                "scope_n": scope_n,
                "total": cs.total_count,
                "apps": dict(cs.apps.most_common(6)),
                "app_count": app_count,
                "corpora": dict(cs.corpora),
                "builds": len(cs.builds),
                "max_in_run": cs.max_in_run,
                "max_consecutive": cs.max_consecutive,
                "loop_runs": cs.loop_runs,
                "idf": round(idf, 2),
                "df_recent": df_recent,
                "df_old": df_old,
                "novelty_ratio": round(novelty_ratio, 2),
                "crash": {"k": k_crash, "n": df, "rate": round(k_crash / df, 3), "lift": round(lift_crash, 2)},
                "zero_frames": {"k": k_zero, "n": df, "rate": round(k_zero / df, 3), "lift": round(lift_zero, 2)},
                "low_fps": {
                    "k": k_low_fps,
                    "n": n_fps,
                    "rate": round(k_low_fps / n_fps, 3) if n_fps else None,
                    "lift": round(lift_low_fps, 2),
                },
                "short_run": {
                    "k": k_short,
                    "n": n_short,
                    "rate": round(k_short / n_short, 3) if n_short else None,
                    "lift": round(lift_short, 2),
                },
                "hang_k": k_hang,
                "top_runs": [{"run_id": rid, "count": cnt, "crashed": run_map[rid].crashed} for rid, cnt in top_runs],
                "examples": [{"file": f, "line": ln} for f, ln in cs.examples[:3]],
            }
        )

    results.sort(key=lambda r: r["score"], reverse=True)
    return results


# ---------------------------------------------------------------------------
# Report formatting
# ---------------------------------------------------------------------------

def format_item(idx: int, r: dict[str, Any], root: str) -> str:
    apps_str = ", ".join(f"{a}({c})" for a, c in list(r["apps"].items())[:4])
    if r["app_count"] > 4:
        apps_str += f" +{r['app_count']-4}"
    cr = r["crash"]
    zr = r["zero_frames"]
    lf = r["low_fps"]
    sr = r["short_run"]
    lf_s = f"{lf['k']}/{lf['n']}({lf['lift']}x)" if lf["n"] else "-"
    sr_s = f"{sr['k']}/{sr['n']}({sr['lift']}x)" if sr["n"] else "-"
    comp = r["components"]
    lines = [
        f"{idx:2d}. [score={r['score']:.2f} | sev={comp['sev']} out={comp['outcome']} loop={comp['loop']} nov={comp['novelty']}] ({r['kind']}) {r['template']}",
        f"    runs={r['df']}/{r['scope_n']} total={r['total']} max/run={r['max_in_run']} consec={r['max_consecutive']} apps=[{apps_str}] recent={r['df_recent']}/{r['df']} ({r['novelty_ratio']}x)",
        f"    crash={cr['k']}/{cr['n']}({cr['lift']}x)  zero_frames={zr['k']}/{zr['n']}({zr['lift']}x)  low_fps={lf_s}  short_run={sr_s}  tags={','.join(r['tags']) or '-'}",
    ]
    if r["examples"]:
        ex = r["examples"][0]
        rel = os.path.relpath(ex["file"], root) if ex["file"].startswith(root) else ex["file"]
        lines.append(f"    ex: {ex['line'][:220]}")
        lines.append(f"    in: {rel}  (also: {', '.join(tr['run_id'] for tr in r['top_runs'][:3])})")
    return "\n".join(lines)


def print_report(
    runs: list[RunInfo],
    scored: list[dict[str, Any]],
    nserrors: Counter,
    gaps: Counter,
    excs: Counter,
    root: str,
    top_n: int,
) -> None:
    n = len(runs)
    by_corpus = Counter(r.corpus for r in runs)
    n_crash = sum(1 for r in runs if r.crashed)
    n_zero = sum(1 for r in runs if r.zero_frames)
    fps_el = [r for r in runs if r.low_fps is not None]
    n_low = sum(1 for r in fps_el if r.low_fps)
    short_el = [r for r in runs if r.short_run is not None]
    n_short = sum(1 for r in short_el if r.short_run)
    total_lines = sum(r.total_lines for r in runs)

    print("=" * 92)
    print(f"IOSWINE LOGMINE REPORT  |  runs={n}  lines={total_lines:,}  clusters={len(scored):,}")
    print(f"Corpora: {dict(by_corpus)}")
    print(
        f"Baselines: crash={n_crash}/{n} ({100*n_crash/max(1,n):.1f}%)  "
        f"zero_frames={n_zero}/{n} ({100*n_zero/max(1,n):.1f}%)  "
        f"low_fps(<15)={n_low}/{len(fps_el)} ({100*n_low/max(1,len(fps_el)):.1f}%)  "
        f"short_run(<=15s stop)={n_short}/{len(short_el)} ({100*n_short/max(1,len(short_el)):.1f}%)"
    )
    print("=" * 92)

    print(f"\n### TOP {top_n} SUSPICIOUS SIGNALS (COMPOSITE SCORE)")
    for i, r in enumerate(scored[:top_n], 1):
        print(format_item(i, r, root))

    print("\n### TOP 15 CRASH-CORRELATED SIGNALS (df >= 2, lift >= 1.5x, non-crash_pc)")
    crash_top = [
        r for r in scored
        if r["df"] >= 2 and r["crash"]["lift"] >= 1.5 and r["kind"] != "crash_pc"
    ]
    crash_top.sort(key=lambda r: (r["crash"]["lift"] * math.log1p(r["crash"]["k"]), r["score"]), reverse=True)
    for i, r in enumerate(crash_top[:15], 1):
        print(format_item(i, r, root))

    print("\n### TOP 15 LOOP / RETRY-STORM SIGNALS (max_in_run >= 25)")
    loop_top = [r for r in scored if r["max_in_run"] >= 25]
    loop_top.sort(key=lambda r: (r["components"]["loop"], r["max_in_run"]), reverse=True)
    for i, r in enumerate(loop_top[:15], 1):
        print(format_item(i, r, root))

    print("\n### TOP 15 ZERO-FRAME / SHORT-RUN ('USER GAVE UP') SIGNALS (df >= 2)")
    ux_top = [
        r for r in scored
        if r["df"] >= 2 and (r["zero_frames"]["lift"] >= 1.5 or r["short_run"]["lift"] >= 1.5)
    ]
    ux_top.sort(
        key=lambda r: max(
            r["zero_frames"]["lift"] * math.log1p(r["zero_frames"]["k"]),
            r["short_run"]["lift"] * math.log1p(r["short_run"]["k"]),
        ),
        reverse=True,
    )
    for i, r in enumerate(ux_top[:15], 1):
        print(format_item(i, r, root))

    print("\n### TOP 15 LOW-FPS CORRELATED SIGNALS (n_fps >= 3, lift >= 1.25x)")
    fps_top = [r for r in scored if r["low_fps"]["n"] >= 3 and r["low_fps"]["lift"] >= 1.25]
    fps_top.sort(key=lambda r: (r["low_fps"]["lift"] * math.log1p(r["low_fps"]["k"]), r["score"]), reverse=True)
    for i, r in enumerate(fps_top[:15], 1):
        print(format_item(i, r, root))

    print("\n### TOP 15 NOVEL SIGNALS (RECENT 25% WITHIN SCOPE, novelty >= 2.5x, df >= 2)")
    nov_top = [r for r in scored if r["df"] >= 2 and r["novelty_ratio"] >= 2.5 and r["components"]["sev"] > 0]
    nov_top.sort(key=lambda r: (r["novelty_ratio"] * math.log1p(r["df_recent"]), r["score"]), reverse=True)
    for i, r in enumerate(nov_top[:15], 1):
        print(format_item(i, r, root))

    print("\n### TOP 15 [gap] SIGNALS CORRELATED WITH BAD OUTCOMES (WITHIN GAP-ENABLED RUNS)")
    gap_top = [r for r in scored if r["kind"] == "gap" and r["df"] >= 2]
    gap_top.sort(key=lambda r: (r["components"]["outcome"], r["score"]), reverse=True)
    for i, r in enumerate(gap_top[:15], 1):
        print(format_item(i, r, root))

    print("\n### TOP 20 NSERROR DOMAINS / CODES")
    for (dom, code), cnt in nserrors.most_common(20):
        print(f"  {cnt:5d}  {dom}  Code={code}")

    print("\n### TOP 15 UNCAUGHT EXCEPTIONS")
    for (name, reason), cnt in excs.most_common(15):
        print(f"  {cnt:5d}  {name}: {reason}")


def main() -> int:
    ap = argparse.ArgumentParser(description="Log-mining bug hunter for ioswine logs.")
    ap.add_argument("--root", default=".", help="Repo root containing build/ log directories (default: .)")
    ap.add_argument(
        "--corpus",
        default="all",
        help="Comma-separated corpora: all, 092-live, overnight, zeus-smoke, ux085 (default: all)",
    )
    ap.add_argument("--app", default=None, help="Filter to a single normalized app name (e.g. duckduckgo)")
    ap.add_argument("--min-runs", type=int, default=1, help="Minimum run frequency for clusters (default: 1)")
    ap.add_argument("--top", type=int, default=35, help="Number of top composite signals to print (default: 35)")
    ap.add_argument("--include-benign", action="store_true", help="Include routine startup/telemetry lines")
    ap.add_argument("--json", dest="json_out", default=None, help="Write full structured JSON report to path")
    ap.add_argument("paths", nargs="*", help="Optional explicit log files or directories")
    args = ap.parse_args()

    root = os.path.abspath(args.root)
    corpora = {c.strip() for c in args.corpus.split(",") if c.strip()}

    runs = discover_runs(root, corpora, args.paths)
    if not runs:
        print(f"No log runs found under {root} (corpus={args.corpus})", file=sys.stderr)
        return 1

    clusters, nserrors, gaps, excs = process_runs(runs, include_benign=args.include_benign)

    if args.app:
        target = normalize_app_name(args.app)
        runs = [r for r in runs if r.app == target]
        if not runs:
            print(f"No runs matched app={target}", file=sys.stderr)
            return 1
        clusters, nserrors, gaps, excs = process_runs(runs, include_benign=args.include_benign)

    scored = score_clusters(runs, clusters, min_runs=args.min_runs)
    print_report(runs, scored, nserrors, gaps, excs, root, args.top)

    if args.json_out:
        out_dir = os.path.dirname(os.path.abspath(args.json_out))
        if out_dir:
            os.makedirs(out_dir, exist_ok=True)
        payload = {
            "summary": {
                "runs": len(runs),
                "clusters": len(scored),
                "corpora": dict(Counter(r.corpus for r in runs)),
                "crashed_runs": sum(1 for r in runs if r.crashed),
                "zero_frame_runs": sum(1 for r in runs if r.zero_frames),
            },
            "top_signals": scored[:300],
            "nserrors": [{"domain": d, "code": c, "count": n} for (d, c), n in nserrors.most_common(50)],
            "exceptions": [{"name": nm, "reason": rs, "count": n} for (nm, rs), n in excs.most_common(30)],
            "runs": [
                {
                    "run_id": r.run_id,
                    "corpus": r.corpus,
                    "app": r.app,
                    "build": r.build,
                    "exit_code": r.exit_code,
                    "duration_s": r.duration_s,
                    "crashed": r.crashed,
                    "presented_frames": r.presented_frames,
                    "fps_median": round(r.fps_median, 2) if r.fps_median is not None else None,
                    "declines": r.declines,
                    "turnip_inits": r.turnip_inits,
                }
                for r in runs
            ],
        }
        with open(args.json_out, "w") as fh:
            json.dump(payload, fh, indent=2)
        print(f"\nWrote JSON report to {args.json_out}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
