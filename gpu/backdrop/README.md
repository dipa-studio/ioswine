# Classic UIKit backdrop compositor

`ioswine-backdrop` records Vulkan commands into a caller's graphics + compute command buffer. It is for ordinary `UIVisualEffectView` chrome in classic mode (`FEATUREFLAGS_DISABLED=SwiftUI/Solarium`).

## Producer contract

1. Paint lower layers into the scene, in normal back-to-front order. End the current render pass **at** the backdrop. The input is the accumulated scene at that point (including earlier effects and any intervening draws), never the final window snapshot. Record `Binding::record`, then draw the effect's foreground and subsequent siblings. Repeat at each effect, even for overlapping bars.
2. `Layer.bounds` is `[left, top, right, bottom]` in physical target pixels, fractional values allowed; `clip` is an integer, half-open inherited screen-space scissor. Origin is top left, Y increases down. Apply window/scroll offsets, point-to-pixel scale and the rectangular ancestor clips before calling. `corner_radius` and Gaussian `sigma` are also in physical pixels. An axis-aligned rounded rectangle masks **output**, not the source samples. `tint` is already premultiplied RGBA (light/dark chosen by the producer); `opacity` is the layer opacity.
3. Plan the effect with `Plan::new`. A full scene image is sufficient. For a separately captured texture, `Plan::source_rect()` gives the required **screen-space, half-open** crop, including the convolution/upsampling halo, snapped to the downsampling grid and intersected with the actual canvas. A wider crop is fine. In `Texture.area`, give the screen rect represented by the entire supplied view, with no stretching, padding or Y flip. A crop limited to `Layer.bounds`/`clip` loses content around its edges and is rejected when it omits any of the required halo. Scene edges extend by clamping the last texel.
4. The scene is an ordinary single-sample, color-aspect, mip-0, layer-0 Vulkan 2D image/view with `SAMPLED` usage and linear filtering, containing premultiplied pixels. The target is a `COLOR_ATTACHMENT` image/view in a blendable format chosen at renderer creation. Prefer the **same** image with both uses; it is sampled only before the output pass. A separate target (e.g. an imported drawable) must already contain the underlying scene at 1:1 scale. Outside the effect it stays intact; fractional coverage also needs the correct underlying target pixels. Source and target must express colors in the same compositing space.
5. Bind once per image pair/in-flight slot; allocate scratch for the largest `Plan::work_extent()` it will use. Reuse for other positions, sizes and tints within that capacity. Supply current image layouts and producer stage/access masks. Handles, bindings and pipelines must live until submission retires. Use a same-family graphics+compute queue; acquire imported images/fences before recording and release/transition for presentation after the final foreground. This interface neither submits nor waits. No new helper wire opcode is needed.

### Integration into the Vulkan renderer

The [Metal helper](../metal-helper/src/gpu/scene.rs) uses `ioswine-backdrop` through `ash` 0.38. Build-time SPIR-V compilation uses the project's pinned r28c `glslc` and `spirv-val`. The library itself requires no shader compiler, dynamic loading or Metal translation at runtime. The original library, probe fixture, GLSL and embedded shader outputs are MIT; the optional probe executable also includes the project's GPL-2.0-or-later driver/HAL loader.

```rust
// Setup: same vkDevice as the accumulated color image and drawable.
let renderer = Renderer::new(device, physical_memory_properties, target_format)?;
let binding = Binding::new(&renderer, scene_texture, drawable_texture, max_work_extent)?;

// Paint order: after recording the lower draw calls in cmd and ending that render pass.
if let Some(plan) = Plan::new(drawable_texture.area.extent, layer)? {
    binding.record(cmd, &plan, current_scene_state, current_drawable_state)?;
    // Resume drawing subsequent layers. The target now has State::color(). Insert
    // a color -> color dependency (or an equivalent render-pass dependency) before LOAD.
}
```

