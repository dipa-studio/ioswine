# Yattee playback fixture

`clock.mp4` is an eight-second, 640×360 H.264 Constrained Baseline / AAC-LC MP4.
Its digits advance from **00 to 95** at 12 fps. A yellow band lights up during
each 440 Hz tone: the first half-second of seconds 0, 2, 4 and 6. Source peak
amplitude is 0.125 full scale (−18.1 dBFS); the other 1.5 seconds of each cycle
are silent. All pixels and samples are synthesized; there are no input videos,
fonts, recordings or downloads. A keyframe every second and a front-loaded MP4
index make seeks easy to check.

## Build and check on the host

From the repository root, with Python 3, FFmpeg (libx264 and native AAC) and
ffprobe on PATH:

```sh
python3 -B tests/apps/VideoProbe/host_test.py
```

This builds `build/VideoProbe/clock.mp4` twice and compares the bytes, checks
the tracks with ffprobe, follows the loopback feed to the stream, compares HTTP
bodies to file slices, then decodes **over HTTP**. It reads both drawn digits
and the band on every frame, checks 384,000 mono PCM samples at 48 kHz for tone
level/frequency and quiet windows, and seeks to 6 s. The seek must return **72**
and produce a separate 206 starting at that keyframe. The connection-count and
wall-clock limits are also exercised. Receipts are in `build/VideoProbe/http.log`.

Example host run (FFmpeg n9.0.2): 45,730 bytes, SHA-256
`344c59313d645545c3702f4642a054d9743ebd25bf9d68eb74ed6041351a1ff8`.
The four tone windows measured 0.0876–0.0884 RMS full scale; the measured
quiet peak was zero. The following receipts count **body bytes written**:

```text
HEAD /clock.mp4 200 0 B
GET /clock.mp4 200 45730 B
GET /clock.mp4 206 2 B bytes 0-1/45730
GET /clock.mp4 416 0 B bytes */45730
GET /clock.mp4 206 9722 B bytes 36008-45729/45730
```

The byte hash and offsets may change with a different encoder build; the test
uses the actual file and ffprobe's packet position. To generate only, run
`python3 -B tests/apps/VideoProbe/generate.py`. To serve it for another client:

```sh
python3 -B tests/apps/VideoProbe/server.py --port 18780 --seconds 180 --requests 128
```

The Linux listener binds only IPv4 `127.0.0.1` and serves allowlisted routes,
one connection at a time, from memory (clip limit 1 MiB). For `/clock.mp4`, GET
returns `video/mp4`, `Content-Length` and `Accept-Ranges: bytes`; HEAD returns
the full representation's headers and no body. Single closed, open-ended and
suffix ranges get 206 with inclusive `Content-Range`; an unsatisfiable range
gets an empty 416 with `Content-Range: bytes */SIZE`. Unsupported units,
malformed syntax and multipart requests are ignored (full 200); a reversed
byte interval is rejected with 416. The listener prints the URL to stdout and
request receipts to stderr.

## Yattee 1.5.1: in-player check (pending)

1. **Local-file control:** With Yattee stopped, import
   `clock.mp4` into its Documents. Launch it, enable **Settings → Browsing →
   Show Documents**, return to **Documents**, select `clock.mp4` and press Play.
2. **HTTP case:** Run the listener above in the **same loopback-only network
   namespace** as the guest. A phone's `127.0.0.1` is not the PC's. In a fresh
   Yattee home open **Settings → Locations → Add Location**, enter
   `http://127.0.0.1:18780`, save and select the Invidious instance. With
   `tools/qrun` on the PC, the [manifest shortcut](../NetProbe/real-apps.md)
   is an alternative to typing. Append these arguments after `Yattee.app/Yattee`:

   ```text
   -instancesManifest http://127.0.0.1:18780/locations.json -countryOfPublicInstances Loopback-076
   ```

   Open **Trending → Frame Clock 080 → Play**. This listener reuses the known
   manifest and thumbnail. The selected video's detail route
   `/api/v1/videos/ioswine0080` adds a muxed `formatStreams` entry pointing to
   `/clock.mp4`. The older NetProbe phone launcher starts its own list-only
   server; it does not serve this MP4.
3. For either input, record which backend is active (AVPlayer or mpv). Capture
   two different moving numbers **in Yattee's player**, pause and check the
   number holds. Scrub near 6 s (72 at exactly 6.0), resume, hear the burst
   with the yellow band and the following quiet, and observe the end after 95.
   Record media requests, visible frames, audible output and control behavior
   separately. A thumbnail, a timer, or a complete MP4 download alone does not
    establish playback.

