#!/usr/bin/env python3
"""Exercise the actual listener and desktop JDK transport; never label this as a phone run."""
import json
from pathlib import Path
import secrets
import select
import subprocess
import sys
import tempfile
import threading

from analyze import ARMS, analyze, stats


def must_reject(directory, mutate, name):
    path = directory / name
    original = path.read_text()
    changed = mutate(original)
    assert changed != original
    path.write_text(changed)
    try:
        analyze(directory, True)
    except ValueError:
        pass
    else:
        raise AssertionError(f"incorrectly accepted corrupted {name}")
    finally:
        path.write_text(original)


def block_checks(run, summary, tag):
    assert summary['plan'] == 'blocks' and summary['warm_comparison_valid']
    for arm in summary['runs'].values():
        assert list(arm['requests_per_connection'].values()) == [15] * 10
    # Keep both ends' records from seven complete blocks. Interpreted as a
    # 105-request stress case this has six actual socket switches per arm.
    with tempfile.TemporaryDirectory(dir=run) as tmp:
        subset = Path(tmp)
        for name in ('server', *ARMS):
            lines = []
            for line in (run / (name + '.log')).read_text().splitlines():
                words = line.split()
                if words[:2] in (['WH', 'PLAN'], ['WH', 'START']):
                    words[-1] = 'stress'
                if words[:2] in (['WH', 'GET'], ['WH', 'SAMPLE']):
                    if int(words[4]) >= 105:
                        continue
                    if words[:2] == ['WH', 'SAMPLE'] and words[4] == '15':
                        words[-1] = '123000000'
                lines.append(' '.join(words))
            (subset / (name + '.log')).write_text('\n'.join(lines) + '\n')
        rotated = analyze(subset, True)
        assert not rotated['warm_comparison_valid'] and 'guest_minus_native_quantiles_ms' not in rotated
        for arm in rotated['runs'].values():
            assert [v['seq'] for v in arm['switches']] == [15, 30, 45, 60, 75, 90]
            assert arm['switches'][0]['ms'] == 123 and arm['all_requests']['at_least_100ms'] >= 1
    # A connection switch with matching client and server evidence is still
    # invalid *inside* a measured block. No replacement sample is accepted.
    with tempfile.TemporaryDirectory(dir=run) as tmp:
        bad = Path(tmp)
        for name in ('server', *ARMS):
            lines = []
            for line in (run / (name + '.log')).read_text().splitlines():
                words = line.split()
                if words[:5] in (['WH', 'GET', tag, 'g1', '8'], ['WH', 'SAMPLE', tag, 'g1', '8']):
                    words[5:7] = ['1001', '0']
                lines.append(' '.join(words))
            (bad / (name + '.log')).write_text('\n'.join(lines) + '\n')
        try:
            analyze(bad, True)
        except ValueError as e:
            assert 'unplanned connection boundary' in str(e), e
        else:
            raise AssertionError('accepted mid-block rotation')


def main(out, plan):
    tag = secrets.token_hex(6)
    run = Path(tempfile.mkdtemp(prefix="control-", dir=out))
    java = ["java", "-Xmx96m", "-cp", str(out / "classes"), "WarmHttp"]
    with (run / "server.log").open("w") as log, subprocess.Popen(
        java + ["server", tag, plan], stdout=subprocess.PIPE, stderr=log, text=True
    ) as server:
        thread = None
        try:
            if not select.select([server.stdout], [], [], 10)[0]:
                raise TimeoutError("listener did not become ready")
            ready = server.stdout.readline()
            log.write(ready)
            log.flush()
            fields = ready.split()
            assert fields[:4] == ["WH", "READY", tag, "127.0.0.1"], ready
            # Drain server receipts continuously; a full pipe must not perturb the clients.
            def drain():
                for line in server.stdout:
                    log.write(line)
            thread = threading.Thread(target=drain)
            thread.start()
            for arm in ARMS:
                with (run / (arm + ".log")).open("w") as client:
                    subprocess.run(java + ["client", tag, arm, fields[4], plan], stdout=client,
                                   stderr=client, check=True, timeout=60)
            assert server.wait(timeout=5) == 0
        finally:
            if server.poll() is None:
                server.kill()
            server.wait()
            if thread:
                thread.join()
    summary = analyze(run, True)
    (run / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    if plan == 'blocks':
        block_checks(run, summary, tag)
        print(f'PASS: 600 loopback HTTP GETs, 40 planned connections, 400 measured samples; '
              f'rejected mid-block switch, stress reports switches/stall without warm delta; JDK host only; {run}')
        return
    assert stats(range(1, 101)) == {"p50": .00005, "p95": .000095, "p99": .000099, "max": .0001}
    try:
        analyze(run)
    except ValueError:
        pass
    else:
        raise AssertionError("desktop JDK logs accepted as Android/NSURLSession")
    connection = summary['runs']['g1']['connection_id']
    must_reject(run, lambda text: text.replace(f"g1 20 {connection} 20\n", f"g1 20 {connection} 0\n"), "server.log")
    must_reject(run, lambda text: text.replace(f"g1 20 {connection} ", f"g1 20 64 "), "g1.log")
    must_reject(run, lambda text: text.replace(f"WH GET {tag} n2 7 ", "omitted "), "server.log")
    # Warmups are excluded and a 123 ms outlier remains visible in max + spike count.
    path = run / "g1.log"
    original = path.read_text()
    try:
        lines = original.splitlines()
        for i, line in enumerate(lines):
            if line.startswith("WH SAMPLE "):
                words = line.split()
                seq = int(words[4])
                words[-1] = "900000000" if seq < 5 else ("123000000" if seq == 71 else "1000000")
                lines[i] = ' '.join(words)
        path.write_text('\n'.join(lines) + '\n')
        arm = analyze(run, True)['runs']['g1']
        assert arm['ms'] == {"p50": 1, "p95": 1, "p99": 1, "max": 123}
        assert arm['slowest_seq'] == 71 and arm['at_least_100ms'] == 1
    finally:
        path.write_text(original)
    print(f"PASS: 420 actual loopback HTTP/1.1 GETs, 4 reused connections, JDK-only labels; "
          f"receipt, warmup, spike and percentile controls; {run}")


if __name__ == '__main__':
    main(Path(sys.argv[1] if len(sys.argv) > 1 else 'build/net-warm-http').resolve(),
         sys.argv[2] if len(sys.argv) > 2 else 'stress')