`Renderer::new`, `Binding::new` and `record` are unsafe Vulkan calls. A successful record always leaves the target in `COLOR_ATTACHMENT_OPTIMAL` (color output read/write); an independent source is left in `SHADER_READ_ONLY_OPTIMAL` (compute read). If the handles name the same image the two input states must agree. A fully clipped/transparent plan returns `None` and changes no state. An undersized source halo or scratch rejects the record **before any commands** are emitted. Rebuild a binding when its physical image/view changes. Pipelines are per device/target format, scratch images and immutable descriptor sets per binding; neither shaders nor Vulkan allocations are created while recording effects.

### Sampling and composition

Pixel-space Gaussian sigma is supported from 0 to 128. The input is reduced on a canvas-aligned 1×, 2×, 4×, 8× or 16× grid with true area averages, including partially filled canvas-edge blocks. Above 64 physical pixels, a 16× grid keeps reduced sigma at most 8 while preserving the requested screen-space radius and halo. The two separable passes use a normalized Gaussian truncated at 3σ; one linear fetch evaluates each pair of adjacent taps. The upsampled material is masked by a screen-space rounded-rect distance field, the ancestor scissor and layer opacity. Out-of-bounds samples repeat the nearest canvas texel. The scratch images store premultiplied, normalized RGBA8; this is an SDR path. No rotations, arbitrary masks or HDR fidelity are implied.

Reduction and the horizontal Gaussian pass cover the full source halo. The vertical pass dispatches only over the visible output in scratch coordinates, with a one-texel margin for bilinear upsampling. In the captured 1440×3200 center-toolbar scene (320-pixel band, sigma 120), this changes just the vertical dispatch from 108 to 36 workgroups. Its 90×68 source and the 1440×320 draw keep their original resolution.

For sampled color `B`, underlying target `D`, premultiplied tint `T` and coverage `k`, the result is `(1-k)*D + k*(T + (1-T.a)*B)`, including alpha. Pixel-snapped rectangular bars at full layer opacity replace the visible region with one draw and `DONT_CARE` load. For partial coverage, two draws in one loaded render pass attenuate `D` and add the weighted material. Neither case samples an active color attachment, copies the full window or pulls pixels to the CPU.

### IWM2/20 layer-stream entry point

`IW_LAYER_SCENE` carries a 20-byte little-endian header (`width,height,count,output,frame`) and exactly `count` 100-byte records (`kind,texture` plus `dst,clip,mask,uv,rgba,opacity,corner,sigma`). Up to 2,048 records and 4,096 pixels per dimension are supported. Nonfinite data, invalid extents, malformed lengths and missing/released/non-image handles return an error before a frame is sent. `dst`, `clip`, and `mask` are top-left physical **x,y,width,height**, unlike `Layer.bounds`; texture UVs have the same origin in normalized units. Fractional hard clips use half-open pixel-center inclusion. A positive corner radius rounds the independent mask, so a rounded ancestor need not coincide with the child rectangle.

The helper starts with transparent black. Consecutive solid/image draws share a render pass. SOLID converts straight RGBA to premultiplied source-over; TEXTURE resolves an immutable op10 image, sampled linearly with clamp-to-edge, using the original unclipped destination for UV mapping. BACKDROP ends that pass and samples its accumulated attachment using the production blur. Its tint is zero; an actual following SOLID supplies the bar color. The next draw resumes from the filtered color attachment. Each target keeps its framebuffer and blur scratch. Blur scratch grows in powers of two to preserve subtexel sampling precision across capacity changes; dispatches remain bounded to the actual ROI.

Op10 copies the payload into persistently mapped staging memory before replying. Small sampled images and staging slices share separate 2 MiB allocation pages. The next Metal pass or layer scene records all pending copies before its first draw, between two batched layout barriers; op8 also flushes pending uploads. Op7 immediately invalidates the wire handle. Unsubmitted uploads can be cancelled, and submitted slices, images and sampled descriptors live through the consuming fence.

