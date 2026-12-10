# ipc-xnu scenario tests: results

Harness-Tests lane, task 011. Tests live in this directory
(`~/workspace/ioswine/ipc-xnu/harness-tests/`); run them with
`./build.sh` (plain cc, then ASan+UBSan). `IPC_SRC=base` (default)
tests the reference tree, `IPC_SRC=patched` tests the patch lane's
copy in `~/workspace/ioswine/ipc-xnu/`.

## What was run (BASE)

Date: 2026-11-12. Command: `./build.sh` (IPC_SRC=base, default).
Build exit code: 1, because the expected-before-patch scenarios
fail (see below). Per-binary check counts are identical in the
plain and ASan+UBSan runs, and repeated runs are deterministic
(test_notifications FAIL and test_sync_send PASS three times each).

Base files under test (read-only reference tree
`~/workspace/ioswine/src-1112b/libsystem_kernel/src/`):
- ipc.c sha256 `dc5714172d2a500bf1d471301ec7ee0bd1010f612e6b34fa5df33466804ff189`
- ipc.h sha256 `7f54605b416c16a99bb8bb8281fc677d2771ddf482db24b9eb98f9a76d925e3c`
- kevent.c sha256 `2273352b409060c7fc1cd60e5754568d9c6349f3cc1be7a0aa5f9a4ee2bee148`
- workq.c sha256 `335436a5af121b9d5c77c513724138f2920b831c49f5bac81fd5cc8360d346cb`

The harness (`../harness/`, Lane C) is reused read-only; the
top-level source copies in `~/workspace/ioswine/ipc-xnu/` were not
read or built (the patch lane is editing them). One build
scaffolding note: `build.sh` stages a copy of ipc.c into
`build/stage/` (and `build-asan/stage/`) because ipc.c uses quoted
`#include "linux.h"` / `"svchost.h"` and gcc searches the
including file's directory first; compiling it in place in the
reference tree would pick up the target (aarch64) linux.h and the
real svchost.h. Only ipc.c is staged, not ipc.h, so every
`#include "ipc.h"` resolves to the same `$SRC_DIR/ipc.h` and
`#pragma once` works. The staged copies are generated and deleted
on rebuild; no source is modified.

## Per-scenario results

"BASE" is what the Harness-Tests lane ran. "PATCHED" is what the
orchestrator ran on 2026-11-12 by re-running `./build.sh
IPC_SRC=patched` against the patch lane's copy: **16 passed, 0
failed** (8 steps x plain + ASan/UBSan). The base run is
**6 passed, 10 failed**. Patch item numbers refer to AUDIT.md's
patch list.

### 1. Notifications (`test_notifications.c`, 64 checks)

| sub-scenario | BASE (ran) | PATCHED (expected) |
| --- | --- | --- |
| dead_name | notification arrives (id 0x48, size 36, not_port correct, local port NULL); hook check FAILS | hook check passes (patch item 2 adds the hook at the destroy site) |
| no_senders_deferred | notification arrives (id 0x46, not_count 7, as set via ipc_port_set_mscount); hook check FAILS | hook check passes (patch item 2, deallocate site) |
| no_senders_immediate | notification arrives (id 0x46, not_count 5, as set); hook check FAILS | hook check passes (patch item 2, immediate site) |
| send_once | notification arrives (id 0x47, size 24); hook check FAILS | hook check passes (patch item 2, send-once site) |
| port_destroyed | PASS as documentation: registration returns success but no notification arrives | same (no delivery site in base ipc.c; not in the patch list, so no change is expected) |

BASE totals: 64 checks, 4 failures, all four being the hook
assertions. The message-arrival assertions all pass on base: the
enqueue code exists, only the hook calls are missing.

### 2. MOVE_RECEIVE (`test_move_receive.c`, 35 checks)

| sub-scenario | BASE (ran) | PATCHED (expected) |
| --- | --- | --- |
| move_receive | PASS: sender loses the receive right at send time (type SEND only), receiver gets a NEW name with disposition PORT_RECEIVE, and the transferred right works (ping sent to it and received on it) | PASS (unchanged) |
| stale_pointer_after_destroy | FAIL: after the carried port is destroyed while the message is queued, the receive delivered name 0x40b with disposition 17 (PORT_SEND), i.e. a live SEND right for the destroyed port | PASS: delivered name must be MACH_PORT_NULL (patch item 5, whichever half is implemented) |

Finding recorded while writing this test: the audit's "slot can
be REUSED after destroy" leg does not occur in the current code,
because a `struct ipc_port` slot is never freed (`in_use` is only
cleared on allocation failure, ipc.c:536/561/584, never in
destroy/destruct). The stale pointer therefore keeps pointing at
the leaked old struct rather than at a different port. The hazard
demonstrated here is "a right for a destroyed port is delivered",
not "a different port's name is delivered".

