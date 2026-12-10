# DNS-SD address service (23G90)

`daemons_init()` checks in `com.apple.dnssd.service` and starts its receive
pump in the normal LSK. `IOSWINE_NO_DNSSD=1` disables it; the capture, result
and declared trustd fixtures also skip it. The `live.mk` fixture exercises
early sends through ordinary IPC with `IOSWINE_DNSSD_LIVE=1`. No guest
resolver library is called from the shim. Four resolver workers service up to
32 outstanding queries across 16 peers; a single pump owns the Mach rights.
The send callback enqueues on a real right without running caller-side UIKit
startup hooks on a raw Linux thread.

## Build and run

```sh
make lsk netprobe-app
bash tools/check_lsk.sh build/libsystem_kernel.dylib
# Optional handoff regression and external host lookup:
make -f Makefile -f tests/apps/NetProbe/dnssd/live.mk netprobe-dnssd-live-host netprobe-dnssd-live-host-sanitized
build/netprobe-dnssd-live/host --external
```

To exercise the actual guest URLSession, start the integrated fixture:

```sh
root=$HOME/ioswine
python3 -Bu "$root/tests/apps/NetProbe/https_fixture.py" --named --port 18780
```

After `guest ready:`, use the same runner, loader, sysroot and certificate
policy as the passing named fixture. From another terminal:

```sh
root=$HOME/ioswine
wt="$root/build/070-batches/079-qemu-net-path"
env -u IOSWINE_NO_DNSSD -u IOSWINE_DNSSD_CAPTURE -u IOSWINE_DNSSD_RESULT \
    -u IOSWINE_TRUST_LAUNCH -u IOSWINE_IPC_TRACE -u IOSWINE_NO_DAEMONS \
    QEMU="$wt/build/necp/qemu/qemu-aarch64-ios-cookie" QID="dnssd-stock-$$" \
    IOSWINE_SYSROOT="$root/build/sysroot-23G90" IOSWINE_TLS=/data/local/tmp/ioswine/tls_sites.bin \
    IOSWINE_LSK="$root/build/libsystem_kernel.dylib" IOSWINE_NET_FIXTURE_PROBE=urlsession \
    IOSWINE_NET_FIXTURE_URL=https://localhost:18780/fixture.json \
    "$root/tools/qrun" 45 "$root/build/tests/apps/NetProbe.app/NetProbe"
```

Use ordinary **NetProbe**, not DNSResultProbe (which would try to register a
second listener). Its expected private-CA outcome is `tcp=0 urlsession=22`,
`NSURLErrorDomain/-1202`, and a **second** server connection with
`tls ClientHello sni=localhost` and no GET. NetProbe's first connection is its
raw numeric control. The previous `080-dnssd-tls-pass-8KbaNI1s` receipts are
for the fixed-address probe, not evidence of a guest run of this service.

## Stock guest and host controls

