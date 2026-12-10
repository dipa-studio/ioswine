# Yattee in a private Android GPU viewport

`build/081-path-overflow-eo2BemIg/Yattee/guest.log:54–58` established that the native 23G90 runtime submitted a 64-layer, 18-draw, 10-texture Yattee Home scene through Turnip **readback** at 1080×2400. This diagnostic renders the untouched `stream.yattee.app` build 174 using the same op20 painter with **AHB scanout**. It reads only a fresh, own-content-only virtual display. It does not measure the physical panel.

## Lead: first Home, then the short sequence

```sh
t=tests/apps/ClassicScroll
bash "$t/run-gpu-zeus.sh" home       # no touches: request and recognize the real Home pixels
bash "$t/run-gpu-zeus.sh" sequence   # Home -> Settings -> Browsing -> scroll up -> reverse
```

The entry point finds the integration checkout by its common Git directory and uses that checkout's `tools/dev.sh`, `build/libsystem_kernel.dylib`, loader and helper. Override `IOSWINE_PROBE_LSK`, `IOSWINE_VISUAL_HELPER` or `IOSWINE_VISUAL_LOADER` with an explicit host file for a comparison. `IOSWINE_PROBE_RENDER_SCALE=3|4` selects 1080×2400 or 1440×3200. `IOSWINE_VISUAL_EVIDENCE` locates the preserved 071 private references if they are outside the integrated `build` directory.

**Native Yattee Home passed:** `build/yattee-d4e70ef4397fd1f3/{home.png,home.json,guest.log,helper.log}`. At @3, a real 1080×2400 AHB with 1088-pixel stride was composed on private display 54. The viewport matched the known Home controls (settings gear, title, **Files**, **Paste**, tab), and the same run had 64 CALayers, 18 draws and 10 textures via the hardware helper with no output readback. This screen had no backdrop. A separate sequence launch (`build/yattee-062e79d02b3439bd/`) hit a libdispatch kevent error before its v1 handshake; no navigation or motion is established by that attempt.

The stage uses shell UID 2000, a fresh 0700 `yattee-<16 hex>` directory and empty home. The executable and Info.plist must match the original Yattee release SHA-256s before launch. It reads the already staged `/data/local/tmp/ioswine/{Yattee.app,root,dsc,tls_sites.bin,turnip-ad07xx-080.so}`, starts its own helper process and uses a loopback-only manifest. It does not install an APK, launch an Activity, change global settings, unlock the device or use display 0. The fixed actions go only through a `private-host` that accepts exactly its parent guest's PID/UID before mapping ISWS; no v1 pixels are read. An explicit one-run grant ties the Java receiver and each allowed action to that PID. A numeric surface frame, an advancing request or a command success is never sufficient to authorize the next action.

## Evidence and stop conditions

The shared `build-private-display.sh` builds the production IWC1 receiver/JNI with the run's private abstract name. `YatteeDisplay.java` creates a 360×808 virtual display backed by **its own ImageReader**, sets both initially hidden layers to the new non-default layer stack before showing them, and calls `PrivateScanout.attach` with the actual guest PID. The 360×800 viewport's parent is black. The eight-pixel gutter is a separate layer whose 32 color cells encode SHA-256(run:PID); it does not cover or paint app content. A capture requires the right gutter, display, increasing ImageReader timestamp, dimensions and request. Each PNG includes **just** the app viewport. The receiver hashes the row-stride-correct RGBA bytes independently; the host decodes the PNG and checks that digest against the tagged receipt.

**Static pages:** `build/yattee-0a70e2c9f10466d5/capture-1.png` was black. Its
timestamp `166767704601485` precedes generation `8753282137081683864`'s first
latch by 47,778,750 ns. PID 15088 then submitted three textured scenes, but
request 2 timed out: the old receiver had already closed any images that arrived
between requests. None of those submissions proves what a later viewport showed.
The receiver now keeps just the newest acquired image and also wakes on a
numbered request. It can publish that image once, with its original timestamp
and RGBA digest, without touching either surface or requiring a new draw.
It closes the held image on replacement, publication, shutdown or the timed
motion grant. An image must not predate the first latch of the single observed
scanout generation. After an action it must be newer than the actual ISWS UP
timestamp; the host also requires a matching guest/helper scene from that
action. Late logs may corroborate an already checked image without counting a
second image. A silent display with no eligible image still times out.

Before sending each action the host requires independent visible landmarks from the existing PC/zeus captures (Home gear/title/buttons/tab; Settings title and distinct rows; Browsing back label, text and switch states) and a newer positive textured op20 guest/helper frame with identical serial and draw count. It verifies hardware backend, correct AHB peer/geometry/stride, current-generation IWC1 completion and no CPU readback. The restored target must report the actual UIKit toolbar/list hit and completed release. The two swipes must move known row labels in opposite directions. A mismatch, timeout, unsupported scene, lost guest or wrong owner cannot authorize another action.

The entry point prints `Evidence: …/build/yattee-<run>`. Successful stages publish `home.png`, `settings.png`, `browsing.png`, `moved.png`, `returned.png` and matching write-once JSON receipts. Each points at the raw numbered PNG/metadata and its digest. `image_timestamp` is an ImageReader timestamp, **not** a SurfaceFlinger presentation time or an exact displayed op20 serial. The scene receipt corroborates the stage and source; there is no guest barcode. On partial success open the last confirmed PNG; unmatched `capture-*.png` are diagnosis only. `visual.log`, `display.log`, `guest.log`, `helper.log`, `control.log`, `artifacts.sha256` and the host artifact hashes are preserved on a controlled failure. The device process tree has an independent 120 s bound. On the coordinator, open each noteworthy actual viewport once with `loupe /absolute/path/to/file.png`.

Host check (software controls, not phone evidence):

```sh
python3 -B "$t/test_gpu_visual.py" "$EVIDENCE_BUILD"
bash "$t/build-display.sh" "$PWD/build/yattee-display-check" yattee-hostcheck
```

The controls use the genuine Home/Settings/Browsing captures and explicitly translated rows; they verify both scroll directions and stop before further input for a wrong/missing screen, wrong watermark/raster, absent scene receipt or a frozen list. The Java/NDK build needs Android SDK/platform 36 and the project's NDK. Neither the host controls nor the prior readback establishes that the phone has displayed Browsing via AHB.
