# Vulkan on Adreno 730 via Mesa Turnip + KGSL — research note

Date: 2026-11-11. Target: Xiaomi 12 Pro (zeus), Snapdragon 8 Gen 1, Adreno 730
(`a7xx_gen1`), Android 16 (custom ROM), kernel 5.10 GKI, root (KernelSU),
SELinux permissive-able. Consumer: ioswine — a **bionic-free** loader process
(no libc; ARCHITECTURE.md §1, §11) running iOS 26.6.2 userland, whose
QuartzCore `default.metallib` has an AIR64 slice (project context, measured
2026-11-11). Versions/dates below were checked live on 2026-11-11; anything
marked `[guess]` / `[unverified]` was not.

## 1. Which Mesa: use stable 26.2.7 (or 26.3.0); avoid `main` for the first build

- Latest stable **today is Mesa 26.2.7, released 2026-11-11**; 26.2.0 was
  2026-08-05, 26.1.0 was 2026-05-06 [1]. **Mesa 26.3.0 was released
  2026-11-09** [2] — newest features, zero days of field reports at writing
  time. `mesa/main` is already 27.0.0-devel (Vulkan 1.4.363, commit `a799b0b`,
  2026-10-22) [3].
- **Recommendation: build `mesa-26.2.7` first** — newest stable with a full
  bug-fix tail (26.2.1–26.2.7, Aug–Nov 2026) [1]. Move to 26.3.x only if a
  specific 26.3 Turnip fix is needed. Community Turnip CI builders track
  `main` daily [3][4], so `main` is an option later, not a baseline.
- Turnip on a7xx reports **Vulkan 1.4** (Mesa 26.0 implements Vulkan 1.4;
  Turnip gained `VK_KHR_robustness2` in 26.0) [5]. 26.1 added
  `VK_QCOM_image_processing` and `VK_EXT_present_timing` on Turnip [6].
  That clears the Vulkan 1.2 floor metal2vulkan needs (§5) with headroom.

## 2. Building `libvulkan_freedreno.so` for Android/KGSL

