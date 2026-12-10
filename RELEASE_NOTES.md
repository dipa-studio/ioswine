# ioswine v0.1.0

This is the first public release of ioswine. It runs unmodified arm64 iOS apps directly on a rooted arm64 Android phone, with no emulator or virtual machine. The app's code and Apple's real iOS frameworks from your IPSW run unchanged and natively on the phone's CPU. ioswine replaces only the layer beneath them: the iOS kernel interface, the system services and the bridges to Android's display, input, GPU and network.

It is a research project. Several apps are pleasant to use, many have serious problems, and only one phone model has been tested. Read [docs/app-status.md](docs/app-status.md) before you try it.

ioswine is a general compatibility layer, not a set of supported apps. You can try any arm64 iOS app bundle (decrypted if it came from the App Store), and the launcher lists every bundle you stage. The apps named below are the ones tested so far; results vary by app.

Root is required. This release works with KernelSU only.

Internal build name: 092.5. Runtime payload digest: `677902459512347d829bf443a3eedd37bb729ffb9806015c9c91f093017fa0d7`. The binaries were built from the source in this release; the later changes in it only touch documentation, comments and build or packaging scripts.

## Tested device

- Xiaomi 12 Pro (2201122G), Snapdragon 8 Gen 1, Adreno 730 GPU
- Android 16 (custom ROM), Linux kernel 5.10 (GKI), 4 KiB pages, rooted with KernelSU

This is the only phone ioswine was developed and tested on, but it is not tied to it. Other rooted phones that meet the requirements below should work in principle. Nobody has tried one yet, and small phone-specific changes may be needed: the KernelSU BusyBox path in `tools/launch.sh`, the two guest screen sizes (1440x3200 and 1080x2400; other panels are scaled to fit), and Android versions other than 16. Reports and patches from other phones are welcome.

## What you need to bring

- Root through KernelSU. `tools/launch.sh` uses KernelSU's BusyBox at `/data/adb/ksu/bin/busybox`; Magisk or APatch would need a small change to that script.
- An arm64 CPU with ARMv8.3 pointer authentication (`paca` and `pacg` in the Features line of `/proc/cpuinfo`), which Apple's arm64e system code needs. Armv9-era chips generally have it (Snapdragon 8 Gen 1, Dimensity 9000, Exynos 2200, Tensor G3 and newer); many older flagships with Cortex-X1 or A78 big cores, such as the Snapdragon 888 and Tensor G1 and G2, do not. Check your own phone rather than relying on this list.
- A kernel with 4 KiB or 16 KiB pages. 64 KiB pages are not supported.
- An Adreno GPU for the GPU renderer. The release includes a Mesa Turnip Vulkan driver built for Qualcomm's KGSL kernel driver, which only ioswine's helper process loads; Android's own GPU driver is not replaced. Turnip supports most Adreno 6xx and 7xx GPUs, but only the Adreno 730 has been tested.
- Without an Adreno GPU (Mali, Xclipse, Immortalis), choose the CPU renderer in the launcher's Settings. Apple's QuartzCore then draws on the CPU, independent of the GPU. It is untested on other phones, has a lower frame rate and no UIKit animations, uses more CPU and battery, and leaves OpenGL ES, sound, video and clipboard sharing off.
- Roughly 6 GB of free space on `/data` for Apple's system libraries (the dyld shared cache).
- An iOS 26.6.2 (build 23G90) IPSW for iPhone17,3 (iPhone 16), obtained by you from Apple. SHA-1: `05442731f7be2b3910731766bb4f4e91b3858c95`. The release contains no Apple code; you supply the IPSW during setup.
- The iOS apps you want to run, as decrypted `.app` bundles or `.ipa` files that you have the right to use. App Store downloads are encrypted and will not run as they are.

## Install

