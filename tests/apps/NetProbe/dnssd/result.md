# Localhost address-result probe (23G90)

This **private, one-process** fixture tests whether the real DNS-SD client
accepts an address event and Network.framework uses the resulting endpoint.
It does not install a DNS service. The previous `dnssd/capture.mk` test
proved delivery of a command **error** (`-65544`), not of an address.

## Two runs on the same named fixture

Build with the existing `Makefile` and this explicitly selected second file:

```sh
src=tests/apps/NetProbe/dnssd
out=build/netprobe-dnssd-result
make -f Makefile -f "$src/result.mk" netprobe-dnssd-result netprobe-dnssd-result-host
make -f Makefile -f "$src/result.mk" netprobe-dnssd-result-host-sanitized
bash tools/check_lsk.sh "$out/result.dylib"
make -f Makefile -f "$src/result.mk" QEMU_SRC="$HOME/src/qemu-11.1.3" "$out/result-trace.so"
```

`QEMU_SRC` selects the headers from the build of the corrected runner. It can
be omitted when `/usr/include/qemu-plugin.h` matches that build (API 7).
The host tests exercise the one-shot query state and an inline request sent
before the listener dequeues its handshake. They do not execute libxpc or URLSession.

In the probe build tree, start the **named** fixture from the integrated tree:

```sh
root=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")
python3 -Bu "$root/tests/apps/NetProbe/https_fixture.py" --named --port 18780 \
    | tee build/netprobe-dnssd-result/tls.log
```

Leave it serving after `guest ready: https://localhost:18780/fixture.json`.
Do not install its CA. In another terminal in the probe build tree, use the
corrected `SO_COOKIE` runner and the staged PC loader and cache:

```sh
root=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")
out="$PWD/build/netprobe-dnssd-result"
runner="$root/build/070-batches/079-qemu-net-path/build/necp/qemu/qemu-aarch64-ios-cookie"
pc=/data/local/tmp/ioswine
run=$(mktemp -d "$out/guests-XXXXXXXX") || exit 1
for mode in address short; do
    first=$(wc -l < "$out/tls.log")
    home="$run/$mode"
    mkdir -p "$home/tmp" "$home/Documents" "$home/Library/Preferences" "$home/Library/SharedResources"
    (cd "$pc" && env -u IOSWINE_DNSSD_CAPTURE -u IOSWINE_IPC_TRACE -u QEMU_PLUGIN \
        QEMU="$runner" QEMU_CPU=max HOME="$home" CFFIXED_USER_HOME="$home" TMPDIR="$home/tmp/" \
        IPHONE_SHARED_RESOURCES_DIRECTORY="$home/Library/SharedResources" IOSWINE_IOKIT=1 \
        IOSWINE_SYSROOT="$root/build/sysroot-23G90" IOSWINE_TLS="$pc/tls_sites.bin" \
        IOSWINE_DSC="$pc/dsc/dyld_shared_cache_arm64e" \
        IOSWINE_LSK="$out/result.dylib" IOSWINE_DNSSD_RESULT="$mode" \
        IOSWINE_NET_FIXTURE_URL=https://localhost:18780/fixture.json \
        python3 "$root/tools/qhost_lock.py" /usr/bin/timeout -k 5 45 \
        "$runner" -plugin "$out/result-trace.so" ./ioswine-loader "$out/DNSResultProbe") >"$home/guest.log" 2>&1
    echo "$mode rc=$? log=$home/guest.log"
    grep -aE '\[(dnssd-result|dns-result-edge)\]' "$home/guest.log"
    tail -n "+$((first + 1))" "$out/tls.log"
done
```

| Evidence from the guest / server | `address` | `short` |
|---|---|---|
| `[dnssd-result] fixture ...`, `peer accepted`, `command reply error=0`; `[dns-result-edge] command-accepted` | Required | Required |
| Server's `separate event`, then client's `event-id-matched` and `A-size-check` | `A-bytes=4` | `A-bytes=3` |
| `A-size-accepted`, `result-linked`, `network-address-input`, `network-insert-endpoint-call` | Required once for this A record | None |
| TLS listener **after** `guest ready:` | Guest TCP + `ClientHello sni=localhost`; untrusted fixture, no GET | No guest TCP or ClientHello |