On the helper's RGBA8 targets, disjoint vibrant masks share one `vkCmdCopyImage` with a region per mask and one render pass. Only clipped texels enter the packed snapshot. A mask whose source intersects any earlier write in the batch starts a fresh snapshot; clip boundaries and backdrops also split batches. The render pass loads gaps between masks. Coverage clips save only their bounded before/after regions, with separate originals for nested clips. Clip and vibrant scratch is reused within the coverage budget.

Kind 3 is Gaussian only. Additive kind 4 (`GAUSSIAN_SATURATE`) represents the observed ordered `gaussianBlur` → `colorSaturate` classic toolbar filters. Same record length, `texture=0`, `rgba=[inputAmount,0,0,0]`, sigma in physical pixels. Finite saturation 0..4 and sigma 0..128 are accepted; larger values are rejected, never silently truncated. On zeus, the 23G90 ClassicToolbarProbe with Solarium disabled reported radius **30 pt** and `inputAmount` **1.8** for `_UIVisualEffectBackdropView` (`build/081-native-toolbar-v4-bPtDPNOv/guest.log`). The corresponding sigma is **90 px on a 1080-wide @3 canvas or 120 px on a 1440-wide @4 canvas**. The helper consumes the transmitted KVC value rather than assigning an amount by style. Amount 1 shares the unchanged Gaussian path, including `Plan::new`'s zero-sigma/no-tint exact no-op. Zero sigma with nonneutral saturation is still a color operation.

On pinned iOS 23G90, QuartzCore's `_CAColorMatrixMakeSaturation` at `0x1840edfe4` loads luma weights **0.2126, 0.7152, 0.0722** from `0x1842445c8` / `0x1842426b0`; the `inputAmount` key is at `0x18425e59a`. The nonneutral shader uses those matrix coefficients, including the red diagonal slope **0.7873** in that binary. It operates on the blurred, upsampled **SDR UNORM compositing values** in the existing scene color space, with no extra transfer-function conversion. A linear RGB matrix commutes with premultiplication; RGB is clamped to `[0, blurred_alpha]`, alpha is preserved, then layer coverage/opacity blends with the untouched destination. Subsequent tint solids, labels and images are drawn in paint order. This is the observed static matrix and the implemented SDR contract; it does not establish an HDR or wide-gamut color-management path.