`build/081-stock-dns-DZjdxuTC/guest.log` records `tcp OK`, then `-1001` with
`dns-start=0 connect-start=0 tls-start=0`. After `guest ready`, `fixture.log`
shows just the raw control connection closing without data. All three
ClientHellos in that file precede the guest. The log does not trace the start
command. The old IPC code could reject a send to the peer while its receive
right was in the queued `w00t`; the [handoff regression](result.md#why-a-peer-can-receive-stop-but-miss-the-start)
tests both delivery orderings and abandonment. Subsequent public NetProbe
controls (`build/trust-bridge/live-n70a2bxn/urlsession-public/` on PC and
`build/081-zeus-trust-enforcing-riXISJEc/trust.log` on zeus) resolved
`jsonplaceholder.typicode.com` and verified all 83 bytes of an HTTPS 200.
Those receipts establish a working named path, not the ordering of that old
`localhost` request or multi-host behavior in the released apps.

The host `dnssd_test` queues 12 distinct dual-stack names on two peers with
overlapping query IDs, through both loopback DNS and an AF_UNIX `dnsproxyd`
fixture. It checks record owners, addresses and batch flags, a delayed family
in both directions, CNAME chains/loops, NXDOMAIN, SERVFAIL, expiry and stop.
Proxy controls include fragmented fields, duplicate rows, a scoped AAAA,
canonical names and truncated or malformed tails after a valid record.
`necp_test` checks bound IPv4 and IPv6 clients, flow UUIDs and the 72-byte
route statistics result. `cfstream_net_test` makes scoped and unscoped TCP
connections in both families and checks HTTP bytes and socket readiness.

## Wire evidence

Pinned image: `/usr/lib/libdns_services.dylib` in iPhone17,3 23G90; addresses
below are unslid. `ipsw dyld macho -n <cache> /usr/lib/libdns_services.dylib`
identifies `dnssd_getaddrinfo_set_protocols` at `0x2a3897ed0`. Instructions
`0x2a3897edc–0x2a3897eec` write the unsigned selector under `protocols`;
the DNSServiceGetAddrInfo mask is IPv4=1, IPv6=2, default=0. The engine also
accepts explicit 3. The captured URLSession default flags were `0xc000d000`.

* `w00t` transfers a receive right and a send right. The listener validates
  the received connection against its service. Each peer has its own send
  endpoint; request IDs belong to the peer generation. IPC queues sends to a
  receive right in transit on the port itself and discards them if the
  enclosing handshake is destroyed. `live_transport_test.c` sends identical IDs on two
  different peers before the listener runs and checks the two reply ports,
  unsolicited messages and eventual port-slot reclamation. After listener
  destruction and worker exit, `dnssd_init()` can claim a new generation.
* A start is queued **after** the command's send-once `{error: int64(0)}`
  succeeds. Address events use `id: uint64` and `results: array`; each entry
  has `rname: string`, `rdata: data`, and unsigned `rtype`, `flags` (Add=2,
  plus MoreComing=1 on all but the last record in the batch),
  `interface_index`, `rprotocol`. The client matches ID at `0x2a3892bf0–2c08`
  and fetches the array at `0x2a3892c50`, separately from the start reply.
* The result decoder requires a string and data object at `0x2a3891c50–1c8c`,
  admits address types 1 and 28 at `0x2a3891e60–1e70`, and requires 4 bytes
  for A or 16 for AAAA at `0x2a3892078–2098`. It constructs AF_INET (2) and
  AF_INET6 (30) at `0x2a389219c–21d4`. A link-local IPv6 address gets the
  result's interface index as its scope at `0x2a38921f0–21f4`.
* An NXDOMAIN or NOERROR/no-address response produces a result **for each
  requested missing family** with signed `error=-65554`, a typed empty `rdata`
  and ordinary `rtype`/`rname`. `0x2a3891df8–1e08` admits signed
  `0xfffeffee` (-65554); `0x2a389203c–2050` selects result type 3 and skips
  the positive-length check; `0x2a38921a4` and `0x2a38921c4` skip address
  copying for that type. No zero IPv4/IPv6 address is advertised. This is
  decoder evidence plus a host wire test, not an Apple daemon capture.
* SERVFAIL/malformed replies are transient (`-65562`), timeout is `-65568`
  and policy denial is `-65570`. If neither family yields an address these
  are top-level asynchronous errors. A failed family does not invalidate an
  address already delivered for the other family.
  A peer stop/disconnect suppresses late events. Lookup time is bounded to
  five seconds including queue time; an un-stopped one-shot answer is retired
  with a timeout after one minute. There is no mDNS browsing, long-lived
  subscription, service-binding record, or synthesized DNSSEC signature.

## Host resolver policy

Linux checks `/etc/hosts` (including aliases). Localhost answers must match
an actual address on an up loopback interface in the existing `NET_RT_IFLIST`
implementation. Other local addresses use a matching actual interface when
present. Ordinary unicast answers have index zero: the interface to a local
caching nameserver is not the interface on which the remote endpoint lives.
For other names the Mach service schedules the A and AAAA parts of a
dual-stack Linux query independently in the existing worker pool. A ready
family can be delivered while the other is still waiting for UDP or TCP;
MoreComing does not promise a result from a silent server. Android keeps a
single AF_UNSPEC platform request so netd retains its address ordering and
DNS64 behavior. NECP checks the loopback route for an unresolved `localhost`
or `.localhost` endpoint even when the network has no default route.
The DNS client uses only nameservers from `/etc/resolv.conf` (IPv4/IPv6),
connected UDP sockets with random transaction IDs and TCP retry on TC. It
checks question, class, lengths, names and compression bounds, follows the
answer section's CNAME chain and re-queries a CNAME-only response. It does
not import unrelated additional records, use a public fallback, implement
NSS/search-domain expansion, or forward `.local` to unicast DNS.

Android uses `/system/etc/hosts`, then the local resolver socket. AOSP
[`DnsProxyListener.cpp`](https://android.googlesource.com/platform/packages/modules/DnsResolver/+/refs/heads/android15-release/DnsProxyListener.cpp)
in the Android 14, 15 and 16 release branches takes
`getaddrinfo NAME ^ 0 FAMILY 1 6 0\0`. NetID 0 selects the UID's network;
the shim does not opt out of Private DNS, VPN or per-UID resolver policy.
[`SocketClient.cpp`](https://android.googlesource.com/platform/system/core/+/refs/heads/android15-release/libsysutils/src/SocketClient.cpp)
and [`ResponseCode.h`](https://android.googlesource.com/platform/packages/modules/Connectivity/+/refs/heads/android15-release/staticlibs/netd/libnetdutils/include/netdutils/ResponseCode.h)
specify `222\0` + BE32 list markers, scalar fields, counted sockaddr and
canonical name, or `401\0` + BE32 length and native-endian EAI value. An
inaccessible socket or resolver failure does not fall back to cleartext UDP.
The upstream transport is unknown on this API; `rprotocol=0` reports that.
Direct DNS uses 1 for UDP and 2 for TCP; hosts answers have no DNS transport.

**Private `zeus` resolver check:** The normal `dnssd_resolve` external test was cross-built for Android arm64/API 29 and run against the actual system files and socket (`build/081-dnsproxyd-cpqv8usl/`). With SELinux Enforcing, UID/GID 2000 in the KernelSU domain and supplementary group `3003` (`inet`), `example.com` returned two A and two AAAA records. The same probe without `inet` returned `DNS_DENIED` (`-65570`), with no records: the Unix socket on this phone is `root:inet 0660`. This exercises the resolver engine directly, without Mach, `NSURLSession` or trustd.

AOSP [`shell.te`](https://android.googlesource.com/platform/system/sepolicy/+/refs/heads/android15-release/private/shell.te)
assigns `net_domain(shell)`; [`net.te`](https://android.googlesource.com/platform/system/sepolicy/+/refs/heads/android15-release/private/net.te)
allows `unix_socket_connect(netdomain, dnsproxyd, netd)`. UID zero alone
doesn't grant an SELinux permission. The zeus ROM's launch domain and socket
access require a native run; neither the AF_UNIX fixture nor a Linux DNS
success proves that access. `net.dns1`/`net.dns2` are not used.

The historical `074-zeus-net-sw/net-localhost-guest.log` establishes that
guest libc returned `127.0.0.1`. 23G90 `libsystem_info` has a file backend:
`_fsi_get_host` at `0x19b2fd1b4` opens the `/etc/hosts` string
(`0x19b319750`) with `"r"` at `0x19b2fd218–d228`. That earlier log did not
trace which backend or cache answered. It is separate from Network.framework's
DNS-SD connection and from this shim's raw Linux file access.
