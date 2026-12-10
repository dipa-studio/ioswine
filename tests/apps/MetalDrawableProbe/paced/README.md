# Paced CAMetalLayer (display-only)

`make metal-drawable-probe` still builds **one** guest. With `IOSWINE_METAL_PACED` unset or `0` it runs the original two 64×64 readable frames and their 4,096-pixel witnesses. `visual` and `timing` instead drive a full-window `CAMetalLayer` at **1080×2400 or 1440×3200 drawable pixels**. The two modes render the same animation; only the independent Android observer changes. The existing [UIKit toolbar and blur workload](../timing/README.md) is separate.

## Private run on zeus (lead)

From the integrated repo with `tools/device.env` selecting `<serial>`, the existing 23G90 sysroot/cache/TLS sites and Turnip library staged as for the [readable probe](../../../../gpu/metal-helper/run-probe-zeus.sh):

```sh
p=tests/apps/MetalDrawableProbe/paced
make metal-drawable-probe
bash "$p/private-zeus.sh" visual 1080x2400
bash "$p/private-zeus.sh" visual 1440x3200
bash "$p/private-zeus.sh" timing 1080x2400
bash "$p/private-zeus.sh" timing 1440x3200
```

Each invocation uses an eight-second guest window and an outer 80-second limit including startup. It reports `tag=…` and the exact host evidence directory, stages through `tools/dev.sh`, and runs the **real guest, plugin, helper and production scanout receiver** under shell UID, on an own-content-only private virtual display. No foreground Activity, screen mirror or display-mode change is needed. The script reuses `build/{ioswine-loader,libsystem_kernel.dylib,metal-helper-android,metal-plugin/IOSwineMetal.bundle}`. For an isolated worktree with the same runtime, set `IOSWINE_METAL_BUILD_DIR=$HOME/ioswine/build`; the guest always comes from the worktree being tested. It compiles only the small guest/test consumer and JNI target, without copying the Apple cache or building Mesa/Rust.

For a **visual** run, use the directory printed by that invocation:

```sh
# OUT and TAG are the exact evidence path and four hex digits printed above.
python3 "$p/verify.py" "$OUT" --mode visual --size 1080x2400 --tag "$TAG"
loupe "$OUT/first.png" "$OUT/middle.png" "$OUT/last.png"
```

The PNGs are 360×800 SurfaceFlinger output from **this reader and display**, scaled 3:1 or 4:1 from the negotiated drawable. `display.log` lists increasing decoded content IDs; duplicate consumer images are counted separately, and gaps remain gaps. The host checks the first/middle/last IDs, their times within the guest window, opaque tile and background bytes, and all four tile edges. It also requires one matching PID/size/stride negotiation, the named Turnip device in both processes, one shader library/PSO, the helper's sampled `draws=1 cpu_readback=false` and IWC1 releases. The receiver's frame numbers belong to its transaction stream; the visual checks recover the guest sequence from pixels independently. On failure retain `device.log`, `guest.log`, `helper.log`, `display.log` and any partial images.

In a **timing** run the private reader only acquires/releases images. It never accesses an image plane or encodes PNGs. Logs report actual command count, skipped producer slots and measured guest start intervals. Neither variant measures physical presentation times.

### Private display refresh A/B (lead)

The optional third argument is `default` (also used when omitted) or `60`. Both use the same API 35+ `VirtualDisplayConfig.Builder`, surface, 360×800 private stack and flags. Only `60` calls `setRequestedRefreshRate(60f)`. `default` leaves the field unset; `getRequestedRefreshRate()` reads back zero. No surface frame-rate vote is issued in either arm. Keep the guest, helper and phone state the same; reverse the order at the second size:

```sh
p=tests/apps/MetalDrawableProbe/paced
bash "$p/private-zeus.sh" timing 1080x2400 default
bash "$p/private-zeus.sh" timing 1080x2400 60
bash "$p/private-zeus.sh" timing 1440x3200 60
bash "$p/private-zeus.sh" timing 1440x3200 default
```

`display.log` records `requested_hz` from the config passed to Android and **that virtual display's** mode ID, mode dimensions, `Display.Mode.getRefreshRate()` and `Display.getRefreshRate()` at start, on a display-change notification and at end. It also reads the **primary logical display's** mode and refresh in the same snapshots, or reports `primary=unavailable`; no surface is attached to display 0. These are Android-reported modes, not physical scan timings. The verifier checks that the requested arm and private display ID match, then reports the values even if Android reports 24 Hz or changes mode.

