# Deferred trust request: host transport proof

`trust_async_test.c` delivers an unsupported-service reply over the real
ioswine Mach queues after an asynchronous handoff. A blocked worker does not
prevent another thread from allocating a port and completing an unrelated
Mach send/receive. No Apple service is registered. The child process reads a
synthetic op 8 request; its only defined answer is **unsupported**. This test
does not exercise Security.framework, validate certificates or establish HTTPS.

## Where ownership must change

`ipc_send_locked` calls `svchost_process_msg` with a **1024-byte envelope**
budget. The handler gets a borrowed `xw_reader`, a reply builder and its
registration context. The `PORT_KOBJECT_SVCHOST` branch then retires a moved
reply name, even if the handler returned no bytes. Saving the port number or
an `xw_value.ptr` to use later loses ownership. The fakeboard pump after
`ipc_unlock` is a useful callout precedent, but it still runs in the sender's
thread. A verifier must have its own worker and a bounded, independently
wakeable queue.

The fixture uses an **anonymous** inbox instead of that kobject branch. It
includes unmodified `ipc.c` for its private locked operations, as the named
listener host tests do. Only its mmap failure injector and unrelated service
and VM stubs are test doubles.

1. **Admit before dispatch.** Check exact Mach extent, simple inline framing,
   allowed dispositions and a live, plain reply port. Reserve one of four
   active slots and refuse ID wrap. `ipc_send_locked` copies at most 128 KiB
   of body into an owned `ipc_kmsg`, handling `MAKE_SEND_ONCE` and
   `MOVE_SEND_ONCE`. The slot refers to that kmsg. A failed admission moves
   no rights and publishes no ID. The normal queue limit alone does not bound
   admission on this IPC implementation.
2. **Leave the lock.** A worker claims the FIFO head and copies its CPX bytes
   to its own bounded buffer. The request's send-once right stays in-flight
   in the broker's kmsg, identified by `reply_port` and `reply_gen`. Queue
   availability is checked under the mutex; the generation/futex wait runs
   outside it. This works when the queued message precedes the waiter, too.
   No verifier, socket I/O or condition wait runs under `ipc_lock`.
3. **Correlate the helper.** The separate host process is created before
   submission. One anonymous `SOCK_SEQPACKET` endpoint per test exchange
   carries a four-byte versioned tag, an eight-byte big-endian broker ID and
   inline CPX bytes. It passes no Mach endpoint or native C struct. Reject a
   wrong ID, extra reply bytes (including packet truncation) or EOF. On these
   failures, cancel the ID associated with the local exchange. An ID is for
   correlation; it confers no app identity or trust-store scope.
4. **Claim exactly one reply.** The broker builds the inline CPX body
   outside the original dispatch. Under the IPC mutex it checks the job, port
   epoch, receive state and queue budget. A send-once namespace name exists
   only during one locked copyout + `MOVE_SEND_ONCE` send. On send allocation
   failure remove the temporary name without dropping the in-flight right.
   On success, IPC queues the bytes, wakes receivers and schedules the real
   enqueue hook for *after* unlocking. A live cancellation emits the ordinary
   `MACH_NOTIFY_SEND_ONCE`, not a trust rejection. Cancellation remains sticky
   through backpressure. A late/duplicate completion cannot claim a reused
   job slot. A dead reply object cannot be replaced by another receive port
   with the same Mach name. A moved live receive right can be retried.

## Reproduce on a Linux x86-64 host

The host shim uses x86-64 syscall numbers. From the worktree root:

```sh
b=build/trust-async
mkdir -p "$b"
cp libsystem_kernel/src/ipc.c tests/host/host-shim/linux.h "$b/"
TMPDIR="$PWD/$b" clang -std=gnu11 -O1 -g -Wall -Wextra -Werror -pthread \
  -fsanitize=address,undefined -fno-sanitize-recover=all \
  -iquote "$b" -iquote libsystem_kernel/src \
  tests/apps/NetProbe/trust_async_test.c libsystem_kernel/src/xpcwire.c \
  -o "$b/host-test"
"$b/host-test"
```

The fixture checks a real send-once count of **one while pending, zero after
delivery**. Two active rights to one receiver remain independent. It tests
overwritten input, canceled-buffer reuse, concurrent duplicate completions,
cancel-vs-complete, identical numeric name reuse after death, a receive right
moved in a descriptor, helper protocol errors, the request limit and one byte
above it, slot/ID exhaustion, namespace exhaustion, failed kmsg allocations, and
retry after a full destination queue. A receiver with a 1024-byte buffer and
`MACH_RCV_LARGE` sees `MACH_RCV_TOO_LARGE`, resizes and receives the same
single reply. The 4096-byte field `transport_fixture` is synthetic padding;
it is neither a chain nor the `userinfo` DER plist. The CPX response contains
`error = {domain: "NSOSStatusErrorDomain", code: int64(-4)}` and no `result`.

## Gates before a guest service

- **Ingress:** choose a private receiver behind a verified connection, or add
  a narrow deferred case in `ipc_send_locked` *before* synchronous svchost
  completion/consumption. Both must reuse ordinary copyin exactly once and
  preserve the real header dispositions, w00t routing and caller identity.
  The fixture's sender owns its input through `submit`; a live ingress must
  check a stable, owned snapshot of the header, descriptor table and extent
  before taking rights. `ipc_lock` does not make guest memory immutable.
  Do not expose the fixture's anonymous inbox in the guest namespace. The
  host proof assumes only its broker may consume/destroy that queue.
- **Transport:** confirm the 23G90 client accepts a large inline reply via
  its actual receive options and handles the cancellation notification. The
  existing capture established the small `-4` response only. Verify message
  ID, receive-side bits, audit trailer and connection checks; ordinary Mach
  sends do not inherit svchost's privileged reply trailer. Do not synthesize
  a privileged identity to make that pass. For larger inputs and outputs,
  distinguish a leading OOL *whole message* from a per-value XPC data memory
  entry. Measure the framing; do not guess thresholds. Validate descriptors,
  byte limits and VM rights; copy or pin data, account it exactly once, and
  test allocation failure, queued drops, death during unlocked VM work and
  receiver cleanup. This proof rejects complex envelopes at ingress.
- **Lifecycle:** provide app-isolated helper startup and authenticated channel
  association, per-process/connection budgets (including completed but unread
  replies and outstanding helper work), deadlines and teardown on disconnect,
  receive-right death, helper restart and guest exit. `RETRY` retains ownership
  in this proof; production needs a bounded deadline, automatic retry/wakeup
  and a terminal cancellation path even under sustained memory pressure. A
  test `fork`/socketpair and fixed worker count are not the Android helper ABI.
- **Semantics:** the actual validator must produce the evaluated chain and
  enforce every requested policy against authorized app-local anchors. Verify
  signed `result`, DER property-list `details`/`info`, nonempty DER `chain`
  array, negative-policy detail-to-error mapping, and service failures against
  a genuine client. An `error` dictionary and a certificate rejection are
  separate reply forms. See the [pinned client contract](trust-service.md) and
  [owned policy input](trust-request.md). No host transport result closes the
  guest `NSURLSession` acceptance gate.
