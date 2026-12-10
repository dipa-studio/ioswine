# AudioProbe

Freestanding arm64 iOS Mach-O acceptance fixtures for the ioswine audio bridge (Stage 5 #28).

## Fixtures

1. **`AudioProbe` (`main.c` + `libsystem_kernel/src/audio_bridge.c`):**
   - Links only `/usr/lib/libSystem.B.dylib` (`tests/libsys/libSystem.tbd`). Zero UIKit, AudioToolbox, `libm`, or raw `svc #0` instructions (seccomp clean).
   - Streams a bounded **160 ms** (`--ms 120..200`, default 160 ms = 7,680 frames @ 48 kHz stereo) 440 Hz PCM sine wave over the real `ISWA v1` client (`audio_bridge`) to Android's `audio_helper --serve <sock>`.
   - Checks both negative paths (absent helper fast-fail `AUDIO_BRIDGE_ENOHELPER = -2`, unsupported format/rate/channel rejection `AUDIO_BRIDGE_EINVAL = -1`) and positive delivery (`OPEN`/`READY` routing metadata, `want_ack=1` chunk acceptance, `DRAIN`, `STATUS` `hw_written >= total_frames`, clean `CLOSE`/EOF, and post-close `EDISCONN`).

2. **`AudioQueueProbe` (`aq_probe.c` + `AudioToolbox.tbd`):**
   - Separate, strictly non-intercepting probe of Apple's real 23G90 `AudioToolbox.framework` `AudioQueueNewOutput` -> `AudioQueueAllocateBuffer` -> `AudioQueueEnqueueBuffer` -> `AudioQueueStart`.
   - Never fakes success: before `com.apple.audio.AudioQueueServer` is wired in `lsk`/`launchd`, `AudioQueueNewOutput` returns a real non-zero `OSStatus` and exits `1` (pass `--expect-unwired` to capture the pre-wiring `IOSWINE_IPC_TRACE=1` baseline cleanly with exit `0`).

## Build (from repository root)

`make audio-probes audio-helper` builds both guest executables and the Android helper. The explicit commands below show the individual guest link inputs.

```bash
NDK=${ANDROID_NDK_HOME:-$(ls -d "$HOME"/Android/ndk/* | sort -V | tail -n 1)}
LD64="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/ld64.lld"
GUEST_CFLAGS=(-target arm64-apple-ios17.0 -std=c11 -ffreestanding -nostdlib
              -fno-stack-protector -fno-builtin -O2 -Wall -Wextra -Werror)

mkdir -p build/tests/apps

# 1. Guest Mach-O AudioProbe (real ISWA audio_bridge client)
clang "${GUEST_CFLAGS[@]}" -Ilibsystem_kernel/src \
  -c tests/apps/AudioProbe/main.c -o build/tests/apps/AudioProbe_main.o
clang "${GUEST_CFLAGS[@]}" -DAUDIO_BRIDGE_GUEST_DARWIN -Ilibsystem_kernel/src \
  -c libsystem_kernel/src/audio_bridge.c -o build/tests/apps/AudioProbe_bridge.o
"$LD64" -arch arm64 -platform_version ios 17.0 17.0 -fixup_chains -e _main \
  -o build/tests/apps/AudioProbe \
  build/tests/apps/AudioProbe_main.o build/tests/apps/AudioProbe_bridge.o \
  tests/libsys/libSystem.tbd

# 2. Guest Mach-O AudioQueueProbe (real 23G90 AudioToolbox AudioQueue* probe)
clang "${GUEST_CFLAGS[@]}" \
  -c tests/apps/AudioProbe/aq_probe.c -o build/tests/apps/AudioQueueProbe.o
"$LD64" -arch arm64 -platform_version ios 17.0 17.0 -fixup_chains -e _main \
  -o build/tests/apps/AudioQueueProbe \
  build/tests/apps/AudioQueueProbe.o \
  tests/apps/AudioProbe/AudioToolbox.tbd tests/libsys/libSystem.tbd
```

## Run on `zeus` (`tools/dev.sh`)

Push the Android AAudio helper and guest Mach-O executable:

```bash
tools/dev.sh push build/android/audio_helper audio_helper
tools/dev.sh push build/tests/apps/AudioProbe AudioProbe
```

### 1. Native AAudio probe (verify Android routing before guest test)

```bash
tools/dev.sh run audio_helper --probe --rate 48000 --channels 2 --format s16 --low-latency
tools/dev.sh run audio_helper --probe --rate 48000 --channels 2 --format s16 --tone-ms 160 --freq 440
```

### 2. Negative acceptance: helper absent (MUST fail fast, never hang or fake OK)

```bash
tools/dev.sh root 'rm -f /data/local/tmp/ioswine/audio.sock'
# Expect-missing arm -> exit 0
tools/dev.sh root 'cd /data/local/tmp/ioswine && IOSWINE_DSC=/data/local/tmp/ioswine/dsc/dyld_shared_cache_arm64e ./ioswine-loader ./AudioProbe --expect-missing'
# Positive arm with no helper -> MUST exit 1 (rc=-2)
tools/dev.sh root 'cd /data/local/tmp/ioswine && IOSWINE_DSC=/data/local/tmp/ioswine/dsc/dyld_shared_cache_arm64e ./ioswine-loader ./AudioProbe'
```

### 3. Positive acceptance: guest Mach-O -> ISWA socket -> Android AAudio

Terminal 1 (serve one session on `/data/local/tmp/ioswine/audio.sock`):

```bash
tools/dev.sh run audio_helper --serve /data/local/tmp/ioswine/audio.sock --once
```

Terminal 2 (once the socket exists, run guest Mach-O `AudioProbe`):

```bash
tools/dev.sh root 'cd /data/local/tmp/ioswine && test -S audio.sock && IOSWINE_DSC=/data/local/tmp/ioswine/dsc/dyld_shared_cache_arm64e ./ioswine-loader ./AudioProbe --ms 160 --format s16'
```

Optional F32LE and `SOCK_STREAM` checks: repeat with `--format f32` (and `--serve ... --stream --once`).

### 4. Optional trace-backed `AudioQueueNewOutput` baseline (`AudioQueueProbe`)

```bash
tools/dev.sh push build/tests/apps/AudioQueueProbe AudioQueueProbe
tools/dev.sh root 'cd /data/local/tmp/ioswine && IOSWINE_IPC_TRACE=1 IOSWINE_DSC=/data/local/tmp/ioswine/dsc/dyld_shared_cache_arm64e ./ioswine-loader ./AudioQueueProbe --expect-unwired'
```

## Acceptance Table

| Run | Mode | Expected guest output | Expected helper output | Exit code |
|---|---|---|---|---:|
| Native probe | `audio_helper --probe` | — | `probe OK device_id=... rate=48000 ... state=STARTED` | `0` |
| Native tone | `audio_helper --probe --tone-ms 160` | — | `tone done freq=440.0Hz ms=160 written>=7680 read>0` | `0` |
| Negative: expect missing | `AudioProbe --expect-missing` (no helper) | `missing_helper OK rc=-2`, `bad_format OK`, `PASS expect_missing rc=-2` | not running | `0` |
| Negative: helper absent | `AudioProbe` (no helper) | `FAIL connect sock=... rc=-2` | not running | `1` |
| Positive: guest PCM bridge | `AudioProbe --ms 160` + `audio_helper --serve ... --once` | `missing_helper OK`, `bad_format OK`, `open OK transport=seqpacket device_id=...`, `write OK frames=7680`, `drain OK hw_written>=7680`, `close OK (clean EOF)`, `PASS` | `open ok rate=48000 ch=2 ...`, `session ended written>=7680 read>0`, socket unlinked | `0` |
| Baseline: public AudioQueue | `AudioQueueProbe --expect-unwired` | `AudioQueueNewOutput status=<nonzero>`, `PASS expect_unwired` (plus `IOSWINE_IPC_TRACE` lookup for `com.apple.audio.AudioQueueServer`) | not needed | `0` |
| Positive: public AudioQueue (future) | `AudioQueueProbe` (default) | `BLOCKED` until `AudioQueueServer` is wired; `PASS callbacks>=2 frames=7680` once wired | serves bridged PCM | `1` today / `0` once wired |