### 3. Port name reuse / uniqueness (`test_port_names.c`, 1442 checks)

PASS on BASE (0 failures), all three sub-scenarios
(name_reuse, name_uniqueness over 50 allocate/destroy cycles,
port_names_list). The generation bump works, destroyed names do
not resolve (ipc_port_type returns KERN_INVALID_NAME,
ipc_port_has_receive_right returns 0), and ipc_port_names drops
destroyed names. Expected PATCHED: PASS (unchanged).

### 4. Special reply port (`test_special_reply.c`, 11 checks base)

| BASE (ran) | PATCHED (expected) |
| --- | --- |
| FAIL (2 checks): the second get after destroy returned the stale destroyed name 0x403, and it has no receive right | PASS: fresh valid port, different name, receive right present |

The TSD[8] logic runs through `tsd8_port.{c,h}`, a host port of
mach.c's `lsk_thread_get_special_reply_port` (mach.c:80-96) and
the TSD-clearing half of `lsk_mach_port_destroy` (mach.c:376-389).
The real code reads the TSD base from `tpidr_el0` (`mrs`
instruction, aarch64-only) and cannot run on the x86_64 host; the
port replaces only the TSD base source (pthread TLS) and copies
the logic verbatim, including the slot offsets (TSD[2] +16,
TSD[8] +64) and the fact that the get calls `ipc_mach_reply_port()`.

Probe (ran, in /tmp, not part of build.sh): compiling the same
test with `-DTSD8_PATCHED=1` against the BASE ipc.c passes (12
checks, 0 failures). That validates the host-ported patched logic
(clear TSD[8] on destroy, re-validate the cached name on get);
it does NOT validate the patch lane's actual mach.c, which must
be verified by compiling mach.c for aarch64 and on the device.
`build.sh` ties TSD8_PATCHED to IPC_SRC (0 for base, 1 for
patched), so the orchestrator's patched run exercises it.

### 5. MACH_RCV_TOO_LARGE / LARGE (`test_too_large.c`, 16 checks)

PASS on BASE (0 failures), both sub-scenarios. Documents the
current semantics for a 64-byte message with an 8-byte trailer
(needed 72, buffer 32):
- without MACH_RCV_LARGE: returns MACH_RCV_TOO_LARGE, reports
  msgh_size 72, and the message is dequeued AND DESTROYED (a
  later receive times out).
- with MACH_RCV_LARGE: returns MACH_RCV_TOO_LARGE, reports
  msgh_size 72, and the message is PRESERVED (a later receive
  with a big buffer gets the whole message).
Expected PATCHED: PASS (unchanged). Whether XNU consumes the
message under MACH_RCV_LARGE (partial copy) instead of preserving
it is not verified here and is not in the patch list; if the patch
lane changes it, this test must be updated to match.

### 6. Sync send+wait (`test_sync_send.c`, 17 checks)

PASS on BASE (0 failures). The sender thread stayed blocked at
the 150 ms check (the receiver replies at about 300 ms), then
unblocked with the correct reply (id, magic, text), and never
returned MACH_RCV_PORT_DIED spuriously. This is the M1 scenario;
the blocking-receive fix is already in the tree (ipc.c:2449-2452),
so a PASS here is the expected result. If it had failed, that
would have been a real finding. Expected PATCHED: PASS (unchanged).

### 7. Lock-order checker (`lock_order.py`, static analysis)

BASE (ran): FAIL. The forward cycle is PRESENT and the
opposite-order leg is PRESENT. Evidence (base file:line):
- E0 ipc_lock is non-recursive (ipc.c:32-40, plain atomic
  exchange + futex, no owner/recursion).
- E1 hook fires under ipc_lock: g_enqueue_hook call sites at
  ipc.c:1919, 1969, 2045, 2244 (inside ipc_send_locked) and
  1728 (timer), installed as kevent_machport_notify (kevent.c:562).
- E2 kevent_machport_notify takes kq_lock (kevent.c:608).
- E3 kevent_machport_notify_locked calls workq_dispatch_kevent
  (kevent.c:595).
- E4 workq_dispatch_kevent holds wq_lock across wq_spawn_worker
  (acquired workq.c:241, spawn workq.c:307; the releases at
  250/260/281 are early exits followed by return, so the lock is
  still held at the spawn).
- E5 wq_spawn_worker calls ipc_port_allocate_thread (workq.c:202),
  which takes ipc_lock (ipc.c:527).
- E6 kevent_apply_changes holds kq_lock (kevent.c:801) while
  calling ipc_port_has_receive_right (kevent.c:868) and
  ipc_port_peek_size (kevent.c:943, 955), which take ipc_lock.