Mesa's own Android doc gives the canonical NDK cross-build [7]:
```sh
git clone https://gitlab.freedesktop.org/mesa/mesa.git
git checkout mesa-26.2.7
meson setup build-android-aarch64 --cross-file mesa/android-aarch64 \
  -Dplatforms=android -Dplatform-sdk-version=34 \
  -Dandroid-stub=true -Dandroid-libbacktrace=disabled \
  -Dgallium-drivers= -Dvulkan-drivers=freedreno \
  -Dfreedreno-kmds=kgsl -Degl=disabled
meson compile -C build-android-aarch64
# output: build-android-aarch64/src/freedreno/vulkan/libvulkan_freedreno.so
```
Notes on the flags (verified in Mesa's `meson_options.txt` / docs):
- `-Dfreedreno-kmds=kgsl`: `freedreno-kmds` is an array with choices `msm`,
  `kgsl`, `virtio`, `wsl`, default `msm` [8]. Turnip supports `msm` and
  `kgsl`; the Gallium driver does not (yet) support `kgsl` — hence
  `-Dgallium-drivers=` (empty) for a Vulkan-only build [7][8].
- **Prefer `-Dfreedreno-kmds=msm,kgsl` over `kgsl` alone.** A Mesa 26.1.x
  build on Adreno 730 (Termux/glibc, stock Android KGSL) enumerated the GPU
  with `kgsl`-only but SIGBUS'd at first presentation; the `msm,kgsl`
  build worked. The `msm` entry is not the runtime kernel path on stock
  Android — it only changes the linked dependency shape; runtime access
  stays through KGSL [9]. The low-level mechanism is *not* proven by that
  source, but the workaround is cheap and matches the A650 KGSL validation,
  which also built `freedreno-kmds=msm,kgsl` [10].
- `-Dplatforms=android -Dplatform-sdk-version=34 -Dandroid-stub=true` is
  the documented Android combination [7]. Community Turnip builders add
  `-Dvulkan-beta=true -Db_lto=true -Db_lto_mode=thin -Dstrip=true` and
  build with NDK r29-era toolchains [4]. `-Dvulkan-beta=true` is builder
  convention, not a Mesa-doc requirement. [unverified]
- No `libdrm` / msm DRM is needed: the KGSL backend compiles
  `src/freedreno/vulkan/tu_knl_kgsl.cc` and opens `/dev/kgsl-3d0` [10].
  With `-Dfreedreno-kmds` left at default `msm`, the KGSL file is not even
  compiled and the driver never touches KGSL [10].
- Do **not** replace the system driver. The XDC 2026 "Turnip Without Root"
  talk (2026-09-29) is explicit: on stock Android you cannot swap the
  system driver, but you *can* load Turnip at app level [11]. For us that
  means: ship the `.so` under `/data/local/tmp/ioswine/`, never touch
  `/vendor`.

## 3. Loading it from a NON-app native process — and the ioswine blocker

Three loading routes exist; only the first two are relevant to a root binary:
1. **Direct `dlopen` of the ICD (best for us).** `dlopen()` the
   `libvulkan_freedreno.so` path, `dlsym()` `vk_icdGetInstanceProcAddr`,
   call it to get `vkGetInstanceProcAddr`, then fetch every other entry
   point from that — no system loader involved. This exact pattern is used
   in production Android code that ships Turnip next to its own `.so` and
   falls back to `/system/lib64/libvulkan.so` [12]. The ICD interface also
   defines `vk_icdNegotiateLoaderICDInterfaceVersion` for loader-mediated
   use; direct-`dlopen` callers bypass the loader [13].
2. **`VK_ICD_FILENAMES` + a Vulkan loader.** Point the env var at a JSON
   manifest naming the driver (`freedreno_icd.<arch>.json` under
   `share/vulkan/icd.d/`), with `LD_LIBRARY_PATH` at the driver's dir;
   Termux/Mesa container setups use exactly this, plus
   `MESA_LOADER_DRIVER_OVERRIDE=kgsl` [14][15]. Needs a loader binary
   (`libvulkan.so` / `vulkan-loader-generic`) in the process — heavier
   than (1) for a freestanding process.
3. **libadrenotools (app route, not ours).** Handles Android linker-
   namespace pain so an *APK* can load a custom driver [11]. Irrelevant
   to a root binary, but its existence confirms the namespace issue is
   real for apps; a root binary outside an app namespace does not face
   it. [guess: namespace-free because no app sandbox; not verified on zeus]

**The ioswine-specific blocker — read this first.** The ioswine loader
process has *no bionic and no libc at all* (ARCHITECTURE.md §1: freestanding,
`-nostdlib`, raw syscalls). The Mesa Android build above is a **bionic**
`.so`: it links bionic `libc`/`libm`/`libdl` and expects the Android
dynamic linker. A bionic-free process has no `dlopen` to call and no loader
to resolve the driver's `DT_NEEDED`s. [inference from §1 + the bionic build
in §2; no live source states this combination explicitly]
Consequences:
- Turnip **cannot** be `dlopen`'d inside the iOS process itself.
- It must live in a **separate helper process that has a libc** — either
  a normal bionic NDK binary (root, started from `adb shell` / init) or a
  glibc process (Termux-style; a glibc Mesa 26.1.x + Turnip/KGSL stack is
  validated working on Adreno 730 under stock Android [9]). That helper
  owns the `VkDevice`/queues and renders into shared memory; the iOS
  process talks to it over a socket, exactly like the `ioswine-surface`
  presenter (Part A) already does for CPU frames.
- The helper then needs no Android WSI at all for the first milestone:
  render offscreen to a `VkImage`, read back / export, and hand the pixels
  to the presenter. Whether KGSL Turnip can export a `VkImage` as a
  dma-buf/AHardwareBuffer the presenter can import zero-copy was **not**
  verified — treat as open, and plan on a copy/readback first. [unverified]
- Env vars that matter in the helper: `TU_DEBUG=noconform` is the
  community default for Android Turnip use [14][15];
  `TU_DEBUG=startup,perf` + `MESA_LOG_LEVEL=debug` prints the
  `Found compatible device '/dev/kgsl-3d0'` line [16]. Android normally
  uses system properties instead of env vars for Mesa [7] — in a root
  shell binary, env vars work; inside an app they would not.

## 4. Known issues on Adreno 730 specifically

- **Chip family:** A730 is `a7xx_gen1` (with 710/720); gen2 is 725/732/740,
  gen3 is 735/750 [17]. Hardware ray intersection exists only on
  735/740/750 — not on 730 [17]. `storageBuffer8BitAccess` is exposed on
  a7xx but not a6xx [17].
