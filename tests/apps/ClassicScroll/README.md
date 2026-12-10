# Scroll Yattee's real Browsing list

**Screen:** unmodified Yattee 1.5.1 (174), `stream.yattee.app`, English, light classic appearance, Home → Settings → Browsing. No account, video, subscription, saved settings or feed is needed. The private recipe uses an empty home and a loopback-only instance manifest. The subject is the real SwiftUI collection moving under its ordinary navigation bar.

The same 360×800 pt layout is visible in the PC `build/071-yattee/pc-after/shot-2.png` (720×1600, session 1 frame 219), native `build/071-yattee/after-release/1-browsing.png` (1:109), and native `build/081-yattee-switch-3LJG5NXZ/before.png` (1:66). The last run's `guest.log:196–206` identifies a `SwiftUI.ListCollectionViewCell` and its collection pan; lines 275–276 report four backdrops in the CPU `plain` mode. Lines 288–294 show why not to press the right side: `(303,253)` hit a `UISwitch`. These receipts establish the layout and hit classes, **not** scrolling rate or GPU blur. The earlier navigation replay visited all seven destinations and reopened Browsing on PC and zeus.

At the top of the sheet `(76,500)` pt is on the **label** side of “Show channel avatars in videos lists”. The adapter checks the live bundle/build, window geometry, top and back navigation items, top scroll offset, available content, actual hit cell and its switch before pressing. It also checks the view of the delivered touch. One finger moves to `y=300` in 1 s, then between `300` and `410` pt in one-second strokes at constant speed. Keeping contact through reversal avoids edge bounce, tap delay and repeated flings. Positions are based on elapsed time; a late callback cannot burst through a backlog. During motion the adapter samples the **actual** touch position, pan recognizer and `contentOffset`. After release it verifies that the same Browsing item remains, there are no selected rows, the contact ended, and the original cell's switch is unchanged.

## Build and host controls

```sh
t=tests/apps/ClassicScroll
make -f Makefile -f "$t/scroll.mk" classic-scroll build/classic-scroll/private-host build/classic-scroll/private-host-android
bash tools/check_lsk.sh build/classic-scroll/scroll.dylib
python3 -B "$t/test_scroll.py" "$EVIDENCE_BUILD" --trace-processor "$TRACE_PROCESSOR"
```

`EVIDENCE_BUILD` is the original `ioswine/build` containing the captures above. Requirements: ImageMagick 7, Python + NumPy, and Perfetto `trace_processor_shell`. The host test exchanges real ISWS HELLO/memfd, TOUCH, PRESENT, FRAME_DONE and tagged PNGs with the compiled headless presenter. A software client responds to the two measured taps with the recorded Home, Settings and Browsing views. Synthetic translations of the real rows exercise the visual check; the actual zeus switch-on and Player screenshots fail it. Frozen pictures with advancing frame numbers, two-picture replay, the wrong peer, missed stroke samples, a stuck edge, navigated/selected rows and an inactive recognizer are negative controls. The shared timing test's generated Perfetto trace exercises a 60 s join, wrong GPU content and repeated submitted content; 60 s and 600 s workload windows are checked. These are host controls, not new iOS or phone results.

## Private PC replay (lead)

The controller arms an **already running** guest. `stage.sh create` and `private.sh` are an optional way to prepare that instance. Work in the project runtime's normal staging environment with absolute `IOSWINE_DSC`, `IOSWINE_SYSROOT`, `IOSWINE_TLS`, pinned loader and original Yattee executable. Use a new run ID and an owner with access to `/data/local/tmp/ioswine` on that PC.

```sh
R=$(python3 -c 'import secrets; print(secrets.token_hex(8))'); S=/data/local/tmp/ioswine/scroll-$R
N=60; t="$PWD/tests/apps/ClassicScroll"; E="$EVIDENCE_BUILD"
sh "$t/stage.sh" create "$R" private "$N"
export IOSWINE_LSK="$PWD/build/classic-scroll/scroll.dylib"
# Supply QEMU, LOADER and YATTEE from the existing private runtime stage (all absolute).
timeout -k 5 $((N+230)) sh "$t/private.sh" "$R" "$PWD/build/classic-scroll/private-host" \
    "$QEMU" "$LOADER" "$YATTEE" &
```

Wait for the staged guest's `IWSCROLL/<run>/ready/<pid>/private/60`, its first normal screen, and one authenticated hostpresent HELLO. For this 1440×3200 headless presenter only, `prepare.py` verifies the Home gear/buttons and Settings rows against fixed real references **before each tap**, or attaches directly at Browsing. An unknown screen times out without further inputs.

