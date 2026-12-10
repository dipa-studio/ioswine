#!/usr/bin/env python3
"""Join per-accept server receipts to app-level elapsed samples. All four runs are mandatory."""
import argparse
import json
import math
from pathlib import Path
import re

ARMS = ("n1", "g1", "g2", "n2")
WARM = 5
TOTAL = WARM + 100
BLOCK = 15
BLOCKS = 10


def require(ok, message):
    if not ok:
        raise ValueError(message)


def records(path):
    result = []
    for line in path.read_text(errors="replace").splitlines():
        if line.startswith("WH "):
            words = line.split()
            require(len(words) >= 2 and words[1] != "FAIL", f"{path}: {line}")
            result.append(words[1:])
    return result


def stats(ns):
    ordered = sorted(ns)
    return {key: ordered[math.ceil(len(ns) * q) - 1] / 1e6
            for key, q in (("p50", .5), ("p95", .95), ("p99", .99), ("max", 1))}


def timings(samples):
    slowest = max(samples, key=lambda pair: pair[1])
    return {"ms": stats([ns for _, ns in samples]), "slowest_seq": slowest[0],
            "at_least_100ms": sum(ns >= 100_000_000 for _, ns in samples)}


def analyze(directory, host_control=False):
    server = records(directory / "server.log")
    require(server and len(server[0]) == 4 and server[0][0] == "READY", "missing listener identity")
    _, tag, ip, port = server[0]
    require(re.fullmatch(r"[a-z0-9]{1,24}", tag) and ip == "127.0.0.1" and 0 < int(port) < 65536, "invalid endpoint")
    legacy = len(server) < 2 or server[1][:1] != ["PLAN"]
    plan = "stress"
    if not legacy:
        require(len(server[1]) == 3 and server[1][:2] == ["PLAN", tag] and server[1][2] in ("blocks", "stress"), "unknown plan")
        plan = server[1][2]
    total = BLOCK * BLOCKS if plan == "blocks" else TOTAL
    offset = 1 if legacy else 2
    require(server[-1] == ["DONE", tag] and len(server) == len(ARMS) * total + offset + 1, "incomplete or extra server requests")
    connections = set()
    pools = {"native": [], "guest": []}
    runs = {}
    stress_ok = True
    for arm_index, arm in enumerate(ARMS):
        impl = "jdk" if host_control else ("android" if arm.startswith("n") else "guest")
        lines = records(directory / (arm + ".log"))
        start = ["START", impl, tag, arm, ip, port] + ([] if legacy else [plan])
        require(len(lines) == total + 2 and lines[0] == start and
                lines[-1] == ["END", tag, arm], f"{arm}: wrong client, endpoint, run or sample count")
        all_samples, measured, excluded, switches = [], [], [], []
        counts = {}
        previous = None
        for i, words in enumerate(lines[1:-1]):
            require(len(words) == (6 if legacy else 7) and words[:4] == ["SAMPLE", tag, arm, str(i)], f"{arm}/{i}: invalid sample")
            observed, ns = int(words[4]), int(words[-1])
            ordinal = i if legacy else int(words[5])
            require(0 < observed <= 1024 and ns > 0 and observed not in connections, f"{arm}/{i}: invalid elapsed time or socket identity")
            receipt = server[offset + arm_index * total + i]
            require(receipt == ["GET", tag, arm, str(i), str(observed), str(ordinal)], f"{arm}/{i}: receipt mismatch")
            require(ordinal == counts.get(observed, 0), f"{arm}/{i}: invalid per-socket ordinal")
            counts[observed] = ordinal + 1
            sample = (i, ns)
            all_samples.append(sample)
            if plan == "blocks":
                require(ordinal == i % BLOCK and ((i % BLOCK == 0) == (observed != previous)),
                        f"{arm}/{i}: unplanned connection boundary, id={observed} ordinal={ordinal}; no warm comparison")
                in_window = 4 <= ordinal < BLOCK - 1
            else:
                in_window = i >= WARM
                if previous is not None and previous != observed:
                    switches.append({"seq": i, "from_id": previous, "to_id": observed, "ordinal": ordinal, "ms": ns / 1e6})
            (measured if in_window else excluded).append(sample)
            previous = observed
        connections.update(counts)
        runs[arm] = {"client": impl, "requests_per_connection": counts, "all_requests": timings(all_samples)}
        if plan == "stress":
            runs[arm].update({"single_stream": not switches, "switches": switches})
            if switches:
                stress_ok = False
                continue  # all 105 times are reported above, but this arm is not a warm control
            runs[arm]["connection_id"] = previous
        runs[arm].update(timings(measured))
        runs[arm]["outside_window"] = timings(excluded)
        pools["native" if arm.startswith("n") else "guest"].extend(ns for _, ns in measured)
    report = {"experiment": "JDK host control" if host_control else "Android HttpURLConnection vs iOS NSURLSession",
              "transport": f"HTTP/1.1 127.0.0.1:{port}", "tag": tag, "plan": plan, "runs": runs,
              "window": "10 blocks, ordinals 4..13 per block" if plan == "blocks" else "one connection, seq 5..104",
              "warmup_per_arm": 4 * BLOCKS if plan == "blocks" else WARM,
              "teardown_per_arm": BLOCKS if plan == "blocks" else 0,
              "warm_comparison_valid": stress_ok, "measured_per_arm": 100 if stress_ok else None}
    if not stress_ok:
        return report
    native, guest = stats(pools["native"]), stats(pools["guest"])
    deltas = {key: round(guest[key] - native[key], 6) for key in native}
    return {**report, "native_arms_ms": native, "guest_arms_ms": guest,
            "guest_minus_native_quantiles_ms": deltas,
            "statistics_over_3ms_extra": [key for key, delta in deltas.items() if delta > 3],
            "statistics_at_least_100ms_extra": [key for key, delta in deltas.items() if delta >= 100]}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--host-control", action="store_true", help="require all four clients to be desktop JDK, never device evidence")
    args = parser.parse_args()
    try:
        report = analyze(args.directory, args.host_control)
        print(json.dumps(report, indent=2))
        if not report['warm_comparison_valid']:
            parser.exit(3, 'warm-http: complete stress run with connection rotation; no warm comparison\n')
    except (OSError, ValueError) as e:
        parser.exit(1, f"warm-http: {e}\n")
