# AudioQueueNewOutput: first service round trip on 23G90

`AQReceipt` tests whether the public `AudioQueueNewOutput` call can deliver its
format to `com.apple.audio.AudioQueueServer` and receive a service error back.
The private handler returns different errors for 48 kHz and 44.1 kHz. The
guest checks both exact statuses and null queue references. It never allocates
or enqueues a buffer, calls `AudioQueueStart`, or opens the Android helper.

## What the device trace establishes

In `build/076-audio-guest/audioqueue.log:258–261` bootstrap routine `0x324`
returns 124 for `com.apple.audio.AudioQueueServer` during XPC connection
activation (`AudioToolbox` return address `0x1bc431654`). Lines 279 and 309
also show `AudioSession` lookup failures. Despite those, the same execution
reaches the **synchronous NewQueue send**: lines 680–688 contain the second
queue-service lookup, return address `0x1bc586efc` in `NewQueue` and its caller
`0x1bc3f4b80`. The public result is `-302`, null queue (line 696). There was
no receiving queue service in that run. The two direct PCM runs in the same
directory reached 7,680 frames; neither traversed `NewQueue`.

## Pinned request and reply

The following are static reads from the supplied iPhone17,3 23G90 shared
cache (unslid VAs). The public API sets `isInput=false` at `0x1bc449d68`.
The V2 implementation copies the caller's 40-byte `AudioStreamBasicDescription`
at `0x1bc3f4b44–50` and calls the queue client at `0x1bc3f4b7c`. The callback
function and its user-data pointer stay on the client; they are not fields of
this RPC. Apple's [Audio Queue Services Programming Guide](https://developer.apple.com/library/archive/documentation/MusicAudio/Conceptual/AudioQueueProgrammingGuide/)
describes the public buffer and callback contract.

| Key | NewQueue request (XPC dictionary) | Writer |
| --- | --- | --- |
| `#` | **int64** `0x07b49d04` (129277188). This is a SWIX method ID inside the dictionary, distinct from the Mach header ID. | `AudioQueueXPC_Client::NewQueue` `0x1bc586e88–90`; `libAudioToolboxUtility.dylib` `0x1e1ec91c4–d4` sign-extends and writes it. |
| `isInput` | **bool**, false for output | `0x1bc586e94–ea4` |
| `asbd` | **data**, 40 native arm64 bytes (sample rate, format ID/flags, packet/frame layout, channels, bits, reserved). No audio samples. | `0x1bc586ea8–ebc`; size `0x28` |
| `flags` | **uint64** from a uint32; zero in this fixture | `0x1bc586ec0–ed0` |
| `sessionID` | **uint64** from a uint32. The session client supplies it; the probe does not assume a fixed ID. | `0x1bc586ed4–ee4` |

`libAudioToolboxUtility` calls `xpc_connection_send_message_with_reply_sync`
at `0x1e1ec932c`. The SWIX reply constructor negates the signed method ID
(`0x1e1ec98b0–b8`, `0x1e1ec98d4–e4`). The client decodes `#` as signed and
fits it to int32 (`0x1e1ec8f10–2c`); request and reply IDs must sum to zero
in 32 bits (`0x1e1ec9458–64`). `AudioToolbox` then reads signed `.error`;
only the zero branch reads unsigned `queue` as a uint32 (`0x1bc586efc–f30`).
The server dispatch table independently selects the NewQueue arm at
`0x1bc588d7c`: the writer sign-extends `.error`, skips `queue` for nonzero
status, and otherwise writes a zero-extended queue ID (`0x1bc588e48–78`).
Thus the negative reply can be exactly `{ "#": int64(-129277188),
".error": int64(nonzero OSStatus) }`. The generic svchost `error` key alone
does not implement this reply. The named `QueryServer` method uses a different
ID (`0x07b49d03` at `0x1bc586fec`); it is not the send on the recorded stack.

Reproduce the two sides without extracting any Apple binary:

