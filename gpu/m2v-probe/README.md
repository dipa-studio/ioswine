# m2v-probe

An offscreen Metal AIR → Vulkan execution probe for Linux and Android. This is a standalone executable; it has no guest-side dependencies or device service.

From the ioswine checkout:

```sh
gpu/m2v-probe/build-android.sh --host
build/m2v-probe-host
gpu/m2v-probe/build-android.sh
```

The script needs Git with `clone --revision`, `flock`, Cargo/Rust ≥1.98, and host `llvm-as` ≥21. For Android it needs the `aarch64-linux-android` Rust target and the NDK API 29 clang wrapper (`ANDROID_NDK_HOME`, default `$HOME/Android/ndk/28.2.13676358`). It fetches the pinned UniXNU `metal2vulkan` checkout under `build/m2v-src`, applies `offscreen-icd.patch` and `host-monotonic-timestamps.patch`, uses the checked-in Cargo lockfile, and writes `build/m2v-probe-{host,android}`. The assembler and upstream sources are not needed on the device.

```sh
build/m2v-probe-host --driver /usr/lib/libvulkan.so.1
build/m2v-probe-host --driver /usr/lib/libvulkan_intel.so
VK_DRIVER_FILES=/usr/lib/chromium/vk_swiftshader_icd.json build/m2v-probe-host
build/m2v-probe-host --metallib /path/to/input.metallib
```

`--driver` accepts a Vulkan loader, a single desktop-style ICD (`vk_icdGetInstanceProcAddr`), or an Android Vulkan HAL (`HMI`, `vk0`). A raw driver uses its own dispatch table, without a manifest, presentation surface or system loader extension. A loader still selects its installed devices. Each device gets the runtime's `PhysicalDevice::check`, followed on success by the final memory/descriptor checks in `Device::new`. Every `BelowFloor.missing` item is printed. Below Vulkan 1.3 upstream returns only the version; the probe additionally lists absent extensions from upstream's standard offscreen floor using Vulkan 1.0 enumeration. The 1.3 feature/limit queries do not run on those devices.

Above the floor the runtime builds pipelines from the pinned upstream `examples/runtime_examples.ll`, Apple Metal compiler output from upstream's own MSL, assembled to AIR bitcode at build time. The probe checks all 1,000 compute results, then all 4,096 pixels of a 64×64 RGBA8 draw. Both use completed Vulkan command buffers. Exit 0 means a device passed both workloads, 2 means all enumerated devices were below the floor, and 1 means a loader, run or verification error.

The build script opts into the `host-monotonic-timestamps` Cargo feature. On offscreen Linux/Android devices missing `VK_EXT_calibrated_timestamps`, the command buffer reports host scheduling and retirement observations (`CLOCK_MONOTONIC`), not measured GPU execution time. If the extension is advertised, both calibrated time domains are still mandatory. The shader, descriptor, queue and memory requirements are identical in both cases. Run `gpu/m2v-probe/tests/clock-floor.sh` against a qualifying host device to test the distinction. Build the KGSL HAL with `build-turnip.sh`.

`--metallib` first inventories the supplied container. On upstream's **offline runtime-floor profile** it attempts each default compute pipeline and standalone vertex/fragment stage, and tries an RGBA8 render pipeline when there is a single vertex and fragment to pair. It prints refusals; function constants, application-specific layouts and other render-stage pairings are not inferred. Compilation counts are not a GPU execution test.

The [third-party notices](../../THIRD_PARTY_NOTICES.md) describe the license for the combined probe.

`--workload-only` selects a separate Vulkan 1.2 executor for the same three embedded AIR functions. It checks the translated pipeline requirements and the fixed offscreen resources, then verifies both readbacks with no optional device features or extensions enabled. It does not open a full Metal runtime device. A Vulkan 1.1 device is refused (exit 2).

Add `--rgba-out frame.rgba` with a single-device driver to save the verified 64×64 RGBA8 staging buffer. `magick -size 64x64 -depth 8 rgba:frame.rgba PNG32:frame.png` converts it losslessly.

`--scanout-caps` instead queries Android hardware-buffer import support for sampled RGBA8/BGRA8 color attachments, the foreign queue extension and binary `SYNC_FD` import/export. Exit 0 requires the synchronization path and the receiver's RGBA8 format at 1440×3200; 2 indicates no qualifying device. It does not allocate an image or test composition.
