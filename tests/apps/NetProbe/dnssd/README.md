# Private DNS-SD command capture (iPhone17,3 23G90)

This test answers **which command did the guest send, and did libdns_services
receive the command rejection?** It registers `com.apple.dnssd.service` in a
private guest process, prints selected fields of the real XPC dictionary, and
rejects every command. It opens no sockets, sends no DNS records and does not
consult a trust store. Its `.mk` file is not included by the default build.

## Evidence and wire boundary

`build/079-https-guest-9WgkXfV2/name-resolver-edge/guest.log:424–455` shows a
numeric-only libc probe (`AI_NUMERICHOST`, AF_UNSPEC), a satisfied NECP path,
`dnssd_getaddrinfo_activate`, a failed `com.apple.dnssd.service` lookup (124),
then XPC error `-65563`. This is distinct from the earlier successful
`getaddrinfo("localhost", ..., AF_INET)` control. In `native-named-r6mYCT1G`
the iOS guest reached no session TCP connection; Android curl completed TLS
against the same named fixture. Neither result measures external DNS.

The following unslid PCs are in the pinned `/usr/lib/libdns_services.dylib`.
These are client-side call sites, **not** a captured response from an Apple
daemon:

| Stage | Pinned client contract |
|---|---|
| Start | `0x2a3890e98–0x2a3890ed0`: sets `id` (uint64), `command` (string `getaddrinfo`) and `params` (dictionary); sends with reply at `0x2a3890f60`. Setters from `0x2a3897e50` populate the hostname, protocol/flags/interface selectors and conditional scheme, policy and attribution fields. |
| Command reply | `0x2a3891030–0x2a3891080`: reads a signed int32-valued `error` from an XPC **int64**. A nonzero value fails the request. A dictionary interpreted as zero advances the query state; that does not produce a resolved address. |
| Result delivery | The connection's separate event handler at `0x2a3892b18` looks up the request by `id` (`0x2a3892bcc–0x2a3892c08`), handles an error, then reads `results` as an array at `0x2a3892c50`. Results in the command reply would not exercise this handler. On interruption, live requests may send their command again (`0x2a3892b70–0x2a3892b9c`). |
| Stop | During invalidation, pending/active states send a separate `command: "stop"` with the same ID (`0x2a3891a74–0x2a3891b04`). The failure callback can already have removed a rejected request, so a stop is **not** required after rejection. |

Each receipt has its own `seq`; `id` is the request identifier, not a global
client identity. The observer logs at most twelve requests and inspects up to
32 fields per dictionary. Unknown keys become `other`, arbitrary names and
schemes are not logged, and data/UUID contents and descriptors are not read.
It records numeric transport selectors, policy booleans and whether the name
is exactly `localhost`. `decision=unsupported` returns signed `-65544` via
svchost's normal reply contract. A malformed envelope reaching the handler
returns `-65540`; malformed Mach/XPC framing can be rejected by svchost
before any receipt. A sequence number is a handler receipt, **not proof the
reply arrived**.

The 080 PC replay measured both sides. The observer received `getaddrinfo`
for `localhost`, request ID 1, and returned unsupported without records.
The client took its dictionary-reply branch and read `-65544` rather than
the `-65563` XPC-connection error in the no-service baseline. `NSURLSession`
returned `-1003`; only the initial raw socket reached the named TLS listener.
See `build/079-https-guest-9WgkXfV2/resolver-reply-ZeAO3MOf/run/`.

Repeated starts (including identical IDs), stops and other names are rejected
independently. There is no accepted query, retained endpoint, timeout task or
late-address callback. Missing/late command replies and outer NetProbe timeouts
must not be reported as no-such-record. A record-producing implementation also
needs a connection-scoped endpoint/ID lifetime, authenticated asynchronous
delivery, stop/disconnect/timeout cleanup, and a verified record/metadata
contract. This experiment does not require changes to common IPC.

## Run

```sh
make -f Makefile -f tests/apps/NetProbe/dnssd/capture.mk netprobe-dnssd-host netprobe-dnssd-capture
bash tools/check_lsk.sh build/netprobe-dnssd-capture/capture.dylib
```

Use the **named-capable NetProbe** and the loader/QEMU which passed the numeric
HTTPS gate. Start the fixture, leave it serving, and take its `guest ready:` URL:

```sh
python3 tests/apps/NetProbe/https_fixture.py --named
```

On the same runner as the named baseline, pass that URL as `url`:

```sh
env -u IOSWINE_IPC_TRACE IOSWINE_NET_FIXTURE_URL="$url" \
    IOSWINE_NET_FIXTURE_PROBE=urlsession IOSWINE_DNSSD_CAPTURE=1 \
    IOSWINE_LSK="$PWD/build/netprobe-dnssd-capture/capture.dylib" \
    QID=079-dnssd-capture tools/qrun 45 "$PWD/build/tests/apps/NetProbe.app/NetProbe"
```

On PC the optional `dns-edge` instruction probe from the named baseline
distinguishes a dictionary reply followed by DNS-SD `-65544` from an XPC
connection error followed by `-65563`. Registration alone, or a timeout after
`decision=unsupported`, does not establish an async round trip. The server
should see the raw TCP control only after `guest ready:`. Generic IPC tracing
is incompatible with this capture (its error paths may log raw bytes); the
observer also leaves any previously registered DNS-SD service alone.

The host test uses the actual XPC framing, svchost registry, dispatcher and
typed error reply; only the Mach namespace and bootstrap publication are
stubbed. It checks opt-in, repeated IDs and stops, a one-way message, wrong
types, duplicate keys, missing params, OOL metadata, log bounds and redaction.