- **A730 is a first-class Turnip target, not a hack chip.** Community
  Turnip releases test explicitly on Galaxy S22 / Adreno 730 (all 115
  Khronos Vulkan-Samples scenes, alternating drivers, no scene lost)
  [18]; Termux-native-desktop validates Turnip+Zink on Adreno 730 under
  stock Android KGSL, non-root [9]. By contrast 710/720/732/735 needed
  out-of-tree "Gmem build" hacks at various points [19] — 730 did not.
- **Old A730 crash, fixed upstream:** Turnip fixed occlusion queries on
  pre-A740 GPUs ("fixes a730 series crashing on emulators") and added
  Adreno 730v3 support in the 24.0.0-era builds [20]. Any 26.x build
  contains this. GMEM/UBWC fixes for A7xx also landed in 24.3+/25.x [21].
- **Autotuner bug does NOT affect A730.** A 2026-04 Mesa issue reports
  `vkCreateDevice` failing with `autotune: CP group not found` on Adreno
  830 after the autotuner rewrite; the same reporter tested Adreno 730
  (SD 8+ Gen 1) and states the MR "does not affect the normal work of
  Turnip" there [16].
- **Present-path SIGBUS (see §2):** `kgsl`-only builds enumerated but
  faulted at first present on A730; `msm,kgsl` fixed it in that report
  [9]. Our offscreen-first plan sidesteps present entirely, but keep
  `msm,kgsl` anyway.
- **Firmware:** no extra blobs to fetch. On stock Android the KGSL kernel
  driver already loads the GMU/ZAP firmware from the vendor firmware
  partition — the stock Qualcomm driver works on this same kernel, so the
  firmware is present and loadable [17]. Turnip userspace carries no
  firmware. (The firmware pain in mainline-Linux ports — e.g. TrustZone
  refusing the `zap.mbn` load on Xperia 5 II — is a *mainline msm DRM*
  problem, not a KGSL one [22].) [inference for "already present"]
- **Android 16 / kernel 5.10 GKI:** no A730 + Android 16 specific Turnip
  report was found. The KGSL backend talks to `/dev/kgsl-3d0` via ioctls
  stable across the downstream kernels Turnip/KGSL is validated on (4.19
  for A650 [10]; stock Android kernels for A730 [9]). Kernel 5.10 GKI is
  not expected to be a problem, but it is **not verified** — the first
  `vulkaninfo` run (§6) is the test. [unverified] SELinux: as root with
  permissive SELinux, `/dev/kgsl-3d0` access should be unblocked; as
  `shell` it may not be — test as root first, then tighten. [guess]

## 5. Metal-to-Vulkan layers: ranked for our case

Our need is specific: implement Apple's `_MTLDevice` API against a Vulkan
1.2 device, compiling AIR (metallib AIR64 slice) to SPIR-V, on arm64, for
iOS 26.6.2 QuartzCore. "Metal-to-Vulkan" in the *other* direction
(Vulkan-on-Metal) is useless here.
| Rank | Project | Status Nov 2026 | GPU verified | Fit |
|---|---|---|---|---|
| 1 | **steelbrain/metal2vulkan** (+ UniXNU **AdrenoMetal** plugin) | Active: repo created 2026-07-22, 987 commits, 315 stars, current commit `219f013`; profile shows update Oct 16, 2026 [23][24]. Used live by reims-vgpu (active, commits Oct 2026) [25] and UniXNU [26]. | A740 (Xiaomi Pad 6S Pro, WindowServer compositing) [26][27]; A732 in progress (macOS-uke, 2026-11-08) [28]; A650 (alioth, staged) [29] | **Best.** Only layer that is (a) Metal→Vulkan, (b) AIR→SPIR-V, (c) proven on A7xx + Turnip. |
| 2 | **darlinghq/indium** (+ Iridium) | Slow/stalled: `darling-metal` last updated 2026-03-07, `darling` 2026-03-16 [30]; the 2023 progress report says only "very basic Metal programs" ran, and Iridium already broke on LLVM 15 then [31]. A 2026 fork prototype translates *two* shaders to SPIR-V and draws one image — explicitly not usable for gameplay [32]. | x86_64 desktop GPUs (RTX 3060 Ti/4090 in forks); no Adreno, no arm64 Android | No. Wrong platform focus, no AIR64/QuartzCore path, years behind. |
| 3 | **MoltenVK / "MoltenMTL"** | MoltenVK is the **wrong direction** (Vulkan→Metal) [33]; Khronos deprecated it 2026-10-13, now community-maintained best-effort, latest 1.4.2 (Jul 2026) [33][34]. No maintained "MoltenMTL" (Metal→Vulkan) project turned up in searches. | Apple GPUs only | No. Do not use. |
| — | oosexgang/hakios-metal | Per prior internal note (not re-verified live here): Metal→own PM4 packets→msm DRM, Adreno 642L (A6xx) only, iOS 16.5 | A6xx only | No: needs msm DRM (we have KGSL), wrong chip gen. |