The verifier prints cadence from the helper's positive, same-generation **latch** timestamps separately from the guest command spans. The helper samples frame 1 and every 120th frame: `(latch[120] − latch[1]) / 119` is a mean over that span, not a distribution of individual intervals. An absent second sample yields “unavailable.” No timestamps from different clocks are subtracted; neither a `present_fence=true` flag nor a nominal mode rate is a presentation timestamp. The guest takes three additional Mach clock samples per command in both arms. After the run it reports totals for acquisition, encode/present, time inside `[cmd commit]`, and the remainder after commit (wait/status/cleanup). The verifier reconciles their sum with all measured command spans. A long synchronous commit includes possible IWC1 credit wait, IPC and GPU work; it doesn't isolate any single cause.

The [Android API documentation](https://developer.android.com/reference/android/hardware/display/VirtualDisplayConfig.Builder#setRequestedRefreshRate(float)) describes default and rounding relative to physical refresh. If a 60 Hz request, or even a reported 60 Hz mode, still gives ~41.7 ms between latches, report those **separate observations**. Without a same-run physical-display measurement or internal compositor/driver timing, this does not identify a HAL or panel cap. A cadence change confined to the requested arm is evidence for the virtual-display configuration on that run. An app's `Surface.setFrameRate` or the [instrumented presenter's vote on its own scanout layer](../../../../android/surface/src/server/scanout_timing.c) is a separate experiment: the latter is opt-in, physical-only and not linked into this receiver. A vote on the stationary parent is not a vote on the moving child.

### Optional helper queue profile

For an A/B that keeps the virtual refresh request fixed, set `IOSWINE_SCANOUT_PROFILE=0` (default) or `1` on `private-zeus.sh`. For example, `IOSWINE_SCANOUT_PROFILE=1 bash tests/apps/MetalDrawableProbe/paced/private-zeus.sh timing 1080x2400 60`. Only the helper receives the switch. It writes one `AHB_QUEUE` line per 64 successful submissions plus a partial line on drain or normal session drop. A forcibly killed helper can lose the last partial window. The script reports mean/median/p95 from all recorded IDs except the first (no prior transaction). Use `python3 tests/apps/MetalDrawableProbe/paced/queue_profile.py "$OUT/helper.log"` to repeat that report.

Each row carries the negotiated IWC1 generation (in the line header), submitted ID, previously pending ID, renderer path (`M` Metal / `L` layers), readback flag, and helper-monotonic microseconds. `entry` is relative to this profile's origin; `credit` includes receiving/validating the previous COMPLETE; `record_submit` includes slot preparation, Vulkan command recording/submission and sync-file export; `send` includes the IWC1 FRAME and native-handle send; `gpu_wait` is the remaining current submission fence wait **after** sending. GPU execution can overlap those host calls, so `gpu_wait` is not GPU duration. `interval` is entry-to-entry and `gap` is the previous observed GPU completion to this entry, including caller/IPC time. Compare phases with each other on the same clock; correlate with the receiver by generation and frame ID, not by subtracting different clocks. Compare `0`/`1` latch spans separately for instrumentation perturbation. These rows do not establish physical FPS.

### Negotiated transaction-credit experiment

With the matching two-credit receiver, build it with `SURFACE_SCANOUT_TWO_CREDITS=1` in **both** arms. Set `IOSWINE_SCANOUT_CREDITS=1` (default) or `2` for the helper. `HELLO.value=0x104` requests the private two-credit flag; `READY.value=0x104` grants it, `READY.value=4` grants one. Only a well-formed `DECLINED` on the first offer allows a fresh-socket retry of legacy `HELLO.value=4`. Unexpected replies, a lost generation or invalid FD ownership never grant credit. The A/B script requires the actual negotiated pool to match the requested arm, so a fallback to one cannot pass as two. One credit uses two distinct AHBs; two credits use three. The credit limit counts IWC1 transactions, not guest commands or physical presents.

Only a COMPLETE naming the submitted ID, its exact predecessor and the same generation releases that predecessor's slot. The sender can buffer one out-of-order COMPLETE **with its owned FDs** and retires in submission order; no slot is reused based on callback arrival alone. A valid release FD is imported as a temporary SYNC_FD wait; without a release FD the acknowledged predecessor is already available. DRAIN waits for outstanding FRAME callbacks (at most two) before requesting the last release; an individual peer receive is bounded to two seconds. Errors discard that generation's pool. Presentation and shader/marker order still follow the source command stream and a Metal command still waits for its own Vulkan submission fence. `prev` in the helper profile means the credit retired at entry: `max(0,frame−credits)`. Measure actual SurfaceFlinger overlap with the receiver phase analyzer's `--credits` argument.

```sh
p=tests/apps/MetalDrawableProbe/paced
export SURFACE_SCANOUT_TWO_CREDITS=1 SURFACE_SCANOUT_PHASES=1 IOSWINE_SCANOUT_PROFILE=1
for c in 1 2; do IOSWINE_SCANOUT_CREDITS=$c bash "$p/private-zeus.sh" timing 1080x2400 60; done
for c in 2 1; do IOSWINE_SCANOUT_CREDITS=$c bash "$p/private-zeus.sh" timing 1440x3200 60; done
```

Existing one-credit control: `build/081-combined-phases-KeI9LViP/{1080x2400,1440x3200}-{helper,receiver}.log`. At 1080×2400 it recorded 462 commands/8 s, credit wait mean/p95 3.233/10.587 ms, and current GPU fence wait 1.256/1.871 ms. At 1440×3200 it recorded 442 commands/8 s, credit wait 4.667/12.897 ms, fence wait 2.066/2.715 ms, and preceding fence completion to next entry 10.328/16.728 ms. On the 1440 receiver, apply→ACK mean was 15.642 ms, and inter-latch mean/p95 18.020/25.212 ms. These private-display observations motivate a tail-latency experiment; they do not establish physical FPS. Keep the same binaries, scene, refresh request, layer vote and instrumentation in both arms.

### Measured baseline on zeus, 2026-12-06

The four original default-request runs below used the same guest/helper/Turnip binaries and eight-second window. Each completed **193 Metal commands**, skipped **287 of 480 producer slots**, and logged one PSO draw with `cpu_readback=false` at both sampled submissions. Each visual run decoded **192 distinct** private images, zero repeated, including the final ID 193. The 360×800 PNGs passed the pixel check at both sizes. The old `display.log` contains neither mode nor reported refresh.

| Drawable / observer | Evidence under `build/081-metal-paced-…` | Latch span 1→120 (s) | Mean latch interval (ms) | Median guest completion-to-completion (ms) | Median acquisition through completion / gap until next begin (ms) |
|---|---|---:|---:|---:|---:|
| 1080×2400 visual | `yOqgNhLV` | 4.959729 | 41.678 | 41.536 | 32.529 / 9.387 |
| 1440×3200 visual | `mH6bNzA4` | 4.959767 | 41.679 | 41.479 | 32.014 / 10.012 |
| 1080×2400 timing | `B5EI062G` | 4.961358 | 41.692 | 41.658 | 32.234 / 8.716 |
| 1440×3200 timing | `8AQmkFG6` | 4.960097 | 41.681 | 41.566 | 32.635 / 9.486 |

In both timing runs, **all 287 skipped slot boundaries fell between guest `begin_ns` and `complete_ns`**. The visual results were 286/287 and 287/287 respectively. That localizes the lost opportunities to the single-in-flight command path, which includes drawable acquisition, encoding, transport, synchronization and GPU work. It does not measure shader execution time. The helper retires the preceding IWC1 COMPLETE before rendering the next AHB; the receiver admits one pending transaction; and the guest waits for its Metal command to complete. Those rules propagate backpressure, but none sets a literal 24 Hz limit. Neither allocation size nor PNG extraction separated the four latch means. The previously observed **idle physical** rate of 24 Hz was a different observation; it was not recorded alongside these private latches. There is no SDL path in this fixture.

## What changes on every drawable

The guest uses `MTLCreateSystemDefaultDevice`, one queue, the existing MSL vertex/fragment functions and one render PSO and pass descriptor for the run. Each callback gets `nextDrawable`, checks the layer, device, BGRA8 format, dimensions and `MTLTexture.isFramebufferOnly`, clears the color attachment, and **draws** a scissored triangle with `drawPrimitives:`. `presentDrawable:`, `commit`, `waitUntilCompleted`, public `status` and `error` are checked for that command before another is submitted. Nothing maps the drawable or blits it to a shared buffer. Only short constant vertex/tint bindings cross from the app; pixels come from the GPU.

The bright tile carries the fresh run tag in RGB, advances one cell every command and reverses across four rows. Its position gives eight sequence bits; the background independently encodes the high twelve, with four overlapping bits. The combination is unique for all 36,000 possible commands in ten minutes. A frozen drawable, a cycling 256-frame animation, stale run colors, resized target, or a clear-only render cannot stand in for the sequence.

The private receiver supplies no iOS display-link clock; an absolute **60-slot/second monotonic grid** drives one main-run-loop callback at a time using the same public delayed selector as the readable probe. There is at most one command in flight. `mach_absolute_time` and its measured timebase determine the next future deadline. Late slots are skipped; there are no catch-up bursts or inferred frames. `begin_ns` is guest time just before drawable acquisition, `complete_ns` is guest time after return from Metal completion. The guest saves these observations in bounded memory and prints the ordered records after the window, including the final public status of every command. First-use drawable/scanout costs are included. No threshold turns these timestamps into a display FPS pass.

## Later authorized 60 s / 600 s producer runs

Use the same guest bundle on a separately authorized, configured whole-window scanout stage. In the **guest's launch environment** set the following, changing `IOSWINE_METAL_SECONDS` to `60` or `600` and `IOSWINE_METAL_SIZE` to either supported size:

```sh
export IOSWINE_METAL_PACED=timing IOSWINE_METAL_SIZE=1440x3200 IOSWINE_METAL_SECONDS=600
export IOSWINE_METAL_TAG="$TAG"  # fresh, exactly four lowercase hex digits
export FEATUREFLAGS_DISABLED=SwiftUI/Solarium IOSWINE_LIQUID_GLASS=0
unset FEATUREFLAGS_ENABLED
export IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_METAL_SCANOUT=1
```

Use the corresponding helper, presenter UID, serial, owning display and authorized v1 control connection from that stage; the two private socket names and shell UID used by `private-zeus.sh` are for its own receiver. Budget a watchdog outside the window for startup, a blocked driver and final logging. Once the guest prints `MetalPaced: end`, retain the fresh logs as `guest.log` and `helper.log` in `OUT`. To check the producer without supplying display evidence:

```sh
python3 "$p/verify.py" "$OUT" --commands-only --mode timing --size 1440x3200 --seconds 600 --tag "$TAG"
```

This checks command and scanout evidence only. A physical result needs independent presentation timing for that actual display/layer. Neither a Metal completion, a latched private buffer nor this rectangle workload establishes physical FPS or classic UIKit blur.

**Native `zeus`, private virtual display:** Both full-size, display-only workloads produced independently identifiable moving images without full-frame readback (`build/081-metal-paced-yOqgNhLV/` at 1080×2400, `build/081-metal-paced-mH6bNzA4/` at 1440×3200). For both sizes the separate eight-second, no-image-read trial completed 193 commands and skipped 287 of 480 nominal slots. In the default-versus-explicit-60-Hz comparison (`build/081-refresh-private-ZfaTdIQ6/`) the virtual display reported 60 Hz in all four cases. The **mean latch interval** over 119 intervals was **41.666–41.681 ms**. At 1440×3200 with an explicit 60 Hz request the guest start interval was 52.5 ms at p95. The 1080 and 1440 explicit-request runs simultaneously reported 120 Hz for the primary display's Android mode. Neither nominal rate measures presentation on the physical panel.

**Later single-credit phase profile** (`build/081-combined-phases-KeI9LViP/`): both private displays requested and reported 60 Hz. The earlier ~41.7 ms latch cadence did not recur. The table uses the full receiver latch series and the helper's matched submissions from frame 2 onward; each timing pair is **mean / p95, milliseconds**.

| Drawable | Guest commands / 480 slots in 8 s | Consecutive SF latches | Prior GPU completion observed → next helper entry | Helper wait for prior COMPLETE |
|---|---:|---:|---:|---:|
| 1080×2400 | 462 (18 skipped) | 17.282 / 25.021 | 11.873 / 15.616 | 3.233 / 10.587 |
| 1440×3200 | 442 (38 skipped) | 18.020 / 25.212 | 10.328 / 16.728 | 4.667 / 12.897 |

At both sizes the helper spent more time on average **between observing GPU completion and receiving the next submission** than explicitly waiting for the previous COMPLETE. That gap includes the guest's deliberate wait for its next scheduled slot and caller/IPC overhead. It is not all avoidable; the separate COMPLETE wait can still be substantial. These runs do not establish why the earlier latch cadence differed or how much a second credit would recover. The receiver acknowledged every submitted frame, but the timing reader did not inspect image content. These are command and compositor timings, not a count of distinct physical presentations or a pass of the 60-slot target.

## Host checks

```sh
make metal-drawable-probe
llvm-nm -um build/tests/apps/MetalDrawableProbe.app/MetalDrawableProbe
llvm-objdump --macho --chained-fixups build/tests/apps/MetalDrawableProbe.app/MetalDrawableProbe
p=tests/apps/MetalDrawableProbe/paced
bash "$p/build-private.sh" "$PWD/build/paced-host" paced-host-081
TMPDIR="$PWD/build" python3 "$p/test_paced.py"
```

The host controls generate synthetic logs and PNGs, exercise both sizes and the 8/60/600-second windows, including sequence 36,000, and reject duplicates, wrong content/geometry/tag, readback, missing/failed commands and inconsistent helper releases. They do not run the iOS app or the phone.
