# Can the guest launch `com.apple.trustd`?

**No.** The stock bootstrap port handles a message inside the calling process.
It neither reads the LaunchDaemon plist nor starts `/usr/libexec/trustd`. Even
if the loader starts that executable separately, its own bootstrap namespace
does not declare `com.apple.trustd`. The observer can override the reserved
test declaration without changing other named services.

| Request to stock `launchd.c` | Host result through `ipc_msg` |
| --- | --- |
| `0x388` `DOMAIN_INFO` | Empty dictionary, no descriptors. This supplies neither a service list nor a receive right. |
| `0x325` `XPC_CHECKIN`, name `com.apple.trustd`, type 6, handle 0 | Wire error 124 (unknown service), no port. The reserved test name can receive `MOVE_RECEIVE` with a reply port, no descriptors and a typed `flags` field. |
| `0xce` `CHECKIN`, same name, type 7 | Wire error 124. This handler does not issue a receive right for any name. |
| `0x324` `XPC_LOOKUP`, same name | Wire error 124. `0xcc` registration can publish an existing send right locally; it does not create a listener declaration or make a plain port pass `mach_port_is_connection_for_service`. |

`domain_test.c` reuses the [named-listener fixture](../../../host/launchd_listener_test.c).
The parent keeps its live listener and a dynamically registered alias while a
fresh `exec` looks up both: both are unknown. The child can claim its *own*
listener without changing the parent's. The successful local `w00t` sends the
actual receive/send descriptors, checks the connection's service identity and
sends messages in both directions. The host does not run libxpc or Apple code.

## First gate: start only the unchanged daemon

The 23G90 base-OS evidence
identifies the executable, its `_trustd` UID/GID (282/282), the plist's
no-argument invocation and the listener/`CFRunLoopRun` sequence at unslid
`0x100029104–0x10002913c`. This is a static call path. The experiment below
can distinguish an earlier initializer failure, a rejected check-in, a
delivered listener right and execution of the run-loop call.

`observer.mk` replaces **only `launchd.o`** in a private LSK. Its `-D` renames
the original entry point within that object. The wrapper delegates the actual
request and returns the original reply. `ipc.o`, the original binary and cache
are unchanged. At the first bootstrap dispatch it latches `IOSWINE_TRUST_LAUNCH`:

- **`observe`** keeps the stock declaration. The fixed log lines report the
  actual `com.apple.trustd` check-in routine and reply. There is no alias.
- **`declare`** substitutes `com.apple.trustd` for the *one* test declaration
  inside the helper. All original shape, duplicate, copyout and lifetime
  checks still apply. A legacy `0xce` or an incompatible `0x325` still fails.
  No `svchost` handler is installed; no XPC payload or trust result is forged.
- An unset or different value retains stock behavior with no observer output.

**Lead command (Linux PC, from the integrated worktree root):** use the
project's patched `$HOME/bin/qemu-aarch64-ios` (or set `QEMU` to its absolute
path), bubblewrap with unprivileged user namespaces, and the normal pinned
cache and slim `build/sysroot-23G90`. Under `vendor-local/trust-launch-23G90/`,
stage `usr/libexec/trustd` and the **complete**
`System/Library/Security/Certificates.bundle/` from the supplied image's
`Manifest.OS` volume. The slim sysroot alone lacks them. The runner checks the
daemon SHA-256; it expects the bundle from that same trusted extraction.

```sh
p=tests/apps/NetProbe/trust-launch
make -j4 -f Makefile -f "$p/observer.mk" loader tls-sites trust-launch-observer
tools/check_lsk.sh build/trust-launch/observer.dylib
python3 tools/qhost_lock.py /usr/bin/python3 "$p/run.py" observe vendor-local/trust-launch-23G90
python3 tools/qhost_lock.py /usr/bin/python3 "$p/run.py" declare vendor-local/trust-launch-23G90
```

Each invocation prints its own `build/trust-launch/{observe,declare}-*/`
directory and the copyout PC for **that link**. `run.py` invokes the loader on
`/usr/libexec/trustd`, with no daemon arguments. In `bwrap` the cache, sysroot,
bundle, executable and observer are read-only. `/private/var` (`/var`) is a
new helper-only data tree; HOME, temp, preferences and database writes stay
private. The root is read-only, PID/IPC/network namespaces are separate, and
the supervisor passes no app directory, presenter socket or lock FD. UID/GID
282 inside this user namespace is a startup condition, not a peer audit token.