```sh
PID=$(awk -F/ -v r="$R" '$1=="IWSCROLL" && $2==r && $3=="ready" {print $4}' "$S/guest.log")
python3 -B "$t/prepare.py" "$R" "$PID" "$E"
sh "$t/stage.sh" pictures "$R" private "$N" "$PID" & painter=$!
timeout 12 sh -c 'until [ -s "$1" ]; do sleep 0.1; done' _ "$S/pictures/before.png" && \
    sh "$t/stage.sh" grant "$R" private "$N" "$PID"
wait "$painter"
python3 -B "$t/pixels.py" "$E/071-yattee/pc-after/shot-2.png" "$S/pictures"
# After IWSCROLL/.../end, while still using this stage's guest.log:
python3 -B "$t/verify.py" "$S/guest.log" --run "$R" --scope private --seconds "$N"
```

The private presenter reuses `tools/hostpresent`, with one additional peer check **before** reading any HELLO or mapping a memfd: the peer must be its still-living parent PID and UID; a second connection cannot replace it. `private.sh` execs the test guest as that parent. Only the guest's own BGRA viewport can become a PNG. The visual pass checks the stationary Settings back label, four multiline row labels translating together, visible switch states, intermediate positions and reversals. It saves at most 21 viewport PNGs in this diagnostic; do not run it during physical timing. The ordinary Android presenter has no equivalent FIFO. `pictures` and `prepare.py` refuse the physical scope.

## Sustained private GPU timing on zeus (lead)

Use the signed Yattee 174 and phone prerequisites from the [private visual setup](gpu-visual.md).
From the integrated checkout, use the matching instrumented guest and helper. With the pinned
helper dependencies already staged, their build commands are:

```sh
export JOBS=1 CARGO_BUILD_JOBS=1 HOST_CLANG=/usr/bin/clang CC=/usr/bin/clang JAVA_TOOL_OPTIONS=-Xmx384m
t=tests/apps/ClassicScroll
make -j1 -f Makefile -f "$t/scroll.mk" classic-scroll
bash tools/check_lsk.sh build/classic-scroll/scroll.dylib
IOSWINE_BUILD_YATTEE_REVISIONS=1 CARGO_NET_OFFLINE=true bash gpu/metal-helper/build.sh --android
```

With `TRACE_PROCESSOR` pointing to the existing host `trace_processor_shell`:

```sh
IOSWINE_PROBE_RENDER_SCALE=3 bash tests/apps/ClassicScroll/run-gpu-zeus.sh timing 60
```

Use scale `4` for 1440×3200 or `timing 600` for a 10-minute window. Each command creates
one fresh `scroll-<run>` stage. The private virtual display has a full-resolution app viewport
(1080×2400 at scale 3) plus an eight-pixel setup watermark gutter. Before touching anything,
the visual controller checks the actually composited guest viewport. It sends at most two taps
to the authenticated guest: Home → Settings → Browsing. At Browsing it stops requesting PNGs
and grants the existing guest-side collection gesture. The helper must negotiate three buffers
and two transaction credits. The gesture runs for the selected duration plus 20 s of guards.

`build/scroll-<run>/private-timing.json` reports changed visible row content per second,
per-second minimum, p95 interval and same-content presentations on the **private virtual display**.
Only matched guest/GPU row fingerprints joined to the receiver's actual SurfaceFrame and SF
DisplayFrame count. A dropped or untagged submission never earns a change. The previous
*verified composite's* fingerprint is used for comparison, even if an intervening submission differed.
Missing identity, a frozen or short repeating row sequence, an incomplete motion window, or
an unavailable trace leaves the run inconclusive. The setup PNGs, gesture samples and AHB
completion timestamps are not timing sources. This path grants no physical display access.

```sh
python3 -B tests/apps/ClassicScroll/private_timing.py analyze "$PWD/build/scroll-$RUN"
```

`python3 -B tests/apps/ClassicScroll/test_private_timing.py` uses `TRACE_PROCESSOR`
and a host-generated Perfetto trace to check holds, dropped submissions, frozen
rows, missing identities, wrong owners and non-private scope without a phone.

## Physical target and permission (lead)