Unlike the normal NetProbe, this executable has no preliminary raw TCP probe.
Only the server's observation proves a connection; the `network-insert-endpoint-call`
PC is the insertion call, not proof the endpoint was used. Once the ordinary
TLS arm reaches the untrusted fixture, the target completion is `-1202`; the
short arm targets `-1003` with no endpoint. The executable requires both the
expected NSError and submission of its own event. For example, `-1003` from
a failed bootstrap lookup cannot pass the short arm. Check `rc=` and the
client and listener receipts above. A different NSError or timeout
must be reported alongside the last receipt, not substituted for a successful
result or for proof of certificate validation. Host tests cannot establish any
of these runtime receipts.

### Locating a post-insertion POSIX error (23G90)

On the PC in `build/080-qemu-batch5-ZFT3ZRWT/`, `short` returned `-1003`
after the size check. `address` reached the insertion call and completed with
`NSPOSIXErrorDomain/45`; neither guest connected to the fixture. The run has
no socket return or NECP trace identifying the source of 45.

For one `address` replay, keep that same guest and dylib. Set
`IOSWINE_NECP_TRACE=1` in the launch environment and pass
`-plugin "$out/result-trace.so,transport=on"` to the runner. Read `[dns-transport]`
and `[necp]` in the guest log, in addition to the usual DNS and server receipts.

* `0x181c094c4` calls `nw_resolver_insert_endpoint_locked`; `0x181c0b640`
  reports the return value. A DNS interface index can be attached to an
  endpoint by `nw_resolver_set_interface_on_endpoint` at `0x181dd2918`.
* In `nw_socket_connect`, `0x181e02b74` and `0x181e02b90` record `sae_srcif`
  and `sae_srcaddrlen`. `0x181e02d6c` supplies the `connectx` flags (zero
  association, no iovecs or output pointers); `0x181e02d70` records its return.
  On failure, `0x181e02d88` records the errno Network just read. A nonzero
  `srcif` with no source, zero flags and errno 45 identifies the `ep.srcif`
  rejection in `bsd_io.c`; errno 36 instead means normal nonblocking progress.
* If `connectx` was never called, look for `necp-add-errno` (`0x181ac7c18`)
  or `necp-add-flow-errno` (`0x181c17b50`). `[necp]` distinguishes a rejected
  ADD parameter by its TLV type and length. The flow call (`0x181c17b3c`)
  reports its size, flags and statistics count. Action 11 returning `-95`
  alone also occurred in the successful numeric TLS control.
* Socket creation (`0x181dedd90`) and the two outgoing `SO_NECP_CLIENTUUID`
  setters (`0x181deffb4`, `0x181dee9e0`) report errno only on their error
  paths. `nw_socket_internal_error` records the error it forwards. At
  `nw_error_create_posix_error` (`0x181faacc4`), error 45 records the entry
  link register so a framework-generated error can also be localized.

## What is being tested

* The private build compiles its own IPC and launchd objects. In this dylib only,
  a force-included header selects `com.apple.dnssd.service` for the previously
  tested **single guest-owned named listener slot**, and only in the two
  opt-in modes. The normal slot name is used otherwise. Registration of a
  private marker lets the guest decline to start the listener on an ordinary
  OS/runtime. The address event travels over a real libxpc peer connection.
* Before publishing the listener, ordinary guest `getaddrinfo("localhost",
  AF_INET)` must return 127.0.0.1 and guest `getifaddrs` must find the exact
  address on an up loopback interface with a nonzero real index. A missing
  local lookup or interface fails setup. No external name is looked up.
  The captured query required `hostname=localhost`, protocols/interface 0,
  `flags=0xc000d000`, a privacy-level integer, `use_failover=true` and a
  scheme. The probe requires exactly these seven fields with their types;
  only `_443._https` and `_<fixture-port>._https` are admitted. The formatter
  at `Network 0x181bf0e20–0x181bf0e40` uses `_%u._%s`. New fields, delegate
  IDs, required encrypted DNS, another name or an interface binding fail.
  This fixed profile produces one local test record; it does not implement
  general resolver policy or supply a service-binding record.