Download `ioswine-v0.1.0-android-arm64.zip`, unpack it and run `./install.sh --cache /path/to/dyld_shared_cache_arm64e` with the phone connected over adb. The cache, the resource sysroot and the `trustd` files come from your own IPSW and must be on the phone first; [section 6.6 of the do-it-yourself guide](docs/do-it-yourself.md#66-release-archive) lists every step. To build everything from source instead, follow the rest of [docs/do-it-yourself.md](docs/do-it-yourself.md).

## Highlights

- Native execution: a static loader maps the app and Apple's shared cache, applies fixups and arm64e pointer signing, and replaces Apple's `libsystem_kernel` with an implementation on top of Linux system calls.
- GPU rendering: Apple's CoreAnimation layer tree is redrawn each frame on the GPU through a Vulkan helper process (Mesa Turnip), with native blur, rounded corners, shadows, gradients and tab-bar vibrancy, and handed straight to Android's compositor. Standard UIKit and SwiftUI apps such as Aidoku, Reddit and Messenger scroll smoothly; in hands-on use Messenger looks like about 60 fps.
- Metal apps go through a plugin to the same helper. This release adds multiple render targets and more pixel formats.
- HTTPS works with normal iOS certificate checking: Apple's own `trustd` from your IPSW runs in a separate sandboxed process.
- `WKWebView` works in part: WebKit's WebContent and Networking helper processes start and many pages load.
- Touch, the iOS keyboard, Dark Mode, per-app data folders and a per-app keychain work.
- Cold start to the first frame takes about 1.6 s for Aidoku and 3 s for Reddit.
- The Android launcher app lists your staged apps, shows each app full screen with an optional frame-rate indicator in the corner, shows device and storage status, and can import files into an app.

## App compatibility

| Status | Apps |
|---|---|
| Works | Aidoku, AIDA64 |
| Mostly works | Reddit, Messenger, OpenCode, Feather |
| Partial | Telegram 13.5, YouTube, Yattee, Speedtest, DuckDuckGo, Overcast, Claude, ChatGPT, Gemini |
| Broken | Discord (sign-in), Spotify, Spotube 5 and 6 |

Several entries were last checked on an earlier internal build. Details, versions and known problems per app are in [docs/app-status.md](docs/app-status.md). Apps not in this table have not been tried; they may work, partly work or fail.

## Known issues

- Only one phone has been tested. Other phones may need small code changes, and only KernelSU root is supported.
- The CPU renderer, the only option without an Adreno GPU, is slower than the GPU renderer and has no UIKit animations, sound or video.
- Web views are the weakest area. Discord's sign-in captcha is always blank. DuckDuckGo pages can stay blank, and the app can freeze after about two minutes.
- Speedtest runs its interface but never starts the download measurement.
- Overcast froze in its Settings pages.
- Spotify exits about 6 s after launch with an uncaught exception.
- Apps with their own rendering engine (Flutter, Compose Multiplatform) draw nothing yet.
- Sign-in fails in apps that need Apple DeviceCheck or App Attest, such as ChatGPT. iCloud and push notifications are not available.
- Sound output and hardware video decoding are off by default because playback has not been verified on the phone.
- Screens that use effects the GPU path does not support yet are partly drawn on the CPU and drop frames. Frame rate varies a lot between apps and screens.
- The iOS 26 Liquid Glass look is turned off; apps use the classic appearance.
- Copy and paste between Android and iOS apps is not verified.
- One iOS app runs at a time. The launcher stops the running app before it starts another.
- Apps run in a portrait iPhone-sized frame. Rotation is untested, and Android accessibility services such as TalkBack cannot read iOS apps yet.
- The Metal implementation is incomplete; an unsupported call can lose part of a frame or crash an app.

## Safety

- ioswine needs root, and you are running reverse-engineered system code as root. Use a spare phone if you can.
- All files go under `/data/local/tmp/ioswine`. Nothing on the system partitions is changed, and the phone's GPU driver is not replaced.
- While an app runs, SELinux is switched to permissive. It is set back to enforcing when the app stops.
- Apps that use WebKit run under a separate non-root user ID. Others run as root.
- Each app gets its own data folder, but this is not a security boundary between apps. Do not run apps you do not trust.
- Signing in to real accounts is at your own risk.
- Run logs stay on the phone under `/data/local/tmp/ioswine`. They can contain app names, host names and other details of what you did; read them before attaching one to a bug report.

## In development

Not part of this release: an "Intensive Logging" switch in the launcher's settings and quick toggles, and more detailed diagnostics for blank web views.

## Downloads and checksums

The release page has two files: `ioswine-v0.1.0-android-arm64.zip` (runtime, launcher APK, installer and licenses) and `ioswine-v0.1.0-metal-helper-source.tar.gz`, the complete source of the GPU helper binary as required by its GPL license. Their SHA-256 values are listed on the release page. Inside the zip, `SHA256SUMS` covers every file.
