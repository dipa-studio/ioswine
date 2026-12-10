# ioswine

ioswine runs unmodified iOS apps on a rooted arm64 Android phone. The app and Apple's real iOS frameworks (UIKit, SwiftUI, WebKit, QuartzCore and the rest) run unchanged and natively on the phone's CPU. The frameworks come from an iOS firmware file (IPSW) that you supply. There is no emulator and no virtual machine. ioswine replaces only the layer beneath those frameworks: the XNU system calls and Mach IPC, the system services an app talks to, and the bridges to Android's display, input, GPU and network. Unlike Wine, which reimplements Windows' libraries, ioswine keeps Apple's own libraries and swaps out the kernel interface under them, which makes it closer in spirit to WSL1.

This is a research project. Many apps start and some are pleasant to use, but crashes, freezes and blank screens are still common.

ioswine is not built around a fixed list of apps. You can try any arm64 iOS app bundle, decrypted if it came from the App Store, and the launcher lists every `.app` you copy to the phone. The apps named in these docs are simply the ones tested so far. Results vary a lot from app to app, and many apps will not work yet.

Root is required; there is no non-root mode. This release works with KernelSU only, and Magisk or APatch would need a small code change. ioswine also switches SELinux to permissive while an app runs. The developer tests it on their own everyday phone, keeping every file in one directory and never touching system partitions. If you have a spare phone, use that instead.

<!-- Demo video (Aidoku, AIDA64 and Reddit scrolling) goes here. -->

<img src="docs/screens/aida64-20261210.png" width="240" alt="The iOS AIDA64 app running on an Android phone through ioswine"> <img src="docs/screens/reddit-20261210.png" width="240" alt="The iOS Reddit app running on an Android phone through ioswine">

AIDA64 and Reddit, both iOS apps, running on an Android phone in December 2026.

## How it works

Each iOS app is one Linux process. Apart from the app itself, ioswine's kernel library and a few small plug-ins, the code in that process is Apple's, loaded from the dyld shared cache of iOS 26.6.2.

