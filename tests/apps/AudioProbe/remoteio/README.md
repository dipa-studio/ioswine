# AudioRemoteIOProbe

Guest probe using Apple's public `AudioToolbox` APIs. The default tests a render callback; `--mpv-order` also tests the output-layout query made by Yattee's embedded mpv.

## What it tests

Calls **only** public Apple `AudioToolbox.framework` C APIs:

1. `AudioComponentFindNext` (`'auou'` / `'rioc'` / `'appl'`)
2. `AudioComponentInstanceNew`
3. `AudioUnitSetProperty(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, ...)`
4. `AudioUnitSetProperty(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, ...)`
5. `AudioUnitInitialize`
6. `AudioOutputUnitStart` -> renders a bounded 440 Hz stereo sine wave (F32 or S16, interleaved or non-interleaved, 48 kHz or 44.1 kHz) inside the real `AURemoteIO::IOThread` callback
7. `AudioOutputUnitStop` (plus optional `--restart` second Start/Stop cycle)
8. `AudioUnitUninitialize` -> `AudioComponentInstanceDispose`

No symbol interposition, no private APIs, zero raw `svc #0` instructions.

## Build (from repo root)

```sh
make -j4 loader lsk build/tests/apps/AudioRemoteIOProbe
```

## PC QEMU replay (Lead)

Stage `build/ioswine-loader` and `build/libsystem_kernel.dylib` in the existing 23G90 PC runtime at `/data/local/tmp/ioswine/`. From the repo root, start the host PCM sink and pass `--restart` after the guest executable to request its second session:

```sh
SOCK=/tmp/opencode/rio-pc-test.sock
python3 tests/apps/AudioProbe/remoteio/iswa_sink.py \
  --sock "$SOCK" --sessions 2 --min-frames 14000 --expect-freq 440 --timeout 50 \
  --wav /tmp/opencode/rio-pc-test.wav &
SINK_PID=$!
for i in $(seq 1 30); do [ -S "$SOCK" ] && break; sleep 0.05; done
QID=081-audio-remoteio IOSWINE_AUDIO_SOCK="$SOCK" \
  tools/qrun 45 "$PWD/build/tests/apps/AudioRemoteIOProbe" \
  --format f32 --interleaved --rate 48000 --ms 160 --restart
wait "$SINK_PID" && grep -Fx 'AudioRemoteIOProbe: PASS rate=48000 fmt=f32 layout=interleaved target_frames=7680 restart=1' \
  /data/local/tmp/ioswine/q-q081-audio-remoteio.log
```

Expected:
- `qrun` prints the guest status (`rc=0 frames=0`); the probe's output goes to the QID-specific log checked above.
- `iswa_sink.py` prints two sessions (`frames>=7680`, `rms~0.17`, `snr_440hz>30dB`, `xruns=0`) and `iswa_sink: PASS`.
- Negative control (no helper listening at `IOSWINE_AUDIO_SOCK`): `--expect-fail` exits `0` with `AudioOutputUnitStart status=-10863`.

For the mpv order, run the same sink with `--sessions 1 --min-frames 7000`,
use a fresh QID and replace `--restart` with `--mpv-order`. The probe now
initializes the unit **before** querying `AudioChannelLayout` on output bus 0,
then sets `StreamFormat` and the callback on the input scope and starts the
unit. The layout check requires a complete header with stereo tag `0x650002`,
zero bitmap and zero descriptions. Check both getter statuses and the PCM
receipt separately. This isolates the public AudioUnit calls; the
probe does not configure `AVAudioSession`. For the real app and the fixture
sink mode, see [PC audio replay](../../VideoProbe/README.md#pc-audio-replay).