Output 0 explicitly returns completed top-down tightly packed BGRA (the helper's diagnostic/readback path). Output 1 requires a successful op14 AHB negotiation on that connection for that guest PID and size. The same compositor writes directly to the negotiated RGBA AHB, then the existing foreign ownership, SYNC_FD, presenter handoff and displaced-buffer release path runs. An empty reply acknowledges submission, not Android display. On Linux or without negotiated AHB it returns an error; it does not silently switch to readback. `IOSWINE_CA_SCENE_TRACE=1` logs a completed scene's ordered-command fingerprint (including immutable session texture handles but excluding the frame number); it is a command identity, not a hash of displayed pixels. Explicit readback also logs `rendered_bgra`, computed from the actual completed bytes. Scanout never reads pixels just for logging.

```sh
# Full helper socket, retained textures, malformed records, independent Gaussian/ROI witness:
bash gpu/metal-helper/build.sh --host
IOSWINE_VULKAN_HAL=/usr/lib/libvulkan_intel.so python3 gpu/metal-helper/test-layer-scene.py build/metal-helper-host build/layer-scene
# End-to-end socket benchmark, 96 draws, 11 vibrant masks, 17 uploads/releases; includes BGRA readback:
python3 gpu/metal-helper/test-layer-scene.py build/metal-helper-host build/layer-timing --bench-frames 120
# Optional headless timing at the observed radius and saturation:
build/backdrop-host bench 1080 2400 600 90 1.8
build/backdrop-host bench 1440 3200 600 120 1.8
# Android-only, headless (lead): stage the new helper, set IOSWINE_VULKAN_HAL to the private Turnip HAL,
# and run `helper --ahb-scene-headless` in the same tested environment as `--ahb-headless`.
```

The op20 host socket test rendered two scrolling positions with two retained images, a Gaussian backdrop, separate light/dark source-over solids and the foreground. Intel ADL-N measured 0.83–0.90 mean absolute error in 8-bit levels against an independent full-resolution oracle, with p99 3 and all 54 opaque foreground pixels exact on each frame. A separate host run linked the guest's `ca_scene_build` and `ca_layer_transport` to the actual helper socket: the fixture emitted five records, submitted the retained image twice with changed UVs, produced two different BGRA results and kept the above-backdrop green stroke exact. Neither run exercised a phone display.

**Batched helper vs `161dc05`, Intel ADL-N / Mesa 26.2.6.** The socket benchmark above updates 17 textures, paints 96 records with 11 disjoint vibrant masks, reads 360×800 BGRA pixels, and releases the 17 handles. In two 240-frame comparisons with reversed run order, the median time for the uploads dropped from 21.92 to 0.77 ms and from 6.19 to 0.52 ms. End-to-end p95 dropped from 49.80 to 18.71 ms and from 21.64 to 7.00 ms. All 124 readbacks in the separate pixel regression had the same fingerprints as the base build. These times include the socket, CPU and explicit readback; Adreno scanout and panel pacing require a device measurement.

The additive kind-4 socket test passed on Intel ADL-N and SwiftShader. It checks zero, 1, 1.8 and 4 saturation, transparent/translucent inputs, clipping, stack order, unchanged alpha and exact identity. On Intel the 1.8 rounded, partially opaque fixture differed from the independent straight-RGB/full-resolution reference by 1.11 levels on average (p99 6). On the full-size 30-pt step-edge fixtures the error averaged 0.23 levels at both @3 and @4, max 1. Substituting a radius of 64 px produced mean errors of 5.70 and 9.20 respectively. `saturation.png` shows the input, old Gaussian, color-only grayscale, Gaussian + grayscale, Gaussian + 1.8, and Gaussian + 4. These capture the material, not the guest label's geometry.

## Running the independent probe

```sh
# Actual host ICD; omit the environment variable to use the system Vulkan loader.
IOSWINE_VULKAN_HAL=/usr/lib/libvulkan_intel.so bash gpu/backdrop/test-host.sh
bash gpu/backdrop/build.sh --android
# Lead/device acceptance only: zeus selected in tools/device.env and private Turnip
# HAL /data/local/tmp/ioswine/turnip-ad07xx-080.so already staged.
bash gpu/backdrop/run-zeus.sh
```

The standalone ARM64/API 29 probe opens the Vulkan HAL's `HMI` → `vk0` table directly. The runner requires its identity to be Turnip Adreno 730. `IOSWINE_BACKDROP_BIN` can point the runner at a different checkout's built executable. Each host/device run prints its evidence directory; the host oracle needs Python 3 and NumPy. `build/backdrop-host evidence DIR` and `build/backdrop-host bench WIDTH HEIGHT FRAMES` also run independently.

`evidence` captures two GPU-drawn scrolling inputs, real light (`BGRA`, in place) and dark (`RGBA`, independent cropped source) outputs, the foreground, an intersecting second effect after an intervening stripe, and a full-coverage toolbar. `check-evidence.py` compares the readbacks to an independent **full-resolution** Gaussian, checks untouched pixels and opaque glyphs exactly, and scores the flat-color, tint-only, stale, whole-image-blur, missing-halo and reordered-layer alternatives. The blur in this Python program is used only to check saved evidence. `frames.png` has one row per frame; the columns are input, light GPU, light reference, dark GPU, dark reference. `roi.png` zooms into the same glyph/thumbnail on the moving material. `stack.png` shows the second effect's input, GPU output and reference. `pixels.json` uses 8-bit channel units.

`bench` draws a changing full-size background plus a 72-point top bar, 79-point bottom bar and foreground. Its original invocation uses a 390-point-wide logical canvas, sigma 4 points and neutral saturation. With explicit `SIGMA_PX SATURATION` arguments it uses a 360-point-wide logical canvas and the supplied material. After 24 warmup frames it submits 600 by default with three fenced slots. GPU timestamps bracket the whole frame and the two materials plus foreground; host monotonic time measures work retired after fences including recording/submission. No pixels are read back during timing and no queue idle is issued. These are offscreen measurements. **Sustained displayed 60 fps** requires the real guest layer producer and Android scanout/present timestamps during scrolling.

### Host pixel evidence

On the Intel ADL-N hardware ICD (Mesa 26.2.6, Vulkan 1.4.354), the four light/dark frame comparisons measured **0.67–0.73 levels mean absolute error** against the full-resolution reference; p99 was 2/255. For each frame, 15,300 uncovered pixels and 171 opaque foreground pixels matched exactly. In the moving interior, the light frame changed by 44.86 levels on average; the simulated stale backdrop missed its reference by 36.28 levels. The wrong stack order missed the intervening stripe by 31.90 levels. The full-coverage toolbar had 0.63 levels mean absolute error. The production routine was called directly by the independent headless probe; these are not screenshots of a running UIKit app.

| Intel ADL-N, 600 headless frames | GPU frame p50 / p95 | Both bars + foreground p50 / p95 | Host completed frames/s |
|---|---:|---:|---:|
| 1080 × 2400 | 2.18 / 3.30 ms | 0.57 / 1.69 ms | 414.80 |
| 1440 × 3200 | 3.84 / 3.88 ms | 0.98 / 1.02 ms | 255.24 |

The Android r28c build was cross-compiled for arm64/API 29 with 16 KiB LOAD alignment. No phone presentation time is inferred from this host run. The release-fence/scanout owner must retain the imported drawable, and the guest must deliver the real layers at the required cadence, before claiming a rate on zeus.

The same pixel suite passed on Chromium's SwiftShader Vulkan 1.3 ICD. Substituting the previous rendered frame, an unblurred tinted layer, and a blurred whole frame into the Intel evidence made the checker exit nonzero in all three cases (ROI mean errors 44.28, 20.55 and 9.63 respectively).

### Adreno 730 phone results

On physical `zeus`, the pinned Mesa 26.3.1 Turnip HAL passed the moving light/dark pixel, clip/halo, stacking and sharp foreground controls (`build/081-backdrop-zeus-FRCSQuCm/{pixels.json,roi.png,frames.png}`). A zero-sigma, zero-alpha-tint material is now skipped: an unnecessary sample/blend round trip previously changed eight RGBA8 pixels by one level on Turnip. The identity control still requires byte-for-byte equality.

| Render target, 600 moving headless frames | Whole GPU frame p95 | Two bars + sharp foreground p95 |
|---|---:|---:|
| 1080×2400 | 1.272 ms | 0.420 ms |
| 1440×3200 | 1.776 ms | 0.550 ms |

No timed frame exceeded 16.667 ms or read pixels back. These are GPU timestamp intervals for a synthetic classic scene, independent of the guest app, Android composition and physical panel pacing. The 60-second scroll and ten-minute visible-app checks are still required.

**Measured guest material, larger radius:** `ClassicToolbarProbe` requested `gaussianBlur(30 pt)` followed by `colorSaturate(1.8)`. A separate native Turnip run used these exact parameters for two bars in the synthetic scene (`build/081-backdrop-zeus-zCw5g7Yo/{classic-1080,classic-1440}.log`, 600 frames each). At @3 (90 px sigma), whole-frame GPU p95 was **1.868 ms**, two bars plus foreground **1.216 ms**. At @4 (120 px sigma), these were **3.294 ms** and **2.147 ms**. The largest whole-frame sample was 6.418 ms. These are compositor costs on this phone, not observed refresh intervals.
