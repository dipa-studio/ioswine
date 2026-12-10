# NetProbe

A command-line iOS fixture for the HTTP/JSON path used by clients such as
Feather and Yattee. It opens and closes a Darwin TCP socket, then issues a
separate `NSURLSession` GET to the same IPv4 loopback port. The first connection
sends no HTTP request. The second must return HTTP 200 and a JSON object with
exactly one member: `{"fixture":"ioswine-loopback-v1"}`. The guest checks the
parsed object with `NSJSONSerialization`; seeing a request on the server alone
does not pass the test.

## Run on the PC

From the repository root, with the usual PC runtime already staged for `qrun`:

```sh
make netprobe-app
python3 tests/apps/NetProbe/server.py --port 18711
```

Leave the server running. In another terminal in the same tree:

```sh
IOSWINE_NET_FIXTURE_URL=http://127.0.0.1:18711/fixture.json \
  QID=7011 tools/qrun 90 "$PWD/build/tests/apps/NetProbe.app"
grep -a 'NetProbe:' /data/local/tmp/ioswine/q-q7011.log
```

Expected: `rc=0`, `NetProbe: tcp OK`, `NetProbe: http status=200 path=/fixture.json`,
`NetProbe: json OK fixture=ioswine-loopback-v1`, and `NetProbe: PASS tcp=0 urlsession=0`.
The server logs `GET /fixture.json` and status `200`. Stop it with Ctrl-C.
Without `--port` the server chooses an available port and prints the full URL
to supply to the guest. The server must be reachable on **the guest's own**
`127.0.0.1`: the PC user-mode runtime shares the host network namespace; a
physical phone has its own loopback.

## HTTPS

For an independent Android client and an actual iOS guest on the phone,
the [native test listener](android-tls/README.md) provides per-connection
receipts without installing a CA. These distinguish an early TCP close from a
genuine ClientHello; certificate evaluation is a separate step.

### Measure a multi-MiB HTTPS response on zeus (opt-in, lead only)

With the normal zeus trust-test prerequisites (configured `tools/device.env`, staged
23G90 cache, sysroot and trust assets), run this from the integrated repository root:

```sh
JOBS=1 CARGO_BUILD_JOBS=1 HOST_CLANG=/usr/bin/clang CC=/usr/bin/clang JAVA_TOOL_OPTIONS=-Xmx384m \
  bash tools/trust-broker/zeus-trust-test.sh live-large
```

