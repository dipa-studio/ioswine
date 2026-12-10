# NetProbe: Security operation 8 through `trustd`

The PC runner starts a fresh 23G90 `trustd` (UID/GID 282) and NetProbe
(501) in separate bubblewrap user, PID, mount and network namespaces. Each
has private writable `/var`; the sysroot, cache and daemon trust assets are
read-only. The supervisor checks both Unix sockets' `SO_PEERCRED` against the
launched PID namespaces. It supplies the peer PID for the Mach audit trailer;
no guest-supplied credential, Mach name or VM address crosses the relay.

The private client LSK routes the local XPC connection to a worker holding the
app's send-once reply right. The daemon LSK sends `w00t` to the checked-in
listener, waits for receive-right copyout, then sends the op 8 dictionary.
Replies can be inline or whole-message OOL, with separate data memory entries
(512 KiB combined limit). Socket waits are outside the IPC mutex. An invalid
frame, dead daemon or expired deadline yields only
`{error: {domain: "NSOSStatusErrorDomain", code: -4}}` on a live reply right.

**Host check** (Linux x86-64, Clang, bubblewrap with user namespaces):

```sh
bash tests/apps/NetProbe/trust-bridge/host-check.sh
```

Both plain and ASan/UBSan runs exercise the real IPC implementation with two
native stand-ins. The `network` case starts the normal DNS-SD service through
`daemons_init()`. The client sends a `localhost` request immediately after
`w00t`, checks the asynchronous `127.0.0.1` result, then checks four trust
replies and their authenticated peer PIDs. It needs only the sandbox's loopback
and a fixture hosts file. The declared daemon and offline client also verify
that their DNS service lookup returns unknown. The host trust replies contain
test data; only the guest run evaluates certificates with Apple code.

**Lead PC run**, from the integrated repository root, with the normal pinned
cache, `build/sysroot-23G90`, and the [staged 23G90 executable and complete
Certificates.bundle](../trust-launch/README.md#first-gate-start-only-the-unchanged-daemon).
`QEMU` defaults to `$HOME/bin/qemu-aarch64-ios`.

```sh
p=tests/apps/NetProbe/trust-bridge
make -j4 -f Makefile -f "$p/bridge.mk" loader tls-sites netprobe-app trust-bridge
bash tools/check_lsk.sh build/trust-bridge/daemon.dylib
bash tools/check_lsk.sh build/trust-bridge/client.dylib
python3 tools/qhost_lock.py /usr/bin/python3 -B "$p/run.py" vendor-local/trust-launch-23G90
```

The runner prints `build/trust-bridge/live-*/`. Each case has `app.log`,
`trustd.log` and `daemon/pc.log`. Passing requires a daemon reply and the
actual `SecTrustEvaluateWithError` result: explicit CA accepts, the same leaf
with a wrong name returns `-67602`, and default anchors return `-25318` or
`-67843`. To also check `-67818`, append `--expired-certs /absolute/path` to
the last command; supply public `leaf.der` (expired, for `localhost`) and its
still-valid `ca.der`. A local `-4` fails every policy case.

**Live URLSession case:** `trust-bridge-network` builds the same `client.dylib`
as `trust-bridge`. It uses the normal named-listener registry, `dnssd_init()`
and generic in-transit `MOVE_RECEIVE` handling. Do not include `dnssd/live.mk`.
Only the network client shares the host network and mounts its hosts and
resolver configuration. The local cases and Apple daemon remain isolated.

```sh
p=tests/apps/NetProbe/trust-bridge
make -j4 -f Makefile -f "$p/bridge.mk" loader tls-sites netprobe-app trust-bridge-network
python3 tools/qhost_lock.py /usr/bin/python3 -B "$p/run.py" vendor-local/trust-launch-23G90 \
    --live-https --case urlsession-public
```

The guest gate requires an Apple trust reply, HTTP 200 on `/todos/1` and the
exact 83-byte body in NetProbe. Passing the native host test does not establish
this result. The runner uses the configured `QEMU` executable for both guests.

## Default-store controls

From the repository root, capture the public TLS peer of Let's Encrypt's X1
test site (Python 3.13+, `cryptography`, OpenSSL 3). The host validates it
against the one fingerprinted root from the supplied IPSW. The resulting
plist contains only the peer DERs and the two inspection dates; **no root or
private key is handed to NetProbe**. Each guest disables issuer fetching; use
a fresh daemon per case so it cannot reuse a cached intermediate.

```sh
p=tests/apps/NetProbe
certs=$(mktemp -d "$PWD/build/public-peer-XXXXXXXX")
anchor=96BCEC06264976F37460779ACF28C5A7CFE8A3C0AAE11A8FFCEE05C0BDDF08C6
root=$(find vendor-local/trust-launch-23G90/System/Library/Security/Certificates.bundle/Anchors -iname "$anchor.cer" -print -quit)
python3 -B "$p/public_chain.py" "$root" "$certs/public-chain.plist"
export QEMU="$PWD/build/070-batches/079-qemu-net-path/build/necp/qemu/qemu-aarch64-ios-cookie"
python3 tools/qhost_lock.py /usr/bin/python3 -B "$p/trust-bridge/run.py" vendor-local/trust-launch-23G90 --public-chain "$certs"
```

Private PC results (`build/trust-bridge/live-doopep_1/`, peer captured
2026-12-06 20:22:17 UTC): **7/7**. Each directory contains both the daemon's
`Apple reply` receipt and the app's `daemon reply delivered` and public API result.

| Peer / trust inputs | `SecTrustEvaluateWithError` |
|---|---|
| Localhost with explicit fixture CA / wrong name / default anchors | Accepted / `-67602` / `-25318` |
| Public leaf + YR1 + cross-signed Root YR, default anchors | Accepted; the app hashed the returned chain's terminal DER and matched ISRG Root X1 |
| Same public chain, wrong name / one second after leaf expiry | `-67602` / `-67818` |
| Same public leaf, no intermediates, default anchors | `-25318` |

The host's OpenSSL controls returned 0, 62, 10 and 20 respectively for the
four public cases. The guest used the unchanged Apple daemon for the decisions.