**metal2vulkan details (verified from its README) [23]:**
- Rust workspace (`metal2vulkan`, `metal2vulkan-runtime`, `metal2vulkan-air`).
  Reads a metallib/AIR bitcode, compiles compute/render/tessellation/tile/
  mesh pipelines to SPIR-V + one pipeline layout, and offers the Metal API
  itself on top of a Vulkan device (runtime uses `ash`).
- Needs Rust 1.98+, a **Vulkan 1.2 device**, and a Khronos profiles JSON
  (`--profile device.json`, required — it ships no device description).
  CLI: `metal2vulkan library.metallib kernel.spv --profile device.json
  --function my_kernel`. Beta (`0.x`): API/CLI/SPIR-V may change; version
  cached outputs. Failures are typed refusals, never silent wrong code.
- License: `GPL-2.0-or-later OR LGPL-3.0-or-later` [23] — fine for a
  private build; check before distributing.
- **AdrenoMetal is the integration pattern to copy, not the code to reuse
  wholesale.** UniXNU's AdrenoMetal is a `_MTLDevice` plug-in over
  metal2vulkan + Turnip, carrying 25 patches over metal2vulkan `963f0e64`
  [26], and it runs inside XNU with UniXNU's own NativeAdreno kernel
  driver (GMU/ZAP firmware, SMMU streams) [26][27]. On Android we keep
  the KGSL kernel driver, so the NativeAdreno/XNU half does **not**
  transfer — only the Metal-plugin → metal2vulkan → Turnip half does.
  That half is exactly our shape, except our Vulkan lives in a helper
  process (§3) instead of in-kernel.
- **AIR64 fit:** metal2vulkan reads AIR bitcode from a metallib [23];
  QuartzCore's AIR64 slice is that input (project context). Whether
  iOS 26.6.2's AIR uses opcodes metal2vulkan (built against iPadOS 17-era
  metallibs) refuses is the first thing to test — offline, on the host,
  with the CLI, before any device work. [guess: version skew is the main
  risk; untested]

## 6. Minimal path: smallest thing to try first on zeus

1. On the host, build Mesa 26.2.7 for Android per §2 (`msm,kgsl`).
   Also build `vulkaninfo` (Vulkan-Tools; its Android docs build a
   pushable binary, no APK needed for `vulkaninfo`, unlike `vkcube`
   which needs an APK on Android) [35].