Expected PATCHED (ran 2026-11-12, IPC_SRC=patched): PASS (exit 0).
The forward cycle is ABSENT: E1 is gone because the patch defers
the enqueue hook out of ipc_lock (item 3, deferred-hook FIFO
drained from ipc_unlock with no lock held), so no hook fires while
ipc_lock is held. The opposite leg E6 is still PRESENT as a code
fact (kevent_apply_changes still calls ipc_port_* under kq_lock),
but it is now the consistent order, not a violation: a deadlock
needs a cycle, and the remaining orders are kq_lock -> wq_lock
-> ipc_lock (hook drain, poller) and kq_lock -> ipc_lock, a total
order with no path taking ipc_lock then kq_lock. The checker was
corrected on 2026-11-12 to fail only on a cycle (its original
criterion, "both legs gone", assumed the fix would remove both
orders; the deferred-hook design legitimately resolves the cycle
by removing the forward edge alone).

Why static, not runtime: the runtime check is infeasible on the
x86_64 host. kevent.c and workq.c do not compile there: they
contain aarch64-only clone trampolines (`___iosw_poller_clone`,
`___iosw_wq_clone`, raw `mov x8, #220` / SYS_clone asm) and
target-only syscalls (epoll/eventfd/clock_gettime/read/gettid),
and no aarch64 runtime (qemu-aarch64) is available in this
environment (checked: `which qemu-aarch64` finds nothing; the NDK
aarch64 clang exists but there is nothing to run its output
under). Replacing the clone trampolines with pthreads would test a
host port of the thread-spawning core, not the real workq.c, so
that was not done. The script verifies each edge against the
actual source text; the E4 edge uses a documented control-flow
heuristic (a release followed by a return is an early exit).

### 8. M6 regression (`test_m6.c`, 28 checks)

Added by the orchestrator on 2026-11-12, adopting the patch lane's
regression test (it lived in /tmp, not shipped). Three
sub-scenarios, all about a message carrying a port that is
destroyed while queued:

| sub-scenario | BASE (ran) | PATCHED (ran) |
| --- | --- | --- |
| destroy via ipc_port_destroy | FAIL: delivered a live SEND right for the destroyed port | PASS: delivered name MACH_PORT_NULL |
| destroy via mod_refs (RECEIVE, -1) | FAIL: delivered a live SEND right for the destroyed port | PASS: delivered name MACH_PORT_NULL |
| positive (port alive) | PASS: valid right delivered, usable, deallocatable | PASS (unchanged) |

The mod_refs path is the gap the patch lane found while fixing
M6: `ipc_port_mod_refs(RECEIVE, -1)` cleared `has_receive_right`
with no generation bump, so the generation check alone would not
have caught a right destroyed that way. The fix bumps the
generation on every receive-right destroy, whichever path destroys
it. `test_move_receive` (scenario 2) covers only the
ipc_port_destroy path; this test is the only coverage for the
mod_refs path.

## How to re-run

```
cd ~/workspace/ioswine/ipc-xnu/harness-tests
./build.sh                  # IPC_SRC=base (default)
IPC_SRC=patched ./build.sh  # after the patch lands
```

A clean run under IPC_SRC=patched (exit 0, all 8 steps green in
both builds) means the patch satisfies every scenario. Verified
2026-11-12 by the orchestrator: 16 passed, 0 failed. The
TSD8_PATCHED logic follows IPC_SRC automatically. Note the
patched run also needs the patched kevent.c/workq.c in
`~/workspace/ioswine/ipc-xnu/` for lock_order.py (patch items 3
and 4 touch those files).

## Files

- common.h - shared CHECK macros, scenario bracketing, port helpers
- test_notifications.c - scenario 1 (dead-name, no-senders x2, send-once, port-destroyed)
- test_move_receive.c - scenario 2 (MOVE_RECEIVE, stale pointer)
- test_port_names.c - scenario 3 (name reuse, uniqueness, port_names list)
- test_special_reply.c - scenario 4 (M8 TSD[8]); tsd8_port.{c,h} is the mach.c host port it uses
- test_too_large.c - scenario 5 (MACH_RCV_TOO_LARGE / LARGE)
- test_sync_send.c - scenario 6 (sync send+wait, two threads)
- lock_order.py - scenario 7 (static lock-order analysis)
- test_m6.c - scenario 8 (M6 regression, adopted from the patch lane)
- build.sh - builds and runs everything, plain and ASan+UBSan
- RESULTS.md - this file

Total: 2,004 lines of test code (excluding this file). No Apple
binaries. Nothing under `~/workspace/ioswine/src-1112b/` or
`../harness/` was modified.
