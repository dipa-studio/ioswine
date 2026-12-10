# Same-phone TCP echo latency

Run from the repository root with the usual `tools/dev.sh` device configured. The first command builds only a Linux control/peer, an arm64 Android ELF and an arm64 iOS Mach-O. The latter imports ordinary `/usr/lib/libSystem.B.dylib` socket and clock functions. No production networking changes or APK install are required.

```bash
t=tests/apps/NetProbe/latency
bash "$t/build.sh"
python3 -B "$t/phone.py"                              # native and guest → same phone loopback echo peer
python3 -B "$t/phone.py" --phone-tail-ip 100.x.y.z    # substitute the phone's actual Tailscale IPv4
```

The optional remote run first checks this PC's Tailscale IPv4 and the named online peer in `tailscale status --json`. It binds a temporary listener to **that local Tailscale IP only**, accepts the specified source IP only, verifies the run tag and exact 16-byte request sequence, and exits after five streams. The loopback peer runs on the phone and binds `127.0.0.1` only. In both cases the phone's native client checks a full echo before the comparison starts. No public host, ICMP, DNS or TLS is measured.

Both clients run as shell UID 2000, with the same network namespace, endpoint, `TCP_NODELAY`, 16-byte payload and pacing: at most one exchange per 10 ms and one outstanding at a time; a slow exchange is never pipelined. Each **A–B–B–A** leg (A = Android ELF, B = Mach-O loaded by ioswine) gets one persistent TCP connection. After 16 unmeasured warmups, 256 complete sends/verified echoes are timed with `CLOCK_MONOTONIC_RAW`, in nanoseconds. Connect, loader startup, sleep and logging are outside each RTT. Both kernel socket deadlines are 2 s; each process and the echo peer also have finite lifetimes. Keep foreground workload and network path stable throughout each comparison.

The runner uses the installed loader, iOS shared cache, TLS site table and LSK. `--loader /absolute/ioswine-loader --lsk /absolute/libsystem_kernel.dylib` stages a candidate in the run's private directory, e.g. to test a socket fix without updating the installed runtime. The device script records UID/groups, kernel, SELinux state and artifact hashes; it never changes SELinux or the device's network settings.

**Output:** each run prints `build/net-latency-<tag>/`. `results/{1-native,2-guest,3-guest,4-native}.log` retain all verified RTTs. `summary.json` reports nearest-rank p50/p95/p99/max and raw `>=100 ms` counts per leg and pooled by client (512 samples each), error/timeout counts and guest-minus-native p50/p95. `observed_target_met` means both added quantiles are ≤3 ms and no measured guest RTT was ≥100 ms above the native median. Tail counts relative to that same median are given for **both** arms. A rare remote-network spike cannot be assigned to the runtime from independent packets; compare the loopback result and repeat outliers. This is observed application TCP RTT, not a physical-network ICMP ping or HTTPS handshake.

Wrong payloads, unexpected binary identity, changed endpoints, missing legs/sequences or timeouts prevent a complete comparison. Raw files survive failures. The runner retains failed stages on the phone and removes only its successful unique stage. To re-analyze:

```bash
python3 -B "$t/analyze.py" build/net-latency-<tag>/results
```

**Host controls:** `python3 -B "$t/test.py"` after `build.sh`. Exercises real host loopback ABBA and separate wrong-byte, truncated and timed-out responses; uses synthetic durations for the 3 ms and +100 ms criteria. Host ELF versus host ELF is labeled `host-control`, and the ordinary device analyzer refuses it as phone evidence.