2. On zeus as root: `ls -l /dev/kgsl-3d0`, push the `.so` + `vulkaninfo`
   to `/data/local/tmp/turnip/`, then:
   `VK_ICD_FILENAMES=/data/local/tmp/turnip/freedreno_icd.aarch64.json TU_DEBUG=startup ./vulkaninfo --summary`
   Pass = a physical device named `Turnip Adreno (TM) 730` appears and
   `TU: info: Found compatible device '/dev/kgsl-3d0'` is logged [16].
   (Write the ICD JSON by hand: `{"ICD": {"api_version": "1.4.0",
   "library_path": "<abs path>/libvulkan_freedreno.so"}}` — the Termux
   manifests follow this shape [14]. [guess: exact JSON keys; verify
   against the loader's `vk_icd.h` if it fails])
3. Then the direct-`dlopen` variant (§3.1) in a tiny bionic test binary
   (no loader): `dlopen` → `vk_icdGetInstanceProcAddr` →
   `vkCreateInstance` → `vkEnumeratePhysicalDevices`. This is the exact
   interface the GPU helper process will use.
4. Then one offscreen triangle/clear to a `VkImage` + readback, no WSI.
   Only after that works, wire the helper to `ioswine-surface`.
5. In parallel, on the host: run the metal2vulkan CLI on the extracted
   QuartzCore AIR64 slice against a Turnip device profile from step 2
   (`vkEnumeratePhysicalDevices` properties → Khronos profiles JSON).
   Count PASS vs FALLBACK per function — that number decides whether
   the Metal route is viable at all.
**What would block it:** (a) `/dev/kgsl-3d0` inaccessible even as root
(SELinux/permissions) — check first; (b) the bionic `.so` refusing to
load in the helper (missing NDK STL deps — the builder scripts' builds
are self-contained in practice [4], but verify with `readelf -d`);
(c) `vkCreateDevice` failing on A730 (would be new — see §4);
(d) metal2vulkan refusing iOS 26 AIR.

## Recommendation

Build Mesa **26.2.7** with `-Dfreedreno-kmds=msm,kgsl` per §2; load Turnip
by direct `dlopen` + `vk_icdGetInstanceProcAddr` in a **separate bionic
GPU-helper process** (the bionic-free iOS process can never load it);
prove it with `vulkaninfo` then an offscreen readback; use
**metal2vulkan + an AdrenoMetal-style plugin** as the only Metal layer
worth pursuing, and gate everything on the offline AIR64 CLI test.

## Top risks

1. Bionic-free loader process cannot load any Mesa build — the GPU-helper process split (§3) is mandatory, not optional.
2. metal2vulkan may refuse iOS 26.6.2 AIR (built for iPadOS 17-era metallibs).
3. No A730 + Android 16 + kernel 5.10 Turnip report found — first boot is unverified.
4. Zero-copy present path (dma-buf/AHardwareBuffer export from Turnip/KGSL) unverified — plan on readback/copy first.
5. `kgsl`-only vs `msm,kgsl` present SIGBUS on A730 [9] — use `msm,kgsl`.
6. metal2vulkan is beta `0.x` (API/SPIR-V may change) and GPL/LGPL — pin a commit, version shader caches, keep the software renderer as fallback.

## Next experiment on device

Push the §2 build + `vulkaninfo` to zeus as root and run step 2 of §6.
If `Turnip Adreno (TM) 730` enumerates, the Vulkan half is proven and the
work moves to the GPU-helper process + the offline metal2vulkan AIR test.

## Sources

[1] https://mesa3d.org/news/ — Mesa 26.2.7 released 2026-11-11; 26.2.0 2026-08-05; 26.1.0 2026-05-06.
[2] https://www.phoronix.com/linux/Mesa — "Mesa 26.3 Released", 9 Nov 2026.
[3] https://github.com/the412banner/banners-turnip/blob/HEAD/README.md — mesa/main builds, 27.0.0, Vulkan 1.4.363, commit a799b0b, 2026-10-22.
[4] https://raw.githubusercontent.com/ilhan-athn7/freedreno_turnip-CI/main/turnip_builder.sh — community Android Turnip build flags.
[5] https://docs.mesa3d.org/relnotes/26.0.0.html — Mesa 26.0.0, Vulkan 1.4, `VK_KHR_robustness2` on Turnip.
[6] https://www.phoronix.com/news/Mesa-26.1-Released — 26.1 Turnip extensions.
[7] https://mesa-blu-65dbed5c69a8012d9dadae42bab678421ddb1a24b048020b91be38.pages.freedesktop.org/android.html — Mesa Android docs: NDK Meson command, `-Dfreedreno-kmds=kgsl`.
[8] https://android.googlesource.com/platform/external/mesa3d/+/a1f2a8ebb99/meson_options.txt — `freedreno-kmds` choices/default; Turnip msm+kgsl, Gallium msm+virtio.
[9] https://github.com/daylight-00/termux-native-desktop/blob/HEAD/docs/gpu.md — Mesa 26.1.x Turnip+Zink on Adreno 730, stock Android KGSL; kgsl-only present SIGBUS, `msm,kgsl` fix.
[10] https://github.com/electropica/xiaomi-lmi-linux-port/blob/HEAD/docs/validation/mobian-m1-a650-turnip-kgsl-hardware-validation-2026-09-08.md — Mesa 25.0.7 Turnip/KGSL validation, A650, `/dev/kgsl-3d0`.
[11] https://indico.freedesktop.org/event/12/contributions/569/attachments/365/525/Turnip%20Without%20Root.pdf — XDC 2026, "Turnip Without Root": KGSL backend, NDK flags, libadrenotools.
[12] https://github.com/kimi-syl/pocketllm/commit/ac325f01bbac9133bba974d89ed79b5c0293ff90 — direct-dlopen Turnip ICD + `vk_icdGetInstanceProcAddr` pattern, Android.
[13] https://www.irurueta.com/graphics-games/vulkan/instance-loader-and-layers.html — loader/ICD model; direct `dlopen` + `vkGetInstanceProcAddr` route.
[14] https://raw.githubusercontent.com/sabamdarif/termux-desktop/main/enable-hw-acceleration — `VK_ICD_FILENAMES` + `freedreno_icd` manifest, `MESA_LOADER_DRIVER_OVERRIDE=kgsl`.
[15] https://hackmd.io/@peUw_XGFR-2EHwGdwNI0Kw/S1ig_2OD-g — Turnip on Adreno 830 (Termux): `TU_DEBUG=noconform`, `vulkaninfo --summary` checks.
[16] https://gitlab.freedesktop.org/mesa/mesa/-/issues.atom?state=all — Mesa issue: A830 `autotune: CP group not found`, A730 unaffected; `TU_DEBUG=startup` log showing `/dev/kgsl-3d0`.
[17] https://sbcwiki.com/docs/soc-manufacturers/qualcomm/adreno-gpu/ — A7xx generations, a7xx_gen1 = 710/720/730, Vulkan 1.4 conformance, KGSL backend.
[18] https://github.com/faux123/turnip-faux123-driver/releases — Turnip builds tested on Galaxy S22 Adreno 730, 115 Vulkan-Samples scenes.
[19] https://droidports.com/guides/mesa-turnip-drivers-android-guide/ — Turnip compatibility matrix, A7xx support status.
[20] https://github.com/K11MCH1/AdrenoToolsDrivers/releases/tag/24.0.0-R-X?brid=RbwDWKQC9aIWaxO90OSy5Q — A730 occlusion-query fix, Adreno 730v3 support.
[21] https://www.phoronix.com/news/Mesa-25.0-Released — Mesa 25.0 Turnip/A7xx work.
[22] https://github.com/terminal-index/pdx206-mainline/blob/HEAD/README.md — KGSL vs msm DRM; mainline firmware/zap pain is an msm-DRM problem.
[23] https://github.com/steelbrain/metal2vulkan — README: AIR→SPIR-V, Metal API on Vulkan, Rust 1.98+, Vulkan 1.2, GPL-2.0-or-later OR LGPL-3.0-or-later.
[24] https://github.com/steelbrain?tab=repositories — metal2vulkan updated Oct 16, 2026, 281 stars.
[25] https://github.com/steelbrain/reims-vgpu — metal2vulkan in active use; see also https://reims-vgpu.com/.
[26] https://unixnu.com/devices/sheng — AdrenoMetal: 25 patches over metal2vulkan 963f0e64, A740 GPU implemented, iPadOS 26.5.2.
[27] https://pbxscience.com/ipados-boots-on-a-xiaomi-tablet-with-a-native-metal-gpu-driver-what-unixnu-has-actually-proven/ — UniXNU Metal pipeline: metal2vulkan → Turnip → IR3, A740, Oct 2026.
[28] https://github.com/iOSNJBrepo/macOS-uke — Adreno 732 Metal in progress, AdrenoMetal + metal2vulkan + Turnip, 2026-11-08.
[29] https://unixnu.com/devices/alioth — AdrenoMetal on A650 (alioth), staged.
[30] https://github.com/darlinghq/ — darling-metal updated 2026-03-07.
[31] https://blog.darlinghq.org/2023/08/21/progress-report-q2-2023/ — Indium/Iridium: basic samples only; Iridium broken on LLVM 15.
[32] https://github.com/CiderHQ-org/Cider/blob/HEAD/docs/NOTES.md — 2026 fork: Metal→Vulkan prototype translates two shaders; not usable for gameplay.
[33] https://github.com/KhronosGroup/MoltenVK/ — Vulkan→Metal (wrong direction); deprecation notice: Khronos deprecated MoltenVK 2026-10-13.
[34] https://en.wikipedia.org/wiki/MoltenVK — MoltenVK 1.4.2, Nov 2025 stable; deprecation 2026-10-13.
[35] https://fuchsia.googlesource.com/third_party/Vulkan-Tools/+/refs/tags/vulkan-sdk-1.3.283.0/tests/ — vkcube/vulkaninfo on Android (vulkaninfo pushable as a binary).