On 23G90 PC QEMU, `build/081-yattee-gl-ready-OSMzFc5i/feed/player.png` shows the player open after a normal card tap. The guest contacted the EGL helper and mpv entered its idle state. There were no detail or MP4 requests. The [size guard](https://github.com/yattee/yattee/blob/9c51f24d3f3cb82154a5beb3b55c991f1377cf22/Model/Player/Backends/MPVClient.swift#L301-L340) rejected a 360×203 pt view because `UIScreen.main.bounds` was 0×0. The [player overlay](https://github.com/yattee/yattee/blob/9c51f24d3f3cb82154a5beb3b55c991f1377cf22/Shared/Player/VideoPlayerView.swift#L11-L13) also caches its initial slide distance from that screen's height; [finishing the slide](https://github.com/yattee/yattee/blob/9c51f24d3f3cb82154a5beb3b55c991f1377cf22/Shared/Player/VideoPlayerView.swift#L137-L154) runs the queued playback action. Use a fresh guest process when testing a geometry fix.

## Native zeus: two displayed clock readings (lead only)

With corrected screen geometry and all four standard mpv profile preferences,
the later PC replay `build/081-yattee-mpv-profile-Q4jmgwWl/` received two full
MP4 206 replies and produced 640×360/320×180 uploads, draws and GLES presents.
Its three CPU screenshots all read **session 1, frame 57** with a black player.
The native gate uses that screenshot only for the **Frame Clock 080** title
and **Fixture Channel** below the player. It reads both digits and the band
from an independent composited Android viewport.

```bash
# Integrated checkout: check the phone listener on the host JVM and the visual gate.
t=tests/apps/VideoProbe
python3 -B "$t/test_native.py" "$PWD/build"

# From the lead's successful private GLESProbe on zeus. No installation.
export IOSWINE_GLESPROBE_MANIFEST="$PWD/build/iwgles-eXr8gjVB/device.log"
bash "$t/run-native-zeus.sh" --av   # Same private display and guest PID for video and PCM
# Without --av the runner performs the original video-only check.
```

The entry point prints `build/video-<16 hex>`. It needs the integrated 23G90
loader/kernel/Metal helper builds, `build/gles-plugin/IOSwineGLEngine.bundle`
and `build/gles-helper/gles-helper-android` from the passed native GLESProbe,
the pinned PC reference above, Android
SDK 36 / NDK 28, JDK, FFmpeg, ImageMagick and NumPy. The executable, plist,
DSC UUID, GLES bundle/Android helper hashes and file transfers are checked
before use. `IOSWINE_PROBE_LSK`, `IOSWINE_VISUAL_HELPER`, `IOSWINE_VISUAL_LOADER`
select a comparison build; `IOSWINE_VIDEO_REFERENCE` may relocate the same
hash-checked reference. The private stage reuses the already provisioned,
read-only `/data/local/tmp/ioswine/{Yattee.app,root,dsc,tls_sites.bin,turnip-ad07xx-080.so}`.

For a new engine/helper pair, supply the `device.log` produced by `GLESProbe/run-zeus.sh`
with its adjacent `guest.log` and `helper.log`. The packager checks exit 0, the matching
private Qualcomm/Adreno listener, triangle readback, both GLKView sizes, lifecycle
and PASS. It matches the device hashes of the engine, Android helper and pinned
`Info.plist` against the bytes being packaged. The host retains all three probe logs
under `gles-probe/` and rechecks them against the guest stage receipts. Without a
manifest only the original `iwgles-lsdGL4lf` pair is accepted. `IOSWINE_VIDEO_GLES_BUNDLE`
and `IOSWINE_VIDEO_GLES_HELPER` can point at the same verified bytes in a private build.

Only the namespace setup runs as root, from the checkout's `video-bootstrap.sh`
on trusted stdin. It enables loopback and drops to UID 2000 before opening the
staged workload script. The guest, listener and both GPU helpers run as shell UID 2000 in one new
loopback-only network namespace. The HOME, temporary sysroot overlay and
socket names are fresh. The built-in listener has an eight-entry generated
route table, 128-connection limit, wall deadline, per-connection timeout and
bounded headers. There is no external video, account, Activity, physical
display, screen wake or Android input. The CPU snapshot and CARender outputs
are disabled. In **video-only** mode ISWA points at an unbound private endpoint.
In **`--av`** mode a test-only `SOCK_SEQPACKET` sink accepts only the granted guest
PID and shell UID via `SO_PEERCRED`. It records the actual interleaved S16 or F32
samples, up to 12 seconds or 12 MiB per connection, for up to four connections.
It does not link AAudio, play sound or change volume.

The Yattee process gets `-instancesManifest` and `-countryOfPublicInstances`
plus `-batteryCellularProfile`, `-chargingCellularProfile`,
`-batteryNonCellularProfile` and `-chargingNonCellularProfile`, each set to
`hd1080pMPVProfile`. The private presenter accepts its parent guest PID/UID
once; its fixed taps open Trending and the fixture card. The receiver uses
the existing own-content-only `TabBarDisplay`, grants scanout to that same
PID and waits for each request's fresh gutter mark before saving the 360×800
viewport. Captures **1/2** are before the card tap. **3–24** start only after
the 206 and first luma upload and are taken locally during playback, before
any adb pull. `timeline` records guest/helper log byte positions **before**
each request. These are causal bounds, not claimed per-photo CA frame IDs.

`displayed.json` is written only if **two increasing 00–95 readings in one
mpv load** have both valid glyphs and opposite, correct band states in the
full-width player above the Yattee labels. Both need an authenticated
ImageReader raster and timestamp, new video uploads/draws/presents, and newer
textured CA scenes with matching op20 serial/draw count under the same Turnip
AHB/IWC1 generation. A fresh gutter around old guest content, a teal thumbnail,
a successful download, or a changing but uncomposited GLES drawable cannot pass.
The images named by the two `capture` numbers are `capture-<number>.png`.

`--av` publishes **`av.json`** only when the image checks above **and** the PC
fixture's four 440 Hz/quiet cycles pass in one native PCM session. The receipt
identifies the `.pcm` file, format, channels, rate, peer UID/PID, SHA-256 and
measured sample windows. The run has a 150 s session deadline (160 s outer
deadline). It measures motion and sound from the same process, not A/V sync.
For saved paired runs use `verify_native_av.py` in place of `verify_native.py` below.

On a stop, keep `device.log`, `http.log`, `guest.log`, `gles.log`, `helper.log`,
`display.log`, `control.log`, `binding`, `timeline` and any `capture-*.{meta,png}`
from the printed output directory. In order: check manifest/Trending/detail/206,
mpv `loadfile`/`file-loaded`, Y/UV uploads/`glDrawArrays`/`gliPresentViewES`,
then the CA accepted/declined scene, GPU op20/AHB completion and actual player
pixels. To recheck retained evidence without contacting the device:

```bash
python3 -B tests/apps/VideoProbe/verify_native.py "$out" "${out##*video-}" \
  build/081-yattee-mpv-profile-Q4jmgwWl/feed/clock-a.png
```

### PC audio replay

`build/yattee-av-cob2qiFh/av.json` records actual Yattee playback after the
private procfs and Darwin `MSG_NOSIGNAL` fixes: the same mpv load advanced from
**00** (band on) to **39** (off); guest PID 46 delivered **384,512 stereo frames
at 48 kHz**, with four 440 Hz intervals and four zero-peak quiet windows.

In `build/081-yattee-mpv-profile-Q4jmgwWl/`, two `loadfile` commands each
produced `audio-reconfig`, `file-loaded` and `playback-restart`. The MP4 was
delivered twice. The original sink only reported a session after CLOSE or EOF;
its single `listening` line cannot tell whether there was a socket connection.

Yattee's shipped arm64 executable calls `AudioUnitInitialize` at `0x1011591c4`,
then `AudioUnitGetPropertyInfo` / `AudioUnitGetProperty` at `0x101159200` /
`0x101159270`, both for **property 19, output scope 2, element 0**. Its error
branch logs `unable to retrieve audio unit channel layout` before it reaches
`AudioUnitSetProperty` or `AudioOutputUnitStart`. The [mpv 0.36.0 driver](https://github.com/mpv-player/mpv/blob/v0.36.0/audio/out/ao_audiounit.m)
also reads maximum output channels, sets category/mode/active/preferred output
channels without checking the setters' results, and selects stereo for an
output count ≤2. In 23G90 `AudioSession`, `maximumOutputNumberOfChannels`
(`0x1ae90721c`) uses `SessionCore::GetProperty_DefaultToZero`; the cached
`outputNumberOfChannels` getter (`0x1ae90706c`) refreshes through the same
default-to-zero path. These session properties are separate from RemoteIO.
The original run had an empty layout descriptor; neither a layout error nor
an `AVAudioSession` rejection is established by its guest log. The bridge now
returns a 16-byte stereo output record
in the `88103` reply. After property 19, this driver converts the tag with
`AudioFormatGetPropertyInfo` / `AudioFormatGetProperty`, then sets input-bus-0
properties 8 and 23 locally. It does not query property 14 (maximum frames per
slice); `88103` already supplies that limit at `+0xa0`.

Run the combined PC presenter/PCM check from the integrated checkout:

```bash
# Lead only: one guest, 300 s wall limit (+5 s kill grace).
bash tests/apps/VideoProbe/run-pc-av.sh
```

**083 startup diagnostic.** `build/yattee-av-m8uGp7FR/guest.log` stopped in
UIKit before the presenter HELLO, manifest GET or ISWA OPEN. At `0x196d4a4e8`
the 23G90 `UISApplicationSupportClient` sends `initializeClientWithParameters:completion:`
(crash register `x1`); `pc` and `x17` are both `0x5055dc050`, consistent with
a [block IMP slot](../../../loader/dyld.c) at code-page offset `0x50`.
The cookie QEMU's `linux-user/syscall.c:maybe_do_fake_open` resolves
`/proc/self/maps` before `is_proc_myself` compares the numeric PID. With a
private PID namespace but the outer `/proc`, this falls through to **host**
maps. QEMU represents guest executable pages as host-readable pages;
`libsystem_kernel/src/vm.c:remap_local_impl` preserves the protections read
from maps when copying the trampoline. That explains a possible non-executable
slot. The failed run did not record its mapping permissions.

`bash tests/apps/VideoProbe/run-pc-av.sh --check-namespace` checks the same
namespace setup in five seconds without starting a guest. For the lead's first
comparison, keep the 083 artifacts, including the recorded kernel dylib:

```bash
IOSWINE_PROBE_LSK="$PWD/build/classic-gpu-dCed5vQO/payload/libsystem_kernel.dylib" \
  IOSWINE_VM_BACKING_TRACE=1 bash tests/apps/VideoProbe/run-pc-av.sh
```

Compare `artifacts.sha256` with the original (the private plugin path changes).
If startup still faults, compare the new PC with `dst_out` and `size` in
`[vm-backing] op=mach_vm_remap` records in `guest.log`; a successful 32 KiB
copy alone does not establish execute permission. If the presenter connects,
continue through the existing picture and PCM gates below.

The runner takes the PC QEMU lock, creates a loopback-only namespace and a
fresh home, generates `clock.mp4`, starts the feed, EGL and ISWA helpers, then
taps Trending and the fixture card in the pinned Yattee executable. It uses
the integrated plugin in a private sysroot overlay, the four mpv profiles and
`-mpvEnableLogging YES`. The CPU presenter renders at 360×800 (one pixel per
point) to reduce time spent taking snapshots. User namespaces, the 081 cookie
QEMU (`QEMU` can override), the 23G90 PC runtime, `build/hostpresent`,
`build/gles-helper/gles-helper-host`, the updated GLES bundle, loader and kernel
dylib must already be available. The runner prints its `build/yattee-av-*`
directory. A busy host emulator exits 75.

`av.json` is written only if **both** gates pass in that run:

- Two real presenter PNGs show increasing fixture digits and opposite correct
  band states above the **Frame Clock 080** title and channel. Each PNG's
  embedded ID matches the shot receipt and a successful guest snapshot send.
  Both are in one presenter session and mpv load, with intervening video draws
  and successful drawable publications. The original black 1:57 never qualifies.
- One ISWA connection from the guest's kernel-reported PID delivers all four
  440 Hz bursts separated by quiet. After allowing for startup silence and
  excluding 50 ms transition bins, **every** channel's tone bins must exceed
  0.005 RMS with >90% of power at 440 Hz; quiet bins must peak below 0.001 FS.
  The JSON names the WAV, PCM sample ranges and measured levels. Connections
  are checked separately; an `OPEN`, `AO:` or even a nonempty WAV is insufficient.

On a stop, check `http.log` for the detail GET and full 206, `present.log` for
shot IDs and `guest.log` for `loadfile`, `file-loaded`, Y/UV uploads, draws and
`drawable-present ... seed=... visible_nonblack=... sample_hash=...`.
For `audio.log`, distinguish no connection, OPEN without `first_pcm`, and PCM
without the expected pattern. Check `ao/audiounit`, `AU channel layout` and
`no sound` in `guest.log` and `home/tmp/yattee-*-mpv-log.txt` around each load.
This PC gate measures the app's presenter pixels and output samples; A/V sync
and physical speaker playback are separate checks.

```bash
# Offline: decoded fixture (no app playback), real sink peer and known stale PC run.
python3 -B tests/apps/VideoProbe/test_pc_av.py "$PWD/build"
# Recheck the retained results after a lead run:
python3 -B tests/apps/VideoProbe/verify_pc_av.py "$out" \
  build/081-yattee-mpv-profile-Q4jmgwWl/feed/clock-a.png
```
