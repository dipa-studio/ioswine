# ModalProbe

`make modalprobe-app` builds `build/tests/apps/ModalProbe.app` (bundle ID
`org.ioswine.fixture.modalprobe`), a UIKit fixture for button-triggered animated
modal presentation and dismissal.

- Top half (blue, **Present sheet**): `presentViewController:animated:YES` of a
  `UIModalPresentationPageSheet` controller (orange).
- Bottom half (black, **Present full screen**): the same with
  `UIModalPresentationFullScreen` (purple).
- The presented controller is one button; tapping it calls
  `dismissViewControllerAnimated:YES`. It carries a white card (shadow,
  rounded clipped inset with a blur) that springs from a 0.5×1 scale for 1.2 s
  right after the present starts. In flight the card can be drawn neither
  natively (elliptical corners) nor by the CPU raster (backdrop), so only the
  card may fall back to committed values (`submodel=elliptical-corner`); the
  sheet must keep sliding. `IOSWINE_CA_POSE_RETRY=0` shows the old behaviour:
  `model=elliptical-corner` and a sheet that jumps to its end position.

Each call and completion logs `ModalProbe: <what> t_ms=... dt_ms=...`. The
completion of an animated UIKit transition arrives 0.3–0.6 s after the call;
`anims=1` is `+[UIView areAnimationsEnabled]`.

## Pass criteria

The transition must be visible in the presented frames, not only in the log:
between the frame before the tap and the settled frame there must be
intermediate frames with the sheet (or full-screen controller) part way up
(present) or part way down (dismiss), and for the sheet a recessed, shrinking
base screen. At 60 fps that is about 20–30 distinct frames per transition on
the phone; under QEMU fewer, but more than one.

## Host QEMU (CA layer mode, readback)

`tests/apps/ModalProbe/qemu-layers.sh` runs the app (or any `APP=`) in CA layer
mode with `build/metal-helper-host` doing readback, and writes every accepted
frame to `OUT/rb/` plus `OUT/contact.png`. Taps are hostpresent surface pixels
(1440×3200): sheet `720 800`, full screen `720 2400`, dismiss `720 1600`.
`IOSWINE_ANIM_TRACE=1` adds `[anim-trace]` lines with each in-flight
`CAAnimation` (key path, begin time, age, duration) per tick.

For a light-mode run where the **first tap opens the sheet and the second
closes it**, check the moving edge directly from the saved frames:

```sh
timeout 30 python3 tools/sheet_motion.py build/modal-run ModalProbe present
timeout 30 python3 tools/sheet_motion.py build/modal-run ModalProbe dismiss
```

Start each capture in a fresh output directory. The checker also supports the
OpenCode 1.0.2 New Server sheet (`OpenCode` in place of `ModalProbe`). It prints
the measured edge position and intermediate frame filenames. Exit 0 = motion
observed, 1 = wrong endpoints, snap or model fallback, 2 = incomplete evidence.
It does not measure phone display timing or check full-screen transitions.