This runs the private live preflight and starts a fresh guest `NSURLSession` with
normal ATS, Apple trust evaluation and no URL cache. Its one GET is for
[`linux-raw-sys-0.12.1.crate`](https://static.crates.io/crates/linux-raw-sys/linux-raw-sys-0.12.1.crate).
The probe requests `Accept-Encoding: identity` and rejects redirects, non-200
responses, other content encodings and any excess body bytes. The published
archive is already compressed; the guest hashes its **3,006,116 archive bytes**
as received and compares them with the Cargo registry SHA-256
`32a66949e030da00e8c7d4434b251670a91556f4144941d37452769c25d58a53`.

Use the `NetProbe: large HTTPS OK` line in the device receipt for `elapsed_s`
and `MiB/s` (1 MiB = 1,048,576 bytes). The monotonic interval starts immediately
before task resume and ends on entry to the completion delegate: it includes
DNS, TCP connect, TLS/trust, server wait and delivery to the guest. App/daemon
startup and the final SHA-256 check are outside the interval. This is the rate
for one complete HTTPS request, not the steady-state link rate. A pass requires
the byte check, trustd replies and connection/TLS metrics; there is no speed
threshold. The resource and completion timeouts are 45 s and 50 s. The `live`
and `all` actions retain their original 83-byte GET, and
`offline`/`all` retain the seven trust-policy controls.

### Host and loopback controls

The 076 native result was HTTP 200 **and the full JSON body** over loopback in
both CFStream and NSURLSession.
For HTTPS, use Python 3 and OpenSSL 3 on the PC. Each listener generates a fresh
test CA and a server certificate for IP `127.0.0.1`. No certificates are
installed. The host controls use the same listener and certificate as the guest:
one client trusts only that CA and checks the exact 200 body; another has no
roots and must report a missing issuer. `--self-test` exits after these checks.

```sh
make netprobe-app
python3 tests/apps/NetProbe/https_fixture.py --self-test
python3 tests/apps/NetProbe/https_fixture.py --port 18779 | tee build/netprobe-https-server.log
```

After `guest ready:` appears, use a second terminal for one guest run. The
guest delegate has no authentication challenge handler: NSURLSession performs
its ordinary certificate and endpoint checks. The private CA stays on the host.

```sh
IOSWINE_NET_FIXTURE_PROBE=urlsession IOSWINE_NET_FIXTURE_URL=https://127.0.0.1:18779/fixture.json \
  QID=079-https tools/qrun 90 "$PWD/build/tests/apps/NetProbe.app"
grep -a 'NetProbe:' /data/local/tmp/ioswine/q-q079-https.log
sed -n '/^guest ready:/,$p' build/netprobe-https-server.log
```

Only the listener lines **after `guest ready:`** belong to this run. The initial
`tcp accepted` / `tcp closed without data` is the direct socket control. Look
for the following on the separate session connection:

| Guest and listener evidence | Interpretation |
| --- | --- |
| `tcp=0 urlsession=20` (`NSURLErrorDomain/-1003` or `-1006`); no second accept | The session reports a host lookup error before reaching TLS, even for this literal IP. |
| `tls ClientHello` then an error, disconnect or timeout | TLS started. A generic secure-connection failure (`urlsession=21`) alone does not establish why. |
| `tcp=0 urlsession=22` with `NSURLErrorDomain/-1202` or `-1203`, a ClientHello, and **no** `https GET received` | Guest refused the private CA as expected. `TLSV1_ALERT_UNKNOWN_CA`, if received, corroborates this. `-1201`/`-1204` identify certificate dates instead. |
| `tls negotiated`, `GET /fixture.json status=200`, guest `json OK` and `urlsession=23` | Guest consumed the HTTPS body despite the untrusted CA: an unexpected acceptance. Status 200 without the guest body check is insufficient. |

A timeout, missing completion, or only a TCP accept does not verify guest trust.
This numeric-IP control requires no external DNS, SNI or Internet service; it
does not test a trusted, named guest endpoint. Stop the listener with Ctrl-C.

### Named endpoint and trust service diagnostic (23G90)

`--named` uses `https://localhost` with a DNS SAN for `localhost`, retains the
IPv4 loopback listener and handles no redirects. The server logs the SNI
(`localhost`, `none`, or `other`). A third host control changes just the TLS
reference name to `wrong.invalid`, still connecting to `127.0.0.1`; with the
correct root it must fail **hostname** verification (62). The untrusted control
must fail **issuer** verification (20/21). A TLS session with no GET is not a
body result. On the guest, TLS start/end metrics are timestamps from CFNetwork,
not a substitute for the server receipts.

To test the guest trust evaluator independently of DNS, TCP and CFNetwork,
generate a fresh certificate pair and save **only public certificates** in a
new directory. This diagnostic needs no listener or network.

```sh
make netprobe-app
certs=$(mktemp -d "$PWD/build/netprobe-cert-test-XXXXXXXX")/public
python3 tests/apps/NetProbe/https_fixture.py --self-test --named --export-certs "$certs"
for arm in trust-ca trust-wrong-name trust-default; do
  IOSWINE_IPC_TRACE=1 IOSWINE_NET_FIXTURE_CERTS="$certs" IOSWINE_NET_FIXTURE_PROBE="$arm" \
    QID="079-$arm" tools/qrun 45 "$PWD/build/tests/apps/NetProbe.app"
  grep -aE 'NetProbe:|\[launchd\].*com.apple.trustd' "/data/local/tmp/ioswine/q-q079-$arm.log"
done
```

| Arm | `SecPolicyCreateSSL(true, hostname)` | Anchors for this one `SecTrust` | Expected from a working evaluator |
| --- | --- | --- | --- |
| `trust-ca` | `localhost` | Only this test CA | `accepted=1`, rc 0. |
| `trust-wrong-name` | `wrong.invalid` | Same CA | `accepted=0` with a hostname mismatch. |
| `trust-default` | `localhost` | Unmodified default store | `accepted=0` with an untrusted-chain error. |

All three set `SecTrustSetNetworkFetchAllowed(false)` and print the return
status of each trust setup call. Rc 24 means setup failed; rc 25 means
evaluation returned false; inspect its domain and code. An identical service
or internal error across arms does **not** verify either rejection, even if the
wrong-name arm also returned false. Rc 23 means an unexpected acceptance.
The diagnostic never supplies an anchor or credential to NSURLSession.

**End-to-end boundary.** A positive localhost URL session requires a working
default evaluator with a separate trust profile: a disposable guest-only store
containing this listener's `ca.der`. A fresh app home, copying a DER into it,
or successful `trust-ca` is not such a profile. The staged runtime has no
verified profile provider. Once a private provider exists, run two named
listeners, export only the first one's CA to that profile, and use fresh guest
processes for the two arms. Example listener commands (separate terminals):

```sh
python3 tests/apps/NetProbe/https_fixture.py --named --port 18779 --export-certs build/netprobe-trusted-public
python3 tests/apps/NetProbe/https_fixture.py --named --port 18780
```

In that same isolated profile, use `IOSWINE_NET_FIXTURE_PROBE=urlsession-trusted`
with `IOSWINE_NET_FIXTURE_URL=https://localhost:18779/fixture.json` (require
SNI `localhost`, successful TLS, GET, 200, guest `json OK` and `urlsession=0`).
Use ordinary `urlsession` with `https://localhost:18780/fixture.json` (require
issuer rejection, no GET). `urlsession-trusted` changes **only the expected
result**. Before a profile exists, both listeners have untrusted certificates
in the normal guest context. The separate `localhost` resolver arm documented
below can use the numeric URL and the same port for a `getaddrinfo`/TCP control.

**Pinned evidence (static vs. runtime).** The 23G90 cache contains the BoringSSL
certificate callback at `0x1aae1e3ec`, CFNetwork's server-trust invoke at
`0x1989f736c` and its import of `SecTrustEvaluateFastAsync` from Security.
In Security, `SecTrustEvaluateWithError` is `0x188ee71dc`. In its synchronous
evaluation block, absent a local `gTrustd` function table, the code builds a
request containing certificates, optional anchors, `anchorsOnly` and policies
(`0x188ee6f74`), then passes operation **8** to `securityd_send_sync_and_do`
at `0x188ee7744`. The trust connection initializer selects `com.apple.trustd`
at `0x188edbe0c`; it creates an XPC Mach-service connection via `0x188ed0ca4`.
Recheck with `ipsw dyld macho -n "$DSC" Security` and
`ipsw dyld disass -q -a 0x188ee7634 -c 78 "$DSC"` (unslid addresses).

The staged `build/sysroot-23G90` lacks a `trustd` executable, a trustd launch
plist and the `certsTable`/`certsIndex` assets. No trust handler is registered
in `libsystem_kernel/src`; `launchd.c` returns 124 for unknown services. The
079 frozen-PC `trace-http` **and** `trace-https` runs both logged routine
`0x324`, `com.apple.trustd`, error 124, and a pre-connect path failure (`-1003`,
no second accept). These runs did not evaluate a server certificate. A bootstrap
lookup at session startup, even on HTTP, is not proof of TLS rejection.

## Split a pre-HTTP failure

Keep the fixture server running and use one guest process per arm. The default
`urlsession` arm still runs the direct TCP control and checks the JSON. As the
last two arms can both issue a GET, keep their server logs separate by run.

```sh
export IOSWINE_NET_FIXTURE_URL=http://127.0.0.1:18711/fixture.json
for arm in numeric localhost interfaces cfstream urlsession; do
  IOSWINE_NET_FIXTURE_PROBE=$arm QID=7017-$arm \
    tools/qrun 90 "$PWD/build/tests/apps/NetProbe.app"
  grep -a 'NetProbe:' "/data/local/tmp/ioswine/q-q7017-$arm.log"
done
```

For the native comparison, push the rebuilt `NetProbe` into the **fixture's**
staged `NetProbe.app` via `tools/dev.sh`. Run the same known-working native
fixture launcher five times, passing `IOSWINE_NET_FIXTURE_PROBE` to each guest
as above. Use its actual phone-loopback port in `IOSWINE_NET_FIXTURE_URL` for
each run. Keep the same guest library, cache, sysroot and server response.

| Arm | What establishes success | Expected server traffic |
| --- | --- | --- |
| `numeric` | Guest `getaddrinfo("127.0.0.1", port)` with `AI_NUMERICHOST` returns the fixture address **and** `connect` using it succeeds. | One connection, no request. |
| `localhost` | Same check for `getaddrinfo("localhost", port)` without `AI_NUMERICHOST`. Both use `AF_INET`, `SOCK_STREAM` and `AI_NUMERICSERV`. Other addresses or ports are never used. | One connection, no request. |
| `interfaces` | Guest `getifaddrs` lists `127.0.0.1` with both `IFF_UP` and `IFF_LOOPBACK`. Logs counts, or the actual `errno`. | None. |
| `cfstream` | `CFStreamCreatePairWithSocketToHost` to the numeric endpoint; a direct HTTP/1.0 GET must return `200` and the complete fixture JSON parsed by Foundation. | One GET, `User-Agent: NetProbe-CFStream`. |
| `urlsession` | TCP **and** the original NSURLSession HTTP/JSON check succeed. The metrics delegate reports proxy use and the presence of DNS, connect and response timestamps if CFNetwork supplies transactions. | One connection without a request, then the session GET on success. |

A numeric resolver failure needs no DNS lookup to reproduce. An `eai` error
only for `localhost` isolates local **name** resolution; success does not
establish external DNS. If both resolver controls connect and the CF stream gets a `200`, but the
session fails, inspect its underlying NSError domain/code, CFStream error,
path and resolution report. Fields are printed only if present. An empty proxy
dictionary is the configured input; only a reported transaction describes the
proxy used. Missing metrics do not identify the cause.

The prior native baseline (`net-native/result.log`, `socket-native/urlsession.log`
under `build/070-batches/`) had one no-request connection and a completed task
with `NSURLErrorDomain/-1003` on either socket-option implementation. It did
not hit the fixture's wait deadline. `net-diag/guest.log` shows a missing
`com.apple.networkd.plist`, but no resolver configuration or NW path result.
That build returned `ENOTSUP` for NECP and `ENOENT` for the interface list.
The 23G90 `getifaddrs` calls `sysctl({4,17,0,0,3,0})` (`NET_RT_IFLIST`).
`libsystem_kernel/src/iflist.c` supplies this list from Linux link and address
dumps. The `interfaces` arm checks enumeration; the independent `cfstream`
and `urlsession` arms check whether their requests reach the listener.

## Interpreting failures

| Code | Meaning |
| ---: | --- |
| 2 | Invalid endpoint, arm or missing offline certificate directory. URL sessions accept `http`/`https` on `127.0.0.1:PORT/fixture.json`, or HTTPS on `localhost` with that port/path shape; no leading zeros. |
| 10 | Darwin `socket` or `connect` failed; the log includes `errno`. In the default arm the session probe still runs. |
| 11 | Could not set up the session, create its data task, or start the selected control. |
| 12 | No task completion within 20 s of waiting. The outer `qrun` timeout also covers guest startup and synchronous calls. |
| 13 | The session returned an `NSError`; see its domain and code. |
| 14 | No HTTP response, or status other than 200. |
| 15 | Missing or invalid JSON, or wrong object contents. |
| 16 | Missing resolver export, `getaddrinfo` error, or no matching IPv4 fixture address. A matching address followed by a failed TCP connection returns 10. |
| 17 | Missing interface export, `getifaddrs` error, or no up IPv4 loopback record for the fixture. |
| 18 | Missing CF stream export, stream creation/I/O failure, or no complete HTTP 200 response within the 4 KiB fixture limit. A wrong JSON body returns 15. |
| 19 | Selected control did not complete in 20 s. The outer runner timeout also covers startup. |
| 20–23 | HTTPS only: host lookup error, TLS error, server certificate refusal, or unexpected verified body, respectively (see the HTTPS evidence table). |

In the default arm the final line reports both results. If both fail, the process returns the
session code. If the process stops before a final line, the last flushed stage
identifies how far it got. `qrun` prints the process status as `rc=...`.

The session is ephemeral, supplies an empty proxy dictionary, and refuses
redirects. The bundle's cleartext exception is limited to `127.0.0.1`. External
DNS, trusted HTTPS in the guest, media streaming and either app's end-to-end
behavior need separate tests.

For the **released apps' own** Source and Location actions, see
[Feather / Yattee loopback fixtures](real-apps.md).