- The loader (`loader/`) is a static ELF with no libc. It maps the app and the shared cache, applies fixups, signs arm64e pointers with the process's live pointer-authentication keys, patches thread-local storage access for Linux, and installs a seccomp trap that catches raw Darwin system calls.
- `libsystem_kernel/` replaces Apple's library of the same name. It implements XNU's BSD system calls, Mach traps and Mach IPC, psynch locks, workqueues and kevent on top of Linux system calls. It also answers for the services an app looks for at startup, including launchd, FrontBoard and SpringBoard, cfprefsd, notifyd, MobileGestalt, LaunchServices, DNS-SD and a per-app keychain.
- The guest captures the CoreAnimation layer tree and sends it to a separate Android process (`gpu/metal-helper`). That helper draws it with Vulkan through a Mesa Turnip driver shipped with ioswine and passes Android hardware buffers to the presenter for display. Layers it cannot draw yet are rasterized by Apple's QuartzCore on the CPU and placed in the same spot.
- Apps that use Metal directly get a Metal device plug-in (`gpu/metal-plugin`) that forwards work to the same helper, where [metal2vulkan](https://github.com/UniXNU/metal2vulkan) translates the shaders. OpenGL ES calls go to an EGL helper (`gpu/gles-helper`).
- WebKit's WebContent and Networking processes run as separate ioswine processes. Mach ports, shared memory and IOSurfaces travel between them over Unix sockets.
- HTTPS certificate checks are answered by Apple's own `trustd` from your IPSW. It runs in its own process under a separate Android UID with no network access.
- Audio (AURemoteIO to Android AAudio) and video decoding (to Android MediaCodec) use their own helpers. Both are switched off by default in the current release.
- The Surface app (`android/surface/`, package `org.ioswine.surface`) is the Android side. It has a launcher with Apps, Status and Settings tabs, a full-screen viewer that forwards touches, file import, and hand-off of in-app browser and sign-in sheets to Android Custom Tabs. It starts each app through `tools/launch.sh` as root.

[ARCHITECTURE.md](ARCHITECTURE.md) covers the design in detail.

### Two renderers

You choose the renderer in the Surface app's Settings.

The GPU renderer is the default, and every result in these docs was measured with it. It uses Mesa's Turnip Vulkan driver, built for Qualcomm's KGSL kernel driver, so it needs a Snapdragon phone with an Adreno GPU. Turnip supports most Adreno 6xx and 7xx GPUs, but only the Adreno 730 has been tested.

The CPU renderer lets Apple's QuartzCore draw each frame on the CPU and sends the finished image to the Surface app. It does not depend on the GPU, so it should also work on phones with Mali, Xclipse or Immortalis GPUs (MediaTek, Exynos, Tensor) as long as the CPU meets the requirements below. It is clearly worse: the frame rate is lower, UIKit animations are turned off, it uses more CPU and battery, and the OpenGL ES, sound, video and clipboard bridges stay off. On a phone without an Adreno GPU, choose CPU in Settings.

## Tested on

ioswine was developed and tested on one phone: a Xiaomi 12 Pro (codename zeus, model 2201122G) with a Snapdragon 8 Gen 1 and an Adreno 730 GPU. It runs an Android 16 custom ROM on a 5.10 GKI kernel with 4 KiB pages and is rooted with KernelSU. The display is 1440x3200. The GPU renderer uses Mesa Turnip 26.3.1, loaded privately by the helper; the phone's own graphics driver is not replaced.

That is the only phone it has been tried on, not the only phone it is meant for. Other rooted phones that meet the [requirements](#requirements) should work in principle, but nobody has tried one, and small phone-specific changes may be needed. Examples from the code:

- `tools/launch.sh` expects KernelSU's BusyBox at `/data/adb/ksu/bin/busybox`.
- The guest screen comes in two sizes, 1440x3200 at 4x and 1080x2400 at 3x. Other panels are scaled to fit; a closer match would need a new entry.
- Only Android 16 has been tried.

Reports and patches from other phones are welcome.

## How different kinds of apps run

ioswine is a general compatibility layer, so any iOS app can be tried. The examples below are the apps tested so far, grouped by how they are built, because that predicts more than the app's name does. They describe the current release on the test phone with the GPU renderer. [docs/app-status.md](docs/app-status.md) has the per-app table. An app that is not listed has simply not been tried.

Plain UIKit and SwiftUI apps run best. Aidoku scrolls smoothly and AIDA64 works. Yattee and Feather passed navigation tests on earlier builds. All of them use the pre-iOS 26 look, because the Liquid Glass style stays off until it renders correctly.

Feed and chat apps mostly work. Reddit's feed scrolls all the way down, and Messenger scrolls at about 60 fps by eye. On an earlier build, Telegram 13.5 with an existing login connected and synced its chats. Logs still show occasional long frames during heavy scrolling.

Web views are the weakest area. WebKit's helper processes start, but pages often stay blank: Discord's captcha never appears, and DuckDuckGo can show empty pages and can freeze after about two minutes.

Ordinary networking through `NSURLSession` and Network.framework works, including HTTPS checked by Apple's `trustd`. Apps with their own measurement or transport code are less predictable. Speedtest's interface runs and accepts GO, but it never starts the download measurement.

Apps that draw heavily with Metal or OpenGL ES themselves, such as games, maps and video players, are the least tested. Small Metal and GLES test programs render correctly on the phone, but no game has been tried.

Some apps stop on particular screens. Overcast froze in its Settings pages, and Spotify exits about six seconds after launch.

## Requirements

To run it:

- Root. This release supports KernelSU only, because `tools/launch.sh` uses KernelSU's BusyBox at `/data/adb/ksu/bin/busybox`. Magisk or APatch would need a small change to that script.
- An arm64 CPU with ARMv8.3 pointer authentication, which Apple's arm64e system code needs. Check that the Features line of `/proc/cpuinfo` lists `paca` and `pacg`. As a rough guide, Armv9-era chips generally have it (Snapdragon 8 Gen 1 and newer, Dimensity 9000 and newer, Exynos 2200 and newer, Tensor G3 and newer). Many older flagships whose big cores are Cortex-X1 or A78, such as the Snapdragon 888 and Tensor G1 and G2, do not.
- A kernel with 4 KiB or 16 KiB pages. 64 KiB pages are not supported.
- An Adreno GPU for the GPU renderer. Other GPUs can only use the slower CPU renderer (see [Two renderers](#two-renderers)).
- About 6 GB free on `/data` for Apple's shared cache, plus room for apps.
- A Linux PC with `adb`.
- An iOS 26.6.2 (23G90) IPSW for iPhone17,3 (iPhone 16) that you download yourself. Apple's files never ship with ioswine.
- The iOS apps you want to try, as arm64 app bundles you have the right to run. App Store copies must be decrypted first.

Building from source also needs the Android NDK r28 or newer, host clang, Rust and Cargo, Meson (for Mesa), and a JDK with the Android SDK build tools.

## Quick start

The [do-it-yourself guide](docs/do-it-yourself.md) is the full walkthrough. In short:

From a release zip:

1. Download the latest zip from the [Releases](https://github.com/dipa-studio/ioswine/releases) page and unpack it.
2. Extract the shared cache and system files from your IPSW as described in [the guide](docs/do-it-yourself.md#2-get-the-apple-files).
3. Connect the phone with USB debugging enabled and run `./install.sh`. See [Install a release](docs/do-it-yourself.md#66-release-archive).
4. Copy your `.app` bundles to the phone, open the ioswine app, pick one under Apps and tap Launch.

From source:

```sh
make             # loader, libsystem_kernel.dylib and test programs
make surface-apk # the Android app
make host-tests  # unit tests on the PC, no phone needed
```

Then continue with [Build from source](docs/do-it-yourself.md#5-build-from-source) in the guide.

## Known limitations

- Only one phone, one iOS version (26.6.2, 23G90) and one GPU (Adreno 730) have been tested. Other phones may need small changes.
- Only KernelSU root is supported in this release.
- Without an Adreno GPU only the CPU renderer is available. It is slower, has no UIKit animations, and leaves sound, video, OpenGL ES and clipboard sharing off.
- Web views are often blank, and some apps freeze after a few minutes or on particular screens.
- Apps render with the classic pre-iOS 26 look. Liquid Glass is off.
- Sound and video playback are off by default and experimental.
- Services where Apple verifies the device, such as App Attest, DeviceCheck and iCloud, are out of reach. Remote push notifications are not implemented.
- Encrypted App Store downloads cannot run. Apps must be decrypted bundles.
- Apps type with the iOS on-screen keyboard. Rotation, two-finger gestures and Android accessibility (TalkBack) are untested or missing.
- Low memory, long sessions and switching between apps are not well tested.

See [app status](docs/app-status.md) for the tested versions and known limitations.

## Safety

- ioswine needs root. `tools/launch.sh` runs as root, sets SELinux to permissive when an app starts, and sets it back to enforcing once no ioswine process is left. If your phone was permissive before, it will be enforcing afterwards.
- All files live in `/data/local/tmp/ioswine`: the runtime, Apple's shared cache, your app bundles, each app's data and the run logs. The only other install is the Surface app itself. Nothing is flashed and no system partition is modified.
- While an app runs, its processes are moved to Android's foreground CPU group and given a slightly higher priority. This lasts only for the life of those processes.
- `trustd` runs under its own UID with no network. Apps that use WebKit run under a separate unprivileged UID; other apps currently run as root.
- Run logs in `/data/local/tmp/ioswine/runs/` can contain details of what the app did. Read them before sharing.

Deleting `/data/local/tmp/ioswine` and uninstalling the ioswine app removes everything.

## FAQ

### Is any Apple code included?

The repository and release zip do not distribute iOS firmware or apps. You extract Apple's frameworks from your own IPSW; they stay in `vendor-local/` on your PC (ignored by git) and in `/data/local/tmp/ioswine` on the phone. The [third-party notices](THIRD_PARTY_NOTICES.md) cover the Apple open-source portions and the small HelloTriangle test fixture.

### Do I need an iPhone or a jailbreak?

No. You need an IPSW file, not a device. Nothing runs on an iPhone.

### Does it work without root?

No. Root is needed to switch SELinux, to run helpers under separate UIDs and to place processes in the right CPU groups. A non-root mode would be a separate project.

### Will it run on my phone?

Possibly. ioswine is not tied to the Xiaomi 12 Pro, but no other phone has been tried. Check these in order:

1. The phone is rooted with KernelSU. Other root methods need a small change to `tools/launch.sh`.
2. `/proc/cpuinfo` lists `paca` and `pacg`. Without pointer authentication Apple's system code cannot run, and no setting changes that.
3. The kernel uses 4 KiB or 16 KiB pages (`getconf PAGESIZE` prints 4096 or 16384).
4. The GPU is an Adreno. If so, try the GPU renderer. If not (Mali, Xclipse, Immortalis and others), use the CPU renderer, which is slower and plainer.

If your screen is not 1440x3200 or 1080x2400, the iOS screen is scaled to fit. Android versions other than 16 have not been tried. If you get it running, or find what breaks, please open an issue or send a patch.

### Does it only run the apps in the docs?

No. Any arm64 iOS app bundle can be tried, and the launcher shows every one you stage. The apps in [docs/app-status.md](docs/app-status.md) are the ones tested so far, and many untested apps will have problems of their own.

### Can I run apps from the App Store?

Only if you have an unencrypted copy that you are allowed to run. App Store downloads are encrypted with FairPlay, and ioswine does not decrypt anything. Open-source apps such as Aidoku, Yattee and Feather publish unencrypted IPAs, which is why they were the first test targets.

## Contributing and testing

- `make host-tests` builds and runs the host unit tests in plain and ASan/UBSan variants (`tools/host_tests.sh`).
- `tools/check_lsk.sh` checks the built `libsystem_kernel.dylib` exports before it goes to a phone.
- Without a phone, apps can run under qemu-user on the PC. The tested QEMU 11.1.3 needs [the DONTFORK patch](tools/qemu-11.1.3-dontfork.patch) and [the SO_COOKIE patch](tools/qemu-11.1.3-so-cookie.patch). `tools/qrun` boots an app, `tools/qtap` drives taps and screenshots, `tools/qexplore` taps at random and records crashes, and `tools/qmatrix` runs several apps in turn and writes a summary.
- [ARCHITECTURE.md](ARCHITECTURE.md) explains the design, and [app status](docs/app-status.md) records what has been verified for each tested app.

A useful bug report names the app and its version, the ioswine release, what you did and what you expected, and includes the matching `runs/run-*.log` after you have checked it for personal data.

## Legal

ioswine is an independent interoperability project and is not affiliated with or endorsed by Apple. It does not redistribute iOS or third-party apps. You need your own copy of iOS and of every app you run, and you are responsible for following their licenses.

iOS, iPhone, Metal, Safari and other Apple product names are trademarks of Apple Inc. Android is a trademark of Google LLC. Other names belong to their owners.

## License

ioswine's own code is released under the MIT License; see [LICENSE](LICENSE). Some components carry their own licenses: the Metal helper links metal2vulkan under GPL-2.0-or-later, and the release includes a build of Mesa. See [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES.md).

Portions of the `psynch` implementation in `libsystem_kernel/src/thread.c` derive from Apple's XNU kernel synchronization code in libpthread and are covered by [APSL 2.0](LICENSES/APSL-2.0.txt).

## Acknowledgements

- [Wine](https://www.winehq.org/), which the name nods to.
- [Mesa](https://mesa3d.org/) and its Turnip Vulkan driver for Adreno GPUs.
- [metal2vulkan](https://github.com/UniXNU/metal2vulkan), forked from [steelbrain/metal2vulkan](https://github.com/steelbrain/metal2vulkan), which translates Metal for the GPU helper.
- [blacktop/ipsw](https://github.com/blacktop/ipsw), used to extract files from the IPSW.
- Apple's open-source releases, which document much of what the kernel layer has to do.
- The open-source apps used as test targets: [Aidoku](https://github.com/Aidoku/Aidoku) (GPL-3.0), [Yattee](https://github.com/yattee/yattee) (AGPL-3.0) and [Feather](https://github.com/khcrysalis/Feather) (GPL-3.0). Their published IPAs are not part of this repository.
