# Android loopback HTTPS fixture

`netprobe-tls` binds only `127.0.0.1` and serves `GET /fixture.json` over
HTTP/1.0 or HTTP/1.1. The host and Android arm64 binaries use the same rustls
server and ring provider. Android needs neither a Java runtime invocation nor
an OpenSSL executable. This is a separate process from the iOS guest.

## Build and verify on the host

From the repository root (Linux x86_64):

```sh
out=$PWD/build/android-tls-079
bash tests/apps/NetProbe/android-tls/build.sh "$out"   # needs a new directory
python3 -B tests/apps/NetProbe/android-tls/host-check.py "$out"  # repeatable
```

Build prerequisites: Cargo with the locked crates already cached (the build is
offline), Rust target `aarch64-linux-android`, Android NDK r28, Python 3 and
OpenSSL 3. Set `ANDROID_NDK_HOME` to override `$HOME/Android/ndk/28.2.13676358`.
The build generates a fresh P-256 leaf and CA, valid for two days, with SANs
`IP:127.0.0.1` and `DNS:localhost`. The CA signing key is discarded. `host-check.log` contains the
client and listener evidence for four connections on one ephemeral port:

1. Plain TCP connect and close without sending bytes.
2. Trust only `ca.pem`, verify the IP, receive 200 and the exact 34-byte body.
3. No roots: client must report an issuer verification failure, with no GET.
4. Same trusted CA but hostname `wrong.invalid` over the numeric socket: client
   must report a hostname mismatch, with no GET. No DNS lookup is involved.

## Stage and run (lead only)

The five files in `deploy/` are all that go on the phone. From the main checkout
with `tools/device.env`, set `out` to the absolute host build directory. Use a
**new** stage directory; stop if its creation fails. These commands leave the
active runtime, installed apps and system trust settings alone.

```sh
set -e
stage=netprobe-tls-$(date +%s)-$$
d=/data/local/tmp/ioswine/$stage
tools/dev.sh root "mkdir -m 700 $d && chown 2000:2000 $d" | tr -d '\r' | grep -Fx '[exit 0]'
for f in netprobe-tls run-stage.sh server.pem server.key ca.pem; do
    tools/dev.sh push "$out/deploy/$f" "$stage/$f"
done
tools/dev.sh root "chown 2000:2000 $d/server.key $d/server.pem $d/ca.pem $d/netprobe-tls $d/run-stage.sh && chmod 400 $d/server.key $d/server.pem $d/ca.pem && chmod 500 $d/netprobe-tls $d/run-stage.sh" | tr -d '\r' | grep -Fx '[exit 0]'
tools/dev.sh root "su 2000 sh $d/run-stage.sh --curl-control"
```

The curl control checks the IP, uses `--cacert` with the supplied CA for that
invocation, and compares status and body byte-for-byte. It runs with its own
listener and receipt log, separate from the guest run. For a named endpoint,
add `--named` before `--curl-control` or before the guest command. Both then use
`https://localhost:PORT/fixture.json`; the listener still binds only IPv4
loopback. An older IP-only fixture certificate is not a valid named control.

In the lead's private stage shell (same network namespace and normal UID as the
guest), prefix the existing guest launch command with `sh "$d/run-stage.sh"`.
For example, if `"$@"` is the launch command and its arguments:

```sh
IOSWINE_NET_FIXTURE_PROBE=urlsession sh "$d/run-stage.sh" "$@"
```

The wrapper exports `IOSWINE_NET_FIXTURE_URL` to the command, preserving its
working directory. It prints the URL and receipt path, relays the command's
status and stops **its own** listener on exit. Each invocation uses a different
port and `run.XXXXXX/listener.log`. It can be used inside an existing isolated
network namespace with loopback up; it does not create or change a namespace.

For a manual run, start this foreground command **inside that same stage**:

```sh
"$d/netprobe-tls" "$d" 0 2 120
```

Syntax: `netprobe-tls IDENTITY_DIR [PORT [CONNECTIONS [SECONDS]]]`. `PORT=...`
is printed after successful bind. Defaults: ephemeral port, 8 sequential
connections and a hard 120-second lifetime. Count range 1–32, deadline 1–300 s,
per-operation socket timeout 25 s and HTTP header limit 8 KiB. The listener
exits 0 at the connection limit, or 124 at its deadline. Individual connection
errors are receipts, not process setup failures. Ctrl-C stops a foreground run.

`tcp client bytes` means the TCP socket delivered some data; only `tls
ClientHello` means rustls parsed one. `tls negotiated` means the server
completed the handshake. `https GET received` is a complete matching request;
`status=200 bytes=34` is a flushed response. Neither proves that the guest
consumed the body. Correlate the guest's error code with the **same run's**
connection IDs before drawing conclusions about trust.