**How to read a run:**

1. Check `guest.log` for loader/initializer errors, then `[trust-launch]`.
   A mode banner is only the first bootstrap call. `0x325: error 124` or
   `0xce: error 124` is a rejected check-in for the exact name. No receipt
   does not identify which earlier dependency failed.
2. In `declare`, `0x325: MOVE_RECEIVE reply built` is *before* queuing and
   copyout. `listener receive right live` samples the actual IPC listener on
   a subsequent bootstrap dispatch. If the daemon goes quiet without another
   dispatch, use `var/pc.log`: match an executed `Trace` block to its `IN`
   disassembly starting at the printed successful descriptor copyout. `run.py`
   locates the XPC receive path's copyout call and its non-null return branch
   using `ipc.o` and the linked symbol, adding the loader's LSK slide. A mere
   translated block, a pending reply, or `busy` alone is insufficient.
3. In the same daemon run require the executed main blocks for the listener
   setup/activation and the call at the end of `0x100029104–0x10002913c`,
   followed on the main thread by entry to `CFRunLoopRun` (`0x1835c5da4` in
   the pinned cache). The trace filter covers both ranges. Check the caller
   when interpreting a run-loop hit; another thread can use CoreFoundation.
   The independent copyout receipt may arrive asynchronously. A crash, an
   idle process or timeout status 124 alone proves none of these steps; the
   outer 90-second timeout is normal for a daemon that stays in the run loop.

This source change has **host evidence only**. No guest startup, client
callback, op 8 evaluation, or HTTPS success is claimed.

## Second gate: an app actually gets an op 8 reply

The listener, `g_ports`, `g_entries`, queued messages and registration table
are ordinary process-local memory. Equal Mach names in two execs can refer to
unrelated objects. A helper-local listener leaves the app's lookup unanswered.
A cross-process relay must satisfy all of the following separately:

- Route the app lookup and libxpc `w00t` to a live helper connection. Keep
  send/receive rights local to each namespace and translate them to owned
  endpoints; bind connections to the correct listener generation across
  disconnects and helper restarts. Copying port integers is not routing.
- Bind the **real client** to an authenticated channel. The daemon obtains
  the *connection* audit token and creates a `SecTask`; a request `auditToken`
  for delegation is separately entitlement-checked. The broker PID, lookup's
  `req_pid`, launchd reply trailer and bytes from the app cannot establish the
  client's identity or rights. Fail closed where attribution is unavailable.
- Snapshot and bound request bytes/rights before leaving `ipc_lock`. The real
  daemon replies asynchronously. Own one local send-once reply right through
  completion; correlate it by request and port generation, consume it once,
  cancel it on death/timeout, and reject late or duplicate completions. No
  waiting on a helper or running a validator under the IPC mutex.
- A real DER chain can exceed the synchronous `svchost` 1024-byte envelope.
  Support large inline receives (`MACH_RCV_LARGE` retry), distinguish a whole
  out-of-line envelope from a per-value data memory entry, and copy or map
  validated extents into the *destination* address space with explicit
  ownership, budgets and cleanup on failed send, cancellation or teardown.
  Reusing a sender pointer or a memory-entry name across processes is invalid.
- Protect the issuer tables, trust settings, pinning/Valid databases, SQLite
  WALs and preferences from app writes. Sharing HOME, a writable sysroot,
  cache or database lets the requesting app change the authority which judges
  its certificates. Mount pinned assets read-only and enforce private helper
  state and a mediated request channel **on both sides**. A `0700` directory
  alone does not isolate two unsandboxed processes running as the same host UID.

The [deferred transport test](../trust-async.md) returns a synthetic service
error. After a real relay exists, require the unchanged daemon's own op 8
reply (evaluated chain or actual service error), a positive policy decision
for a known good chain and a discriminating wrong-name failure on the same
chain before attributing any trust result to it.

## Reproduce the host checks

```sh
bash tests/apps/NetProbe/trust-launch/host-check.sh
```

On Linux x86-64 this compiles stock and observer variants with Clang, first
plain, then with `-fsanitize=address,undefined -fno-sanitize-recover=all`.
In each build the private `declare` arm checks pending lookup 124, receive
copyout, duplicate check-in 16, local `w00t`, a second exec's lookup 124 while
the parent still serves, and lookup 124 after destruction. The `observe` and
off controls retain the stock test listener and rejection of `trustd`.
