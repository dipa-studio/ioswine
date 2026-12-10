# ClassicToolbarProbe: bind op20 content to its completed AHB

[`src/scene_identity.rs`](src/scene_identity.rs) decodes the 20 visible sync/data cells and verifies the moving stripe phase, stationary bar, label backing and live foreground draw in paint order. On the 360×800-point 23G90 fixture, the light toolbar uses `gaussianBlur(30 pt)` then `colorSaturate(1.8)`: op20 kind 4, with sigma 90 at 3× or 120 at 4×. `_UILabelLayer` draws a left-aligned image clipped to the 43.2×56-point label. The legacy 1× backing was 43×56 texels; the private 083 runs produced 130×168 at 3× and 173×224 at 4×. The check pairs the **actual uploaded extent** with its physical destination and exact parent clip; it does not demand that backing density equal output scale. The wire order is stripes, filter, 30%-alpha white **toolbar** tint, label texture, barcode. There is no separate opaque white **label** rectangle. A plain Gaussian, another saturation value, a stretched image, obscuring draws or unsupported viewport mapping yield no marker.

The helper arms `ClassicRun::from_env(&gpu.identity, peer_ready_generation)` when it opens the controlled fixture's authenticated IWC1 connection. Give the fixture and its dedicated helper the same fresh `IOSWINE_TIMING_RUN` (`[A-Za-z0-9-]{1,16}`), private socket and fresh logs. The tag is launch provenance: op20 does not carry a run name. The gate is dropped on revoke/disconnect; use a new tag for a new run. Leave the helper token unset for ordinary apps.

`Peer::frame` carries the exact generation, FRAME id, buffer size, source crop and destination it serialized, and the canvas from READY. [`Output::layers`](src/gpu/scanout.rs) checks the original op20 bytes **only after** the handle send and the writing slot's Vulkan fence wait both succeed. A recognized foreground draw must use the live session's image handle and view after the backdrop, with the source extent stored on successful `IW_TEXTURE` upload. The destination rectangle or allocation byte count alone cannot establish the source dimensions.

Neither readback nor a software/headless control supplies this completion. The marker identifies content rendered into the submitted AHB; the [`E`/blur pixel check and physical FrameTimeline measurements](../../tests/apps/MetalDrawableProbe/timing/README.md) remain independent. A live label texture draw alone cannot establish its ink or sharpness. The host regression includes one original 3,220-byte **readback** op20 body from this owned fixture (no texture bytes); the unchanged body must never receive a marker. Its command fingerprint `0342f1ebd8b0266c` also occurs in `build/081-metal-drawable-NENj3yex/helper.log`. The fingerprint is only a diagnostic cross-check, never a content ID or evidence of presentation.

Host-only wire regression (no device or Vulkan dependency):

```sh
mkdir -p build
rustc --edition=2021 --test gpu/metal-helper/src/scene_identity.rs -o build/classic-scene-id-test
build/classic-scene-id-test
```
