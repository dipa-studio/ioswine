# Warm HTTP/1.1 application latency on one phone

This opt-in NetProbe build compares Apple's real `NSURLSession` completion handler with Android's platform `HttpURLConnection`. The peer is a small Java listener on **the phone's `127.0.0.1`**. Both clients use the same listener, same UID, serial GETs, and an exact short response body. There is no DNS name, TLS, Internet connection, or raw TCP RTT measurement. The normal NetProbe app and the separate `latency/` socket fixture are unchanged.

## Build and host control

From the tree root, with the installed Android SDK/NDK and JDK:

```sh
bash tests/apps/NetProbe/warm-http/build.sh
PYTHONDONTWRITEBYTECODE=1 python3 tests/apps/NetProbe/warm-http/host_test.py build/net-warm-http blocks
```

The build produces a separate `build/net-warm-http/NetProbe.app`, `warm-http.jar` (DEX for ART), and desktop Java class files. The block host check sends 600 real GETs across 40 connections. It rejects a mid-block rotation even when both receipts agree, and verifies that a 123 ms rotation in a stress trace remains visible without a warm delta. Desktop JDK controls are not phone latency measurements.

## Private device run (integration lead)

Use the project's `tools/dev.sh` staging workflow. Create a fresh shell-owned directory under `/data/local/tmp/ioswine`, with `NetProbe.app/{NetProbe,Info.plist}`, `warm-http.jar`, and `device.sh` from this fixture. Use the same candidate loader and kernel as the raw comparison. By default the script looks in the stage for `loader` and `kernel.dylib`; `IOSWINE_HTTP_LOADER` and `IOSWINE_LSK` can point at their private absolute paths instead. The existing cache, TLS-sites and sysroot are used in place (`IOSWINE_DSC`, `IOSWINE_TLS`, `IOSWINE_SYSROOT` may override the defaults). Match the known working guest network environment; leave IPC tracing and unrelated profilers off in timed runs.

In that stage, as **uid 2000**, run `device.sh TAG blocks` for the latency comparison and `device.sh TAG stress` for the separate 105-request single-stream outcome (fresh 1–24 character lowercase/digit tag for each). Each starts an ART listener on a kernel-selected loopback port and runs **Android → guest → guest → Android**, each client in a fresh process. The two plans write `results-blocks` and `results-stress`, with separate homes. The old one-argument invocation still writes `results` using the stress plan. Keep the four client logs, `server.log` and `identity.txt` (runtime/fixture hashes, UID and kernel), including on failure. Analyze on the PC:

```sh
python3 tests/apps/NetProbe/warm-http/analyze.py /path/to/results
```

For example, with the candidate already placed at `loader` and `kernel.dylib` in a new private shell-owned stage whose `NetProbe.app/` subdirectory exists:

```sh
stage=warm-http-083b  # name of that fresh directory under /data/local/tmp/ioswine
out=build/net-warm-http
tools/dev.sh push "$out/NetProbe.app/NetProbe" "$stage/NetProbe.app/NetProbe"
tools/dev.sh push "$out/NetProbe.app/Info.plist" "$stage/NetProbe.app/Info.plist"
tools/dev.sh push "$out/warm-http.jar" "$stage/warm-http.jar"
tools/dev.sh push tests/apps/NetProbe/warm-http/device.sh "$stage/device.sh"
for plan in blocks stress; do
    tools/dev.sh root "cd /data/local/tmp/ioswine/$stage && su 2000 sh ./device.sh warm083b$plan $plan"
    tools/dev.sh pull "/data/local/tmp/ioswine/$stage/results-$plan" "$out/zeus-083b-$plan"
done
python3 tests/apps/NetProbe/warm-http/analyze.py "$out/zeus-083b-blocks"
python3 tests/apps/NetProbe/warm-http/analyze.py "$out/zeus-083b-stress"
```

## What counts as a comparison

- **Blocks:** each arm has exactly ten connections × 15 serial GETs on the same origin. On each accepted socket ordinals **0–3** open and warm it, **4–13** are the ten measured warm requests, and **14** returns `Connection: close` to retire it. Every measured response advertises `Connection: keep-alive`; the server, not a client-specific pool flush, defines the boundary for both platforms. This fixes 100 measured requests per arm / 200 per client before running. An extra connection, retry, missing request or wrong ordinal invalidates the entire comparison. Raw timings, maxima and counts ≥100 ms are retained for all requests, including the predeclared warmup and teardown windows.
- **Stress:** each arm still attempts 105 requests without a planned retirement before the last response. Rotations do not abort the client: all 105 samples, socket switches and the time of each switch are retained. Any switch sets `warm_comparison_valid: false`, suppresses the pooled warm deltas and makes the analyzer exit **3** after writing the diagnostic JSON. Missing/invalid evidence exits **1**. The earlier zeus run `warm-http-w08346cf79f7` saw guest seq 0–15 on ID 2 and seq 16 on ID 3; that incomplete run established a switch, not its cause or a warm latency result.
- The guest explicitly sets `HTTPMaximumConnectionsPerHost=1`; this limits concurrent connections, not the lifetime of a particular connection. Both clients bypass caches and validate HTTP 200, the complete sequence-specific body, and the echoed ID/ordinal for each response. The analyzer joins each one to the independent server GET for that **accepted TCP socket** in wire arrival order, and checks all four arms in ABBA order. `Keep-Alive: timeout=30, max=15` (256 for stress) makes the server policy explicit; the idle read timeout is 30 s. The listener honors a client's `Connection: close` and reports it.
- **Rotation diagnostics:** `WHX FIRST` logs server monotonic time, peer port, sequence and close headers; `WHX CLOSE` records last sequence, count, elapsed idle time and whether the close was planned, requested, peer EOF, socket error or idle timeout. In stress mode only, `WHX TX` records CFNetwork transactions reported as new, connecting or proxied with sequence, protocol and local port when supplied. Match local port to the listener's peer port. EOF shows the peer closed, not why its connection pool retired it. Blocks use no metrics delegate.
- Android times from `getResponseCode()` through reading the complete body, with `System.nanoTime()`. The guest times from immediately before task `resume` through entry to the completion callback holding the complete body, with `mach_absolute_time()` and the reported timebase. URL/task setup, result checking and printing are outside the samples. The Android bound includes synchronous framework work; the guest bound includes callback scheduling. The listener writes headers and body in one small write and enables `TCP_NODELAY` on its side. Neither client forces its stack's internal TCP policy.
- The JSON reports nearest-rank **p50/p95/p99/max**, by run and pooled by client, plus guest-minus-native differences at each statistic. Inspect raw maxima, their sequence numbers and the counts ≥100 ms; a small median does not clear a large stall. The maxima come from different requests. This measures **warm, local, plain HTTP application latency**, not HTTPS reuse, radio latency, or a scheduler diagnosis.