Use the **test** `scroll.dylib` built against the integrated GPU/scene candidate; it links the ordinary input implementation plus this opt-in guest adapter. There is no change to the shipped presenter, launch script, IPA or installed guest library. The stage needs a Yattee guest, a real classic scene producer/helper and the physical presenter with per-buffer timing markers. Obtain the normal foreground test window and permission for the requested physical run first. The adapter never opens Android's input manager, a touch device, the keyguard, another app, or a display capture service.

1. Through `tools/dev.sh`, stage `stage.sh` and the private dylib under a fresh name in `/data/local/tmp/ioswine`. For example, set `B=/data/local/tmp/ioswine`, `F=scroll-stage-$R.sh`, then `tools/dev.sh push "$t/stage.sh" "$F"`. As the **same UID as the test guest**, `tools/dev.sh root "su $TEST_UID sh $B/$F create $R physical $N"`. For an owner-only destination, `tools/dev.sh push build/classic-scroll/scroll.dylib "scroll-lib-$R.dylib"` then `tools/dev.sh root "cp $B/scroll-lib-$R.dylib $S/scroll.dylib && chown $TEST_UID $S/scroll.dylib && chmod 400 $S/scroll.dylib"`. Read-only runtime resources may be shared; the created home, tmp, shared resources and logs must stay in this fresh 0700 stage. A reused stage is refused.
2. Source `$S/workload.env` in the private guest launch. Select `$S/scroll.dylib` as `IOSWINE_LSK`, direct guest output to `$S/guest.log`, keep `IOSWINE_SNAPSHOT=0`, `IOSWINE_CARENDER=0`, and supply `-instancesManifest http://127.0.0.1:9/no-instances`. Use the intended integrated CA layer/scanout route and target resolution. Its **real v1 HELLO** must connect the same guest PID to the owning physical presenter; it need not submit v1 CPU frames. Use the already-visible guest's ordinary Home → Settings → Browsing controls; if that screen cannot be established, do not grant. The test does not start or raise a phone Activity, wake/unlock it, or change the display mode.
3. From the fresh ready receipt get the **guest PID**. Once on Browsing, arm only this run using `tools/dev.sh root "su $TEST_UID sh $B/$F grant $R physical $N $GUEST_PID"`. The guest checks role, run, home, UID, 0700 grant directory, PID, duration, bundle and screen. It consumes the grant once. `revoke` with exactly the same arguments removes the grant. Focus loss, new input, changed viewport, session loss or a missing grant stops new motion. The grant wait expires after 180 s. The gesture lasts **N+20 seconds** including warmup and trace guards. Give the enclosing test process a finite timeout as in the PC example.
4. Once the collection-hit receipt appears, start the existing recorder promptly. The **presenter PID** is the SurfaceFrame owner, not the guest. `LAYER` is the exact named layer containing this run's random IWC1 generation.

   ```sh
   timing=tests/apps/MetalDrawableProbe/timing
   python3 "$timing/record.py" "build/timing-$R" --run "$R" --scope physical --display-id 0 \
       --pid "$PRESENTER_PID" --layer "$LAYER" --size "$SIZE" --seconds "$N"
   # After the post-UP check, pull only this test's guest/helper logs using tools/dev.sh.
   python3 -B "$t/physical.py" "build/timing-$R" --guest "$LOGDIR/guest.log" --gpu "$LOGDIR/helper.log" \
       --trace-processor "$TRACE_PROCESSOR"
   ```

5. Use fresh IDs for **60 s at 1080×2400**, **60 s at 1440×3200**, and **600 s** at the selected soak resolution (use native for the full-load check). Keep `record.json`, guards, trace, workload output and original logs. The report separates the v1 canvas, actual presenter window/destination, and negotiated AHB size/stride. The 60 Hz physical panel, exact window and 59 distinct frames/s in **every second**, p95 ≤18 ms and <1% missed refreshes come from the [existing timing analyzer](../MetalDrawableProbe/timing/README.md), never from input timestamps, scroll offsets or PNG count.

**Real scene identity is a prerequisite.** Use the stage-only [visible-row revision gate](revision.md) for `IWSCENE/<run>/<seq>/<content>` and `IWGPU/<run>/<generation>/<frame>/<seq>/<content>`. The analyzer compares the two original fingerprints before adapting them to ordered revisions; adjacent holds retain the same revision. Missing source/helper identities, wrong PID/layer, CPU fallback or an incomplete recording are inconclusive. Keep the independent [classic blur visual evidence](../MetalDrawableProbe/timing/README.md#independent-visual-run) as well.