* A second peer is refused. Commands, stop and expiration are serialized on
  the peer's queue. A successful start sends a command reply containing only
  signed `error=0`. A send barrier schedules a **separate unsolicited message**
  on that same peer with `id` and a `results` array. The one-shot state machine
  prevents a second start, duplicate address, or late event after a stop or
  disconnect. A still-live query expires after three seconds with a separate
  timeout event. State is never recycled in a process; run each arm afresh.
  A future common service would need retained per-connection rights and IDs,
  enqueue-after-reply, stop/disconnect handling and deadline cleanup; a global
  last-seen service endpoint would not suffice.
* `libdns_services 0x2a3891c50–0x2a3891d18` reads each result's `rname`
  (string), `rdata` (data), `flags`, `interface_index`, `rtype` and `rprotocol`
  (unsigned). `0x2a3892064` uses the Add flag, and `0x2a3892080–0x2a3892088`
  requires exactly four bytes for type A. `0x2a389219c–0x2a38921b4` makes
  the Darwin IPv4 sockaddr, `0x2a3892ab4` appends the result. `rprotocol=0`
  claims no upstream DNS transport. No validation tag, TTL, DNSSEC success,
  cache-hit flag, internet route or TLS trust result is synthesized. Normal
  Network.framework routing and ordinary URLSession trust evaluation follow
  the address insertion independently.

## Why a peer can receive `stop` but miss the start

In `build/080-dnssd-result-run-Y7oVq5mw/`, both guests accepted a peer and
timed out (`-1001`); only `address` logged `stop id=1`. The TLS server saw no
guest TCP. The old probe silently returned for a dictionary without a reply
and for non-dictionaries. A rejected params profile **with** a reply would
have logged `command reply error=-65544`. Nothing in that run records the
start callback, its reply right, or the Mach send status.

On 23G90, start (`0x2a3890f60`) and stop (`0x2a3891b04`) call the **same**
`xpc_connection_send_message_with_reply` stub, with the same connection and
queue but different reply blocks. For an ordinary request with a reply port,
`_xpc_connection_pack_message` sets COPY_SEND / MAKE_SEND_ONCE (`0x1513`,
before other header bits). `_xpc_connection_mach_event` recognizes `w00t`
separately (`0x197f8e7f4`); the request path unpacks a message and only calls
the handler for a non-null result (`0x197f8ea2c–0x197f8ea40`). Inside the
handler, `xpc_dictionary_create_reply` checks the received-dictionary subtype
and `_xpc_message_request_expects_reply` (`0x197f92e50–0x197f92e68`). Calling
it consumes the request's reply context on success; the probe calls it once.

There is a separate, deterministic transport failure in the original shim:
`ipc_send_locked` removes the receive right when it puts the connection into
the first MOVE_RECEIVE descriptor of `w00t`. `ipc_rcv_locked` restores it on
copyout. Between those operations a send to the valid send name takes the
dead-destination branch (`MACH_SEND_INVALID_DEST`) before it can enqueue the
request. After copyout the same request and its send-once reply work. This
fits the guest logs; those logs do not establish the ordering. On a queued
message kevent already checks `ipc_port_peek_size` when adding or enabling
the peer knote. No change to kevent or the launchd lookup fixes an earlier
rejected send.

The original private fix held **one inline request** with a send-once reply, only
when the exact connection's receive-right token is in a `w00t` queued on the
active fixture listener. It delivers the original bytes and reply right on
successful handshake copyout; a discarded handshake cancels the request.
The fixture now links the ordinary IPC object: a port whose receive right is
in transit accepts messages into its FIFO. The host regression checks both
orderings and abandonment. In logs from the original private build,
`inline request staged before w00t copyout` confirms this timing; `message
type=dictionary ... command=getaddrinfo has_reply=0` instead establishes
arrival without a usable reply context. Params failures print a fixed field
label. Use the **explicit** `-plugin` above to distinguish client start/stop
send call sites. A send call-site hit alone does not establish delivery.