```sh
dsc=vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e
ipsw dyld disass -q -a 0x1bc586e54 -c 68 "$dsc"  # client writer/reader
ipsw dyld disass -q -a 0x1bc588d7c -c 65 "$dsc"  # server reader/writer
ipsw dyld disass -q -a 0x1e1ec9458 -c 4 "$dsc"   # reply ID check
```

## Private build and acceptance

From the worktree root:

```sh
make -j4 -f Makefile -f tests/apps/AudioProbe/queue/queue.mk aq-receipt aq-receipt-host
```

The host test uses synthetic CPX messages through the registered handler,
including both rates, the neighboring method ID, wrong signedness, input,
missing/oversized session ID, malformed format and a too-small reply buffer.
It reads back the signed `#` and `.error` and verifies no queue ID was sent.
The build emits `build/audio-queue-receipt/AQReceipt` (arm64) and
`build/audio-queue-receipt/receipt.dylib` (arm64e). Only the private link's
`daemons.o` is redirected to register the diagnostic. Normal builds do not
link it. The private service is disabled unless `IOSWINE_AQ_RECEIPT=1`.

**Lead, PC guest only** (no helper):

```sh
out="$PWD/build/audio-queue-receipt"
QID=080-aq-receipt IOSWINE_AQ_RECEIPT=1 IOSWINE_LSK="$out/receipt.dylib" \
    tools/qrun 45 "$out/AQReceipt"
grep -aE '^\[aq-receipt\]|^AQReceipt:' /data/local/tmp/ioswine/q-q080-aq-receipt.log
```

Require `rc=0` from qrun, registration, **both** service-side rate receipts,
and these public results:

```text
AQReceipt: AudioQueueNewOutput rate=48000 status=-80480 queue=null
AQReceipt: AudioQueueNewOutput rate=44100 status=-80441 queue=null
AQReceipt: both NewQueue error replies reached the public API
```

For the negative control use the same private dylib with `IOSWINE_AQ_RECEIPT=0`
and a distinct `QID`. Require **no** `[aq-receipt]` registration/request and a
failing probe (`rc=1` on the unwired runtime). A timeout, a bare `-302`, or a
service receipt without the corresponding public status is not a round trip.
If registration is the last receipt, `IOSWINE_IPC_TRACE=1` on this fixture
distinguishes lookup from the `w00t` connection-port handoff (`ipc.c:2648`)
and svchost envelope parsing. Host builds/controls do not establish a guest
round trip or queue playback.

**080 PC guest result:** with receipt registration off, `AudioQueueNewOutput`
returned `-302` at 48 kHz. With registration on, the real client sent both
requests and returned `-80480` at 48 kHz and `-80441` at 44.1 kHz. Both queues
were null; the diagnostic never started playback. See
`build/080-guest-apis-YvMdDMmu/{aq-off,aq-on}/guest.log`.

## Where PCM would enter

In a subsequent implementation, a successful `NewQueue` must identify an
actual queue owned by the connection. The pinned client exposes these later
boundaries; they are not reached by this diagnostic:

- `MapSharedBuffers` (`#=0x07b49d06`, `0x1bc586c48–68`) sends `slabArray`.
  In `makeXPCBoxForSlabs` (`0x1bc34f8f8–9c4`) the client writes `slabID` and,
  on the shared-memory branch, calls `xpc_shmem_create` and sets `shmem`.
  The alternative branch writes integer `ptr` and `length`; an address from
  the guest must never be interpreted as a pointer in the Android process.
- `EnqueueBuffer` (`#=0x07b49d07`, `0x1bc586a04–a6c`) carries `inAQ`,
  optional `createDestroyBuffers` (20 bytes per record), `bufferID` and
  `bufferDataSize`. PCM lives in the referenced buffer. `Start`
  (`#=0x07b49d08`, `0x1bc586894–8e0`) carries `inAQ`, a 32-byte `startTime`
  and `flags`, not a PCM packet.

The next implementation needs real queue/buffer lifetimes, mapped slab
bounds and completion notifications. Transfer selected PCM bytes via the
existing separate helper **outside** the synchronous svchost handler, which
runs under `ipc_lock`. Which slab branch a successful guest run actually uses,
and whether callbacks/consumption advance, still need runtime evidence.
