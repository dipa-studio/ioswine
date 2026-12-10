# Do it yourself

Supply your own iOS firmware and app bundles. The release does not include Apple's iOS shared cache, framework resources, `trustd` or certificates. The source and runtime also use separately licensed components; see [third-party notices](../THIRD_PARTY_NOTICES.md).

This guide covers the whole path: what you need, how to get the Apple files, how to stage apps, how to build every component from source, how to install it on the phone, how to run and remove it, and what to do when something fails.

There are two ways to get the ioswine binaries onto the phone:

- **Release archive.** Download the release zip and run its installer. You still need sections 1 to 3, 6.6 and 7 of this guide, because the archive does not contain any Apple files or apps. Section 2 uses `tools/mksysroot.sh` from the source repository, so clone it too; you don't need to build anything.
- **From source.** Build everything yourself (section 5) and install it with `tools/release.sh` (sections 6.1 to 6.5).

Both paths use the same layout and the same Apple files on the phone, so the Apple files you stage once serve either path.

## Contents

1. [What you need](#1-what-you-need)
2. [Get the Apple files](#2-get-the-apple-files)
3. [Get apps](#3-get-apps)
4. [Connect the phone](#4-connect-the-phone)
5. [Build from source](#5-build-from-source)
6. [Install on the phone](#6-install-on-the-phone)
7. [Run apps](#7-run-apps)
8. [Test without a phone](#8-test-without-a-phone)
9. [Troubleshooting](#9-troubleshooting)

## 1. What you need

### Phone

ioswine was developed and tested on one phone: a Xiaomi 12 Pro (2201122G, Snapdragon 8 Gen 1, Adreno 730 GPU) running Android 16 with a 5.10 kernel, rooted with KernelSU. That phone is not a requirement. Other phones that meet the requirements below are expected to work, but none has been tried yet, and some may need small phone-specific code changes.

#### Root: required, KernelSU only for now

Root is essential. Every install step and every launch runs as root, and the launcher app calls `su -c`.

This release supports **KernelSU only**. `tools/launch.sh` hardcodes KernelSU's BusyBox at `/data/adb/ksu/bin/busybox` and uses it for `flock`, `setuidgid` and `awk`. Magisk, APatch and other root solutions put BusyBox elsewhere, so they would need a small change to `launch.sh` before they work. Without that BusyBox, `launch.sh` refuses the GPU renderer, the `trustd` HTTPS path and WebKit.

#### CPU

The CPU must support **ARMv8.3 pointer authentication (PAC)**. iOS system code is built for arm64e and uses PAC instructions throughout; on a CPU without them it crashes with an illegal instruction. The kernel must use **4 KiB or 16 KiB pages**.

Check both on your phone:

```sh
tools/dev.sh info
```

The output must contain `paca=yes` and `pacg=yes` (from the `Features` line of `/proc/cpuinfo`), and `pagesize=4096` or `pagesize=16384`. Without `tools/dev.sh`, run `adb shell grep -m1 Features /proc/cpuinfo` and `adb shell getconf PAGESIZE`.

As a rough guide, Armv9-era chips generally have PAC: Snapdragon 8 Gen 1 and newer, Dimensity 9000 and newer, Exynos 2200 and newer, Tensor G3 and newer. Many chips with Cortex-X1 or Cortex-A78 big cores do not, for example Snapdragon 888 and Tensor G1 and G2. Trust the check above over this list.

#### GPU and renderer

ioswine has two renderers. Choose one under **Settings** in the launcher.

| | GPU renderer | CPU renderer |
| --- | --- | --- |
| How it draws | iOS Metal calls go to a Mesa Turnip Vulkan driver built for Qualcomm's KGSL kernel driver (`-Dvulkan-drivers=freedreno -Dfreedreno-kmds=kgsl`) | Apple's QuartzCore renders on the CPU |
| Phones | Snapdragon with an Adreno GPU. Turnip supports most recent Adreno generations; only the Adreno 730 has been tested | Any phone that meets the CPU requirement, including MediaTek, Exynos and Tensor |
| Experience | Higher frame rate, less CPU load | Works, but lower frame rate, more CPU load and more battery use |
| Extras | OpenGL ES, audio, video playback and clipboard sync bridges available | `launch.sh` turns off the OpenGL ES, audio, video playback and clipboard sync bridges |

`launch.sh` uses the GPU renderer whenever a GPU payload is selected (section 6.4) and the renderer is not set to CPU. On a phone without an Adreno GPU, set the renderer to **CPU** in Settings, or skip the GPU payload entirely.

**Minimal CPU-only install.** Plain `tools/release.sh` (section 6.2) builds and installs only the loader, `libsystem_kernel.dylib`, `tls_sites.bin`, `launch.sh` and a launcher APK built without GPU support; that APK always uses the CPU renderer. It needs neither Rust nor the Turnip build. Together with the Apple files (section 6.1), the `trustd` stage for HTTPS (section 6.3) and your apps (section 6.5), that is a complete CPU-only install. One limit: WebKit needs a selected payload from `tools/release.sh --stage-classic-gpu`, even with the CPU renderer. Staging that payload on a non-Adreno phone and using it with the CPU renderer should work but has not been tried.

#### Other requirements

| Requirement | Why |
| --- | --- |
| arm64 (AArch64) Android | iOS app code runs directly on the CPU. There is no emulation. |
| Android 16 | The only version tested. Other recent versions are untested and may need changes. |
| `setenforce` works | The launcher switches SELinux to permissive while an app runs and back to enforcing afterwards. |
| `/system/bin/unshare -m` works | The `trustd` jail uses a private mount namespace. |
| Free space on `/data` | About 6 GB for the shared cache, plus the sysroot, the apps and their data. Plan for at least 15 GB. |

**Screen sizes.** The guest screen is limited to two sizes, `1440x3200@4` and `1080x2400@3`, which match the test phone. `launch.sh` rejects any other `IOSWINE_SCREEN` value, and the launcher only offers these two (`SCREENS` in `android/surface/src/server/SurfaceModel.java`). On a phone with a different panel, the launcher scales the guest screen to fit; supporting the native resolution would need a code change in both places.

Use a spare phone if you have one. Nothing is written outside `/data/local/tmp/ioswine` and the launcher app, but you are running reverse-engineered system code as root.

### PC

A Linux x86-64 PC. The build uses the NDK's `linux-x86_64` prebuilt toolchains. No Mac, Xcode or Apple SDK is needed. The versions below are the ones a build from a fresh clone was verified with.

| Tool | Used for | Verified with |
| --- | --- | --- |
| `adb` (platform-tools) | All device access; `tools/dev.sh` wraps it | |
| Android NDK r28c (`28.2.13676358`) | Loader, Android helpers, APK native code, `ld64.lld` for Mach-O linking (it ships with the stock NDK) | r28c |
| Android SDK `platforms;android-34` and `build-tools;34.0.0` | APK packaging (`aapt2`, `d8`, `zipalign`, `apksigner`) | 34 |
| JDK 17 (`java`, `javac`, `keytool`) | APK classes and the signing key | 17 |
| Clang with AArch64 Darwin, arm64e and Objective-C support, plus `llvm-objdump`, `llvm-readobj`, `llvm-nm`, `llvm-as` on `PATH` | Mach-O guest code and `tools/check_lsk.sh` | `/usr/bin/clang`, LLVM 23 |
| Bash, GNU Make, a host C/C++ compiler, GNU `patch`, `flock`, coreutils, `file`, `xxd`, `zip`, `unzip`, `tar` | Builds | GNU Make 4.4 |
| Git 2.49 or newer | The Metal helper clones its two dependencies with `git clone --revision` | 2.56 |
| Rust 1.98 or newer with the `aarch64-linux-android` target, CMake, Ninja | Metal helper | Rust 1.100 |
| `curl`, `xz`, Meson, Ninja, `pkgconf`, `flex`, `bison`, `glslangValidator` and a few Python modules | Turnip Vulkan driver for the GPU renderer | Meson 1.12.1 |
| Python 3 with NumPy | `gen/tls_sites.py` (TLS patch table) | Python 3.14, NumPy 2.5 |
| [`ipsw`](https://github.com/blacktop/ipsw) 3.1.7xx or newer, `7z` (7-Zip), `zstd` (optional) | Apple file extraction | |

A full build takes about 25 minutes on one core and about 2 GB in `build/`. The sysroot needs more: the IPSW is 11 GB, the extracted sysroot about 7 GB, plus temporary disk images.

## 2. Get the Apple files

ioswine is pinned to one iOS build. The shared cache addresses, the TLS patch table and the `trustd` checksum all assume it:

| Field | Value |
| --- | --- |
| Device | iPhone17,3 (iPhone 16) |
| iOS | 26.6.2, build 23G90 |
| IPSW file name | `iPhone17,3_26.6.2_23G90_Restore.ipsw` |
| IPSW SHA-1 | `05442731f7be2b3910731766bb4f4e91b3858c95` |
| Shared cache UUID | `F216D3F4-7064-3359-8840-41C1D1A2A72E` |

Another iOS build will not work without code changes.

Everything in this section goes under `vendor-local/` in your clone. That directory is in `.gitignore`. Never commit or redistribute its contents.

### 2.1 Download the IPSW

Apple publishes restore images (IPSW files) on its own servers. Download the 23G90 image for iPhone17,3 straight from Apple. `ipsw` can look up the Apple URL for you:

```sh
mkdir -p vendor-local
ipsw download ipsw --device iPhone17,3 --build 23G90 --urls      # print the Apple URL only
ipsw download ipsw --device iPhone17,3 --build 23G90 -o vendor-local
```

Check the file before you use it:

```sh
sha1sum vendor-local/iPhone17,3_26.6.2_23G90_Restore.ipsw
# 05442731f7be2b3910731766bb4f4e91b3858c95
```

If the SHA-1 differs, you have a different build or a damaged download. Do not continue with it. The examples below use the original file name; `tools/mksysroot.sh` reads the build tag and image names from `BuildManifest.plist`.

### 2.2 Extract the dyld shared cache

The shared cache holds system library code. On 23G90 `ipsw extract --dyld` reads it from `Cryptex1,SystemOS` (`094-95368-092.dmg.aea`). ioswine maps the extracted cache directly; do not put it inside the resource sysroot.

```sh
ipsw extract --dyld --dyld-arch arm64e -o vendor-local vendor-local/iPhone17,3_26.6.2_23G90_Restore.ipsw
```

`ipsw` writes the cache to `vendor-local/23G90__iPhone17,3/`. You should get the main file `dyld_shared_cache_arm64e` and 83 numbered subcaches (`.01` to `.83`, some with `.dylddata`, `.dyldreadonly` or `.dyldlinkedit` suffixes), about 5.2 GB together. All 83 subcaches must be present; the TLS table and the loader read every one the header lists. A `.symbols` file and, after some `ipsw` commands, `.atlas` and `.a2s` files may appear too. Neither the build nor the phone needs them.

Check the UUID:

```sh
od -An -tx1 -j88 -N16 vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e | tr -d ' \n'; echo
# f216d3f470643359884041c1d1a2a72e
```

The Makefile expects the cache at this path. To keep it somewhere else, pass `DSC=/absolute/path/to/dyld_shared_cache_arm64e` to `make`, or set `IOSWINE_DSC`.

### 2.3 Build the sysroot

Frameworks load their code from the shared cache, but they also read files from disk: `Info.plist` files, string tables, asset catalogs, fonts, ICU data, feature flags. `tools/mksysroot.sh` extracts those trees from the IPSW and deletes every Mach-O binary, so the result contains data files only.

```sh
image=vendor-local/iPhone17,3_26.6.2_23G90_Restore.ipsw
tools/mksysroot.sh --dry-run "$image"   # manifest only; no decryption or disk-image extraction
tools/mksysroot.sh --plain-tar "$image"
```

The script needs `ipsw`, `7z`, `unzip`, `python3`, GNU `file`, `find` and `xargs`, and `tar`; `zstd` is optional. Besides the IPSW itself, plan for about 17 GB of free space in `build/` while it runs: the encrypted and decrypted images (about 8 GB each) exist at the same time, and the finished sysroot takes about 7.5 GB plus about 4.3 GB for its archive.

What it does:

1. Selects `Manifest.OS.Info.Path` from the d47ap customer install identities for iPhone17,3. On 23G90 this is `094-97246-090.dmg.aea` (8.19 GB), not the first DMG in the ZIP or the recovery OS. `ipsw fw aea` decrypts a selected `.dmg.aea` and may need network access for its key; a selected plain `.dmg` is read directly. Allow space for both the encrypted member and its decrypted copy during this step, in addition to the IPSW.
2. Extracts `System/Library/{Frameworks,PrivateFrameworks,CoreServices,EventTimingProfiles,FeatureFlags}`, `usr/share`, and `System/Library/Fonts` plus the English keyboard lexicon if they fit its size limit, using `7z`.
3. Restores the symlinks that `7z` skips.
4. Releases the base DMG, opens the same identity's separate `Cryptex1,SystemOS` image, and installs WebCore's `Info.plist` and `.lproj` string tables at the target of the base OS's WebCore symlink. Without them, WebKit shows "localized string not found" and some apps crash. This step does not extract the dyld cache.
5. Removes the temporary images and any Mach-O binaries, checks that `Mach-O Files:` is `0`, and writes `build/sysroot-23G90.tar` for the phone. Without `--plain-tar`, the default is `.tar.zst` when host `zstd` is available, otherwise `.tar`.

The result is `build/sysroot-23G90/`. If an older extraction lacks base OS resources, the script reports it rather than reusing it. `FORCE=1 tools/mksysroot.sh --plain-tar "$image"` replaces that local tree and its archives.

`sysroot-overlay/` in the repository holds a stand-in `D47.Default.plist`. You only need it if `build/sysroot-23G90/System/Library/EventTimingProfiles/D47.Default.plist` is missing; the real file from the IPSW replaces it.

### 2.4 Extract `trustd` and the certificate store

HTTPS in iOS apps goes through Apple's `trustd` daemon, which ioswine runs in a jail next to the app. `tools/release.sh --stage-trustd` reads it from `vendor-local/trust-launch-23G90/` and checks it strictly:

- `usr/libexec/trustd` with SHA-256 `f0cc0c2de81037a4a23cf4b85c99eb38b62089bcd23fcd64badc44614386cf37`
- the complete `System/Library/Security/Certificates.bundle/`: 309 files, 290 of them `.cer` files in `Anchors/`

Both come from the main filesystem image:

```sh
out=build/tmp/trust-extract
ipsw extract --files --dmg fs \
    --pattern '.*(usr/libexec/trustd|System/Library/Security/Certificates\.bundle/.*)$' \
    -o "$out" vendor-local/iPhone17,3_26.6.2_23G90_Restore.ipsw
src=$(dirname "$(dirname "$(find "$out" -path '*/usr/libexec/trustd' -print -quit)")")
mkdir -p vendor-local/trust-launch-23G90/usr/libexec vendor-local/trust-launch-23G90/System/Library/Security
cp "$src/libexec/trustd" vendor-local/trust-launch-23G90/usr/libexec/trustd
cp -R "$(dirname "$src")/System/Library/Security/Certificates.bundle" vendor-local/trust-launch-23G90/System/Library/Security/
sha256sum vendor-local/trust-launch-23G90/usr/libexec/trustd
find vendor-local/trust-launch-23G90/System/Library/Security/Certificates.bundle -type f | wc -l   # 309
```

`ipsw` places extracted files under a per-build folder inside `$out`; the `find` above locates them wherever that is. If the pattern matches nothing, list the image with `ipsw extract --files --dmg fs --pattern '.*trustd$'` first and adjust.

### 2.5 WebKit bundle metadata (optional)

Apps that link WebKit need the framework's real `Info.plist`. In 23G90 the framework lives only in the SystemOS cryptex. The sysroot from step 2.3 keeps Apple's relative symlink `System/Library/Frameworks/WebKit.framework -> ../../../System/Cryptexes/OS/System/Library/Frameworks/WebKit.framework`, and `tools/mksysroot.sh` installs WebCore's `Info.plist` and strings at the matching Cryptexes target, but it does not add WebKit's `Info.plist`. Extract it yourself. The expected file has SHA-256 `1d0fb98025c9768141971fa71cd15ad0a14b62b0d1f7bdf15d24b5a578060aff`.

```sh
out=build/tmp/wk-extract
ipsw extract --files --dmg sys --pattern '.*Frameworks/WebKit\.framework/Info\.plist$' \
    -o "$out" vendor-local/iPhone17,3_26.6.2_23G90_Restore.ipsw
mkdir -p vendor-local/wk-23g90
cp "$(find "$out" -path '*/WebKit.framework/Info.plist' -print -quit)" vendor-local/wk-23g90/WebKit-Info.plist
sha256sum vendor-local/wk-23g90/WebKit-Info.plist
```

On the phone it goes to `root/System/Cryptexes/OS/System/Library/Frameworks/WebKit.framework/Info.plist`, the target of that symlink. Section 6.1 (from source) and section 6.6 (release archive) show the commands. Apps that don't link WebKit don't need it.

Pass the extracted file to `tests/apps/WebViewProbe/run-zeus.py` with `--plist`. That probe checks its SHA-256 and stages it as `root/System/Library/Frameworks/WebKit.framework/Info.plist` in its own test directory.

### 2.6 Resulting layout

```
vendor-local/
  iPhone17,3_26.6.2_23G90_Restore.ipsw
  23G90__iPhone17,3/
    dyld_shared_cache_arm64e
    dyld_shared_cache_arm64e.01 ... dyld_shared_cache_arm64e.83.dyldlinkedit
  trust-launch-23G90/
    usr/libexec/trustd
    System/Library/Security/Certificates.bundle/
  wk-23g90/
    WebKit-Info.plist
  apps/                      (section 3)
build/
  sysroot-23G90/             (from tools/mksysroot.sh)
```

## 3. Get apps

You need your own copy of every app you run, and the right to run it.

ioswine loads the app's own arm64 code. App Store downloads are encrypted with FairPlay and cannot run as downloaded. This project does not provide, link to or explain ways to obtain or decrypt App Store apps. If you want to run an App Store app, you need a decrypted copy that you made yourself from your own purchase, where that is legal for you. Do not share decrypted apps.

### Open-source apps

These three apps are the main test targets. Their official GitHub release IPAs are not encrypted (`cryptid 0`), so you can use them directly:

| App | Release IPA | SHA-256 of the tested IPA | Launcher key |
| --- | --- | --- | --- |
| Aidoku 0.9-4 | <https://github.com/Aidoku/Aidoku/releases/download/v0.9-4/Aidoku.ipa> | `473e28cda194e57434f2a9e3ad26abbc8f9c18784047eb0e931a51b47df8970c` | `aidoku` |
| Yattee 1.5.1 | <https://github.com/yattee/yattee/releases/download/v1.5.1/Yattee-1.5.1-iOS.ipa> | `92523775ad4b7c114ab79a23cf150d86cc5dc59a16f9006e6a4c31d8c463a589` | `yattee` |
| Feather 2.9.0 | <https://github.com/claration/feather/releases/download/v2.9.0/Feather.ipa> | `833c57d3c4bf4b4a9fe408be72e1c720cbb949f736a00286750f50e7915730ea` | `feather` |

An IPA is a zip file. The app bundle is the `Payload/<Name>.app` directory inside it. This guide uses this layout:

```sh
mkdir -p vendor-local/apps/aidoku-0.9-4
cp Aidoku.ipa vendor-local/apps/aidoku-0.9-4/
unzip -q vendor-local/apps/aidoku-0.9-4/Aidoku.ipa -d vendor-local/apps/aidoku-0.9-4/x
ls vendor-local/apps/aidoku-0.9-4/x/Payload/Aidoku.app
```

Use `yattee-1.5.1` and `feather-2.9.0` for the other two.

### How the phone finds apps

Apps are staged as complete `.app` directories directly in `/data/local/tmp/ioswine/`, next to `launch.sh`. Section 6.5 shows how.

- The launcher's Apps grid lists every directory in `/data/local/tmp/ioswine/` whose name ends in `.app` and that contains an `Info.plist` (at most 32). Symlinks are ignored.
- A bundle name may contain only `A-Z a-z 0-9 . _ -`, must not start with `.` or `-`, must not contain `..`, and is at most 128 characters.
- `Aidoku.app`, `Yattee.app` and `Feather.app` are built in. `launch.sh aidoku` runs `Aidoku.app/Aidoku`, and so on. Their data lives in `home/aidoku`, `home/yattee` and `home/feather`.
- Any other bundle runs as `launch.sh <Name>.app`. The executable comes from `CFBundleExecutable` in `Info.plist`. Its data lives in `home/bundle-<name in lower case>`.
- The executable and the bundle must not be symlinks. Keep the bundle world-readable (`chmod -R a+rX`): apps that link WebKit run as an unprivileged user that must read the bundle, the shared cache and the sysroot.

## 4. Connect the phone

Release archive users only need `adb` here: run `adb devices`, accept the prompt on the phone, and grant root to Shell in the KernelSU manager. The steps below are for the source repository.

1. Enable USB debugging on the phone and connect it.
2. Find its serial:

   ```sh
   tools/dev.sh devices
   ```

3. Create `tools/device.env` (it is gitignored):

   ```sh
   cp tools/device.env.example tools/device.env
   # edit tools/device.env and set: DEV_SERIAL=<your serial>
   ```

4. Check root:

   ```sh
   tools/dev.sh verify-device
   tools/dev.sh info
   ```

   The output should include `uid=0(root)`. If the KernelSU manager asks, grant root to the shell.

In the from-source sections, device commands go through `tools/dev.sh`. It always targets `DEV_SERIAL`, refuses destructive commands (reboot, flashing, `dd`, formatting and similar), and prints `[exit N]` after root commands. Its quoting breaks on `|` and on double quotes inside the command, so keep root commands simple and filter output on the PC.

## 5. Build from source

The recipe below was verified on a fresh clone on Linux x86-64. Run every command from the repository root.

### 5.1 Environment

```sh
# Use absolute paths. Relative paths break scripts that change directory.
# The NDK path must not contain spaces: the Makefile recipes split the compiler path.
export ANDROID_SDK_ROOT=/absolute/path/to/android-sdk
export ANDROID_NDK_HOME="$ANDROID_SDK_ROOT/ndk/28.2.13676358"
# sdkmanager "platform-tools" "ndk;28.2.13676358" "platforms;android-34" "build-tools;34.0.0"
export HOST_CLANG=/usr/bin/clang HOST_CC=/usr/bin/clang
export CARGO_TARGET_DIR="$PWD/build/metal-helper-cargo"
```

`ANDROID_SDK_ROOT` (or `ANDROID_HOME`) must contain a platform and build-tools, not only platform-tools. Put a JDK 17 on `PATH` or set `JAVA_HOME`. Set `HOST_CLANG` explicitly if the first `clang` on your `PATH` is not the one you want.

On a small machine, also set `JOBS=1 CARGO_BUILD_JOBS=1 HOSTTEST_JOBS=1 JAVA_TOOL_OPTIONS=-Xmx384m` and use `make -j1`. The verified build used these settings.

Other variables the build reads:

| Variable | Default | Meaning |
| --- | --- | --- |
| `DSC` or `IOSWINE_DSC` | `vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e` | Shared cache for `make tls-sites` (absolute path) |
| `JOBS`, `RELEASE_JOBS` | `2` | Parallel build jobs |
| `SURFACE_KEYSTORE` | `build/surface/debug.keystore` | APK signing key for `tools/release.sh` |
| `IOSWINE_TURNIP_HAL` | `build/080-turnip/turnip-ad07xx-080.so` | Turnip driver for the GPU payload |
| `IOSWINE_TRUST_ASSETS` | `vendor-local/trust-launch-23G90` | `trustd` files for `--stage-trustd` |
| `MSLC_SRC`, `CARGO_HOME`, `CARGO_TARGET_DIR` | inside `build/` and `~/.cargo` | Metal helper dependency locations (absolute paths) |
| `IOSWINE_SKIP_LSK_CHECK` | `0` | Set to `1` to skip `tools/check_lsk.sh` (not recommended) |

### 5.2 Core and launcher APK

```sh
make -j1
bash tools/check_lsk.sh

SURFACE_ALLOW_NEW_KEYSTORE=1 make -j1 surface-apk     # first build only
```

`make` builds the loader, `libsystem_kernel.dylib`, the self tests and small test binaries. It needs no Apple files.

The launcher APK (`org.ioswine.surface`) is signed with a key that lives in `build/surface/debug.keystore`. On the first build, `SURFACE_ALLOW_NEW_KEYSTORE=1` lets the build create it; without that flag, a fresh clone stops with `explicit SURFACE_KEYSTORE does not exist or is empty`. Later builds are plain `make -j1 surface-apk`. Keep the key: Android installs an update only when it is signed with the same key as the installed app. The launcher from the release archive is signed with the project's own key, so uninstall it (`adb uninstall org.ioswine.surface`) before installing a self-built one. To create the key by hand instead:

```sh
mkdir -p build/surface
keytool -genkeypair -keystore build/surface/debug.keystore -storepass android -keypass android \
    -alias ioswine-debug -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=ioswine local"
```

The alias `ioswine-debug` and password `android` are fixed by `android/surface/src/server/package.sh`. An Android Studio `androiddebugkey` does not work.

### 5.3 Guest plug-ins and Android helpers

```sh
make -j1 metal-plugin gles-plugin clipboard-runtime audio-helper vdec-helper trust-broker
make -j1 -f guest/webkit/webkit.mk webkit-helper build/guest/webkit/webkit_bridge.dylib
make -j1 -f Makefile -f tests/apps/NetProbe/trust-bridge/bridge.mk build/trust-bridge/daemon.dylib
bash tools/check_lsk.sh build/trust-bridge/daemon.dylib
bash gpu/gles-helper/build.sh --android
```

`make metal-helper` and `make gles-helper` build host binaries for tests. The phone needs the `--android` builds.

`build/trust-bridge/daemon.dylib` is ioswine's own `libsystem_kernel` variant for the `trustd` jail. It is not Apple's `trustd`, which comes from your IPSW (section 2.4).

### 5.4 Metal helper

The Metal helper needs Git 2.49 or newer, Rust 1.98 or newer, CMake, Ninja, `llvm-as` and `xxd`. Install the Android target once:

```sh
rustup target add aarch64-linux-android
```

Fetch the two pinned dependencies and the Rust crates while online, then build:

```sh
git clone --depth 1 --revision edfe6cad9d113f7647eafa46d13cfaf6fac94cd1 \
    https://github.com/UniXNU/metal2vulkan.git build/m2v-src
git clone --depth 1 --revision 878fb060f0f0b68e05c1bad7697ed31e6e5e76ee \
    https://github.com/darlinghq/mslc.git build/mslc
export MSLC_SRC="$PWD/build/mslc" CARGO_HOME="${CARGO_HOME:-$HOME/.cargo}"
CARGO_NET_OFFLINE=false cargo fetch --locked --target aarch64-linux-android \
    --manifest-path gpu/metal-helper/Cargo.toml
CARGO_NET_OFFLINE=true bash gpu/metal-helper/build.sh --android
```

If you skip the clones, `build.sh` clones the same revisions itself. The `cargo fetch` step is needed once for every new Cargo cache: an offline build with an empty cache fails with `no matching package named 'ash' found`. The script checks that `build/metal-helper-android` links only `libc.so`, `libdl.so` and `libm.so` and uses 16 KB pages. A cold build takes about 9 minutes on one core.

### 5.5 Turnip Vulkan driver (Adreno only)

The GPU renderer uses a Mesa Turnip driver. `gpu/m2v-probe/build-turnip.sh` downloads Mesa 26.3.1 from `archive.mesa3d.org`, checks its SHA-256 and cross-builds only the Freedreno Vulkan driver for KGSL. It needs `curl`, `xz`, Meson, Ninja, `pkgconf`, `flex`, `bison`, `glslangValidator` and a few Python modules. Install the modules in a separate virtual environment:

```sh
python3 -m venv --system-site-packages build/080-turnip/venv
build/080-turnip/venv/bin/python -m pip install meson==1.12.1 Mako==1.3.10 \
    MarkupSafe==3.0.4 PyYAML==6.0.3 packaging==26.4 ply==3.11
PATH="$PWD/build/080-turnip/venv/bin:$PATH" bash gpu/m2v-probe/build-turnip.sh
```

The output is `build/080-turnip/turnip-ad07xx-080.so`. Nothing is installed on the PC. The build takes about 5 minutes on one core. The build script pins the Mesa release and verifies its checksum.

### 5.6 TLS patch table

The loader patches thread-local storage access in the shared cache using a table generated from your cache. It needs the 23G90 main cache with all 83 subcaches (section 2.2) and Python 3 with NumPy:

```sh
make -j1 tls-sites
python3 gen/tls_sites.py --check build/dsc/tls_sites.bin
```

Without the cache, `make tls-sites` stops with `No rule to make target 'vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e'`. The table is specific to this cache: 10,678 entries, 85,456 bytes. The generator can also be called directly as `python3 gen/tls_sites.py <cache> <out.bin>`.

### 5.7 Host tests

```sh
make -j1 host-tests
```

This runs `tests/host/phone_launch_test.py`, every unit test in `tools/host_tests.sh` (plain and ASan/UBSan), and snapshot tests. The loader plug-in test runs only when the cache is present. `HOSTTEST_ONLY='<regexp>'` selects a subset of the unit tests.

### 5.8 Build the release payload locally

This builds the complete GPU payload, signs its APK with your key and verifies the archive, without touching a phone:

```sh
SURFACE_KEYSTORE="$PWD/build/surface/debug.keystore" RELEASE_JOBS=1 CARGO_NET_OFFLINE=true \
    bash tools/release.sh --stage-classic-gpu --dry-run
```

It prints the payload ID (the SHA-256 of its `SHA256SUMS`) and the archive path.

### 5.9 What builds what

| Payload file | Built by | Build output |
| --- | --- | --- |
| `ioswine-loader` | `make loader` | `build/ioswine-loader` |
| `libsystem_kernel.dylib` | `make lsk` | `build/libsystem_kernel.dylib` |
| `tls_sites.bin` | `make tls-sites` (needs your cache) | `build/dsc/tls_sites.bin` |
| `launch.sh` | copied from `tools/launch.sh` | |
| `System/Library/Extensions/IOSwineMetal.bundle/` | `make metal-plugin` | `build/metal-plugin/IOSwineMetal.bundle/` |
| `System/Library/Extensions/IOSwineGLEngine.bundle/` | `make gles-plugin` | `build/gles-plugin/IOSwineGLEngine.bundle/` |
| `usr/lib/ioswine/pasted.dylib` | `make clipboard-runtime` | `build/guest-pasteboard/pasted.dylib` |
| `WebKitHelper`, `usr/lib/ioswine/webkit_bridge.dylib` | `make -f guest/webkit/webkit.mk webkit-helper build/guest/webkit/webkit_bridge.dylib` | `build/tools/WebKitHelper`, `build/guest/webkit/webkit_bridge.dylib` |
| `trustd/daemon.dylib` | trust-bridge make command in 5.3 | `build/trust-bridge/daemon.dylib` |
| `android/trust-broker` | `make trust-broker` | `build/ioswine-trust-broker-android` |
| `android/audio-helper`, `android/vdec-helper` | `make audio-helper vdec-helper` | `build/android/audio_helper`, `build/android/vdec_helper` |
| `android/metal-helper` | `bash gpu/metal-helper/build.sh --android` | `build/metal-helper-android` |
| `android/gles-helper` | `bash gpu/gles-helper/build.sh --android` | `build/gles-helper/gles-helper-android` |
| `android/turnip.so` | `bash gpu/m2v-probe/build-turnip.sh` | `build/080-turnip/turnip-ad07xx-080.so` |
| `android/ioswine-surface.apk` | `tools/release.sh --stage-classic-gpu` (scanout APK, minSdk 29) | `build/classic-gpu-*/apk/ioswine-surface.apk` |

`make surface-apk` builds a different APK flavor: CPU renderer only, minSdk 34. It is what plain `tools/release.sh` installs.

### 5.10 Reproducibility

Your build will not match the release checksums byte for byte. The APK is signed with your key. The loader is built with debug information that contains checkout paths. The link order of `libsystem_kernel.dylib` comes from a `$(wildcard ...)` that depends on the locale, so two builds of the same source match only when they use the same `LC_ALL`/`LANG`. To reproduce a release file exactly you need the same source revision, toolchain and locale.

## 6. Install on the phone

Sections 6.1 to 6.5 install a build from source with `tools/dev.sh` and `tools/release.sh`. Section 6.6 installs the release archive with its own installer, using plain `adb`.

Both paths use the same ownership, so they coexist on one phone and share the Apple files and apps:

- `/data/local/tmp/ioswine` belongs to the adb shell user (UID 2000), mode 0755, so `adb push` can write into it. The release installer creates it that way if it is missing. It also accepts a shell-owned directory that the shell group may write to (for example `shell:shell 0775`) and a `root:shell` directory with group write. It rejects a symlink and a world-writable directory. A `root:root 0755` base from an older release installer is changed to the shell user (only that directory, not its contents) once all checks have passed.
- `classic-gpu/`, every payload in it and `trustd/` are real directories owned by root, mode 0700. `classic-gpu/selected` is owned by root, mode 0600. `trustd-state/` is owned by UID and GID 282, mode 0700.
- `dsc/`, `root/` and the `.app` bundles have no required owner. They must be real files and directories, not symlinks, and readable by the guest.

The release installer still never replaces a `launch.sh`, a selected payload or a launcher APK that differs from its own. To install the release archive over a source install, remove those three first (section 7.6); the Apple files and apps can stay.

Everything lives in `/data/local/tmp/ioswine/` on the phone:

```
/data/local/tmp/ioswine/
  launch.sh                  phone entry point, called by the launcher app
  ioswine-loader, libsystem_kernel.dylib, tls_sites.bin, release.txt
  dsc/                       shared cache (section 6.1)
  root/                      sysroot (section 6.1)
  trustd/                    trustd jail stage (section 6.3)
  trustd-state/              trustd data, owned by UID 282
  classic-gpu/<id>/          verified GPU payloads; classic-gpu/selected names the active one
  Aidoku.app, Yattee.app, Feather.app, <Name>.app
  home/<app>/                per-app Documents, Library, tmp
  last-run.log, runs/        logs
```

### 6.1 Push the Apple files (once)

These commands are for the from-source path. Release archive users follow section 6.6 instead.

Push the shared cache. This is about 6 GB and takes a while over USB:

```sh
c=vendor-local/23G90__iPhone17,3
tools/dev.sh root 'su 2000 mkdir -p /data/local/tmp/ioswine/dsc'
(set -e; for f in "$c"/dyld_shared_cache_arm64e "$c"/dyld_shared_cache_arm64e.[0-9]*; do
    tools/dev.sh push "$f" "dsc/${f##*/}"
done)
```

`tools/dev.sh` reads `DEV_SERIAL` from `tools/device.env`. The loop uploads the main file and numbered subcaches; the optional symbol and analysis files stay on the PC.

Push the plain tar created by `--plain-tar` in section 2.3. On a first install, verify a root-private copy, extract with ordinary `tar -xf`, then rename the archive's top folder to `root`. The launcher reads `root/System/Library`; the phone does not need zstd or `tar --strip-components`.

```sh
sum=$(sha256sum build/sysroot-23G90.tar | cut -d' ' -f1)
tools/dev.sh push build/sysroot-23G90.tar sysroot-23G90.tar
tools/dev.sh root "cd /data/local/tmp/ioswine && test ! -e root && test ! -L root && \
  mkdir -m 700 .sysroot-install && cd .sysroot-install && \
  su 2000 cat /data/local/tmp/ioswine/sysroot-23G90.tar > archive && echo $sum archive > check && \
  sha256sum -c check && rm ../sysroot-23G90.tar && tar -xf archive && \
  test -d sysroot-23G90/System/Library && mv sysroot-23G90 ../root && \
  rm archive check && cd .. && rmdir .sysroot-install"
```

The last line must end with `[exit 0]`. It refuses to overwrite an existing `root/` or reuse a previous `.sysroot-install` staging directory. Allow space on the phone for two copies of the tar during verification, and for the tar plus the extracted tree during unpacking.

For apps that link WebKit, add WebKit's `Info.plist` from section 2.5:

```sh
wk=/data/local/tmp/ioswine/root/System/Cryptexes/OS/System/Library/Frameworks/WebKit.framework
tools/dev.sh push vendor-local/wk-23g90/WebKit-Info.plist WebKit-Info.plist
tools/dev.sh root "umask 022 && mkdir -p $wk && su 2000 cat /data/local/tmp/ioswine/WebKit-Info.plist > $wk/Info.plist && rm /data/local/tmp/ioswine/WebKit-Info.plist && sha256sum $wk/Info.plist"
```

The printed hash must be `1d0fb98025c9768141971fa71cd15ad0a14b62b0d1f7bdf15d24b5a578060aff`.

### 6.2 Base install: `tools/release.sh`

```sh
tools/release.sh
```

With no options, this:

1. runs `make`, `make tls-sites` and `make surface-apk` (CPU renderer APK),
2. checks that every artifact exists and runs `tools/check_lsk.sh`,
3. writes `build/tmp/release.txt` with the git version and SHA-256 of each file,
4. pushes `ioswine-loader`, `libsystem_kernel.dylib`, `tls_sites.bin`, `release.txt`, `launch.sh` and the APK to `/data/local/tmp/ioswine/`,
5. installs the APK as root with `pm install -r --user 0` and fails unless Package Manager reports `Success`.

After this step the CPU renderer works for Aidoku, Yattee and Feather. HTTPS through `trustd` also needs section 6.3; the GPU renderer, WebKit, video playback and clipboard sync need section 6.4. On a phone without an Adreno GPU, sections 6.1, 6.2, 6.3 and 6.5 are the complete install (see "Minimal CPU-only install" in section 1).

### 6.3 `trustd` stage

```sh
tools/release.sh --stage-trustd            # add --dry-run to build and verify locally only
```

This builds the broker and the daemon kernel, checks the `trustd` checksum and the certificate store (section 2.4), packs them with a `SHA256SUMS` manifest, and pushes the archive. On the phone it verifies the archive in a root-private directory, then replaces `/data/local/tmp/ioswine/trustd` by rename. It creates `trustd-state` owned by UID 282 if needed and does not touch app data.

### 6.4 GPU payload

Skip this section on phones without an Adreno GPU. The GPU renderer needs a verified payload in `classic-gpu/`, the matching scanout APK installed, and a selection file. Build the Turnip driver (section 5.5) and fetch the Metal helper dependencies (section 5.4) first, then stage the payload:

```sh
SURFACE_KEYSTORE="$PWD/build/surface/debug.keystore" CARGO_NET_OFFLINE=true \
    tools/release.sh --stage-classic-gpu   # --dry-run: local only; --delta: push changed files only
```

The command builds every guest and Android component, the scanout APK and a manifest, and prints a 64-character payload ID and the local APK path. On the phone it unpacks the payload into `classic-gpu/<id>/`, root-owned and mode 700. It does not install the APK or select the payload.

Install that payload's APK and select it. Stop any running app first.

```sh
id=<64-character payload ID>
d=/data/local/tmp/ioswine
apk=$d/classic-gpu/$id/android/ioswine-surface.apk
tools/dev.sh root "cd $d/classic-gpu/$id && sha256sum -c SHA256SUMS"
tools/dev.sh root "pm install -r --user 0 -S \$(stat -c %s $apk) < $apk"
tools/dev.sh root "cd $d/classic-gpu && cp $id/launch.sh launch.next && chmod 755 launch.next && chown 2000:2000 launch.next && mv -T launch.next ../launch.sh"
tools/dev.sh root "cd $d/classic-gpu && umask 077 && echo $id > selected.next && chmod 600 selected.next && mv -T selected.next selected"
```

Every command must end with `[exit 0]`, and the install must print `Success`. `launch.sh` compares the installed APK byte for byte with the selected payload and refuses to start the GPU path if they differ.

To go back to the CPU renderer for later launches:

```sh
tools/dev.sh root 'rm -f /data/local/tmp/ioswine/classic-gpu/selected'
```

The CPU renderer can also be chosen per launch in the launcher's Settings while a payload stays selected.

### 6.5 Stage apps

```sh
tools/dev.sh push vendor-local/apps/aidoku-0.9-4/x/Payload/Aidoku.app Aidoku.app
tools/dev.sh root 'chmod -R a+rX /data/local/tmp/ioswine/Aidoku.app'
```

Repeat for other bundles. Staging is separate from `tools/release.sh`, which never touches app bundles or app data.

### 6.6 Release archive

The release zip, `ioswine-<version>-android-arm64.zip`, contains:

- `install.sh` and `uninstall.sh`, with their helpers in `lib/`,
- `payload/`: the tested ioswine binaries and the launcher APK, the same files as section 5.9 except `tls_sites.bin`,
- `tools/tls_sites.py`, the TLS table generator,
- `SHA256SUMS`, the licenses and this documentation.

It contains no Apple files and no apps, and the installer downloads none. `tls_sites.bin` is left out because it is derived from Apple's shared cache. The installer generates it on your PC from your own cache and checks that it matches the tested table.

The launcher APK in the archive is signed with the project's own key. It is not a Google Play build. A self-built APK is signed with your key, and Android refuses to replace an app signed with a different key. If you installed a self-built launcher before, uninstall it first: `adb uninstall org.ioswine.surface`.

#### What you need

On the PC: Python 3 with NumPy, and `adb` from recent platform-tools. No SDK, NDK or compiler.

On the phone:

- arm64, Android 10 (API 29) or newer, rooted with KernelSU (section 1). The installer requires KernelSU's BusyBox at `/data/adb/ksu/bin/busybox` with the `awk`, `flock`, `mount`, `setuidgid` and `timeout` applets.
- Root for the adb shell. In the KernelSU manager, grant root to **Shell**. The installer checks that `su -c` or `su 0` returns UID 0.
- `/system/bin/unshare`, and enough free space on `/data` for the payload, its archive and the APK. The installer checks this.

#### Stage the Apple files and apps

The installer only checks these; you put them on the phone yourself. The commands below use plain `adb` and KernelSU's `su`, so they work without the source repository. Each `root_sh` command must finish without an error message.

```sh
root_sh() { adb shell "su -c '$*'"; }   # run one command as root on the phone
```

1. Create the base directory and `dsc/` as the adb shell user, mode 0755:

   ```sh
   adb shell 'mkdir -p /data/local/tmp/ioswine/dsc && chmod 755 /data/local/tmp/ioswine /data/local/tmp/ioswine/dsc'
   ```

   If an older release installer left the base directory owned by root, give it back to the shell user first: `root_sh 'chown 2000:2000 /data/local/tmp/ioswine'`.

2. Push the shared cache: the main file and all 83 subcaches, as regular files (not symlinks).

   ```sh
   c=vendor-local/23G90__iPhone17,3
   adb push "$c"/dyld_shared_cache_arm64e "$c"/dyld_shared_cache_arm64e.[0-9]* /data/local/tmp/ioswine/dsc/
   ```

3. Push the sysroot tar from section 2.3 and unpack it to `root/` after checking its hash:

   ```sh
   sum=$(sha256sum build/sysroot-23G90.tar | cut -d' ' -f1)
   adb push build/sysroot-23G90.tar /data/local/tmp/ioswine/sysroot-23G90.tar
   root_sh "cd /data/local/tmp/ioswine && test ! -e root && test ! -L root && mkdir -m 700 .sysroot-install && cd .sysroot-install && su 2000 cat /data/local/tmp/ioswine/sysroot-23G90.tar > archive && echo $sum archive > check && sha256sum -c check && rm ../sysroot-23G90.tar && tar -xf archive && test -d sysroot-23G90/System/Library && mv sysroot-23G90 ../root && rm archive check && cd .. && rmdir .sysroot-install"
   ```

   This is the same command as in section 6.1. The installer requires `root/System/Library/Frameworks`, `PrivateFrameworks` and `CoreServices`.

4. Stage `trustd` and the certificate store from section 2.4. The installer requires `trustd/` owned by root with mode 0700, `trustd/usr/libexec/trustd` with the pinned hash, owned by root and executable (0555), and the complete `trustd/System/Library/Security/Certificates.bundle` (309 files, 290 anchors) owned by root, directories 0555 and files 0444:

   ```sh
   t=vendor-local/trust-launch-23G90
   adb push "$t"/usr/libexec/trustd /data/local/tmp/trustd-upload/trustd
   adb push "$t"/System/Library/Security/Certificates.bundle /data/local/tmp/trustd-upload/Certificates.bundle
   root_sh 'cd /data/local/tmp/ioswine && test ! -e trustd && mkdir -m 700 trustd && mkdir -p trustd/usr/libexec trustd/System/Library/Security && su 2000 cat /data/local/tmp/trustd-upload/trustd > trustd/usr/libexec/trustd && cp -R /data/local/tmp/trustd-upload/Certificates.bundle trustd/System/Library/Security/ && chown -R 0:0 trustd && find trustd -type d -exec chmod 555 {} + && find trustd -type f -exec chmod 444 {} + && chmod 555 trustd/usr/libexec/trustd && chmod 700 trustd && rm -rf /data/local/tmp/trustd-upload && sha256sum trustd/usr/libexec/trustd'
   ```

   The printed hash must be `f0cc0c2de81037a4a23cf4b85c99eb38b62089bcd23fcd64badc44614386cf37`. The `trustd` broker and its kernel come with the release payload; `trustd/` holds only Apple's files.

5. For apps that link WebKit, add WebKit's `Info.plist` from section 2.5:

   ```sh
   adb push vendor-local/wk-23g90/WebKit-Info.plist /data/local/tmp/WebKit-Info.plist
   root_sh 'umask 022 && wk=/data/local/tmp/ioswine/root/System/Cryptexes/OS/System/Library/Frameworks/WebKit.framework && mkdir -p $wk && su 2000 cat /data/local/tmp/WebKit-Info.plist > $wk/Info.plist && rm /data/local/tmp/WebKit-Info.plist && sha256sum $wk/Info.plist'
   ```

   The installer checks the hash if the file is present and prints a warning if it is missing. It follows the sysroot's `Cryptexes` symlinks for WebKit and WebCore only while they stay inside `root/`.

6. Stage your apps (section 3), the same way as in section 6.5:

   ```sh
   adb push vendor-local/apps/aidoku-0.9-4/x/Payload/Aidoku.app /data/local/tmp/ioswine/Aidoku.app
   adb shell 'chmod -R a+rX /data/local/tmp/ioswine/Aidoku.app'
   ```

   The installer only warns when no `.app` is staged, so you can also add apps later.

#### Install

Unpack the zip on the PC and run the installer from its folder:

```sh
./install.sh --cache /path/to/vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e
./install.sh --cache PATH --dry-run       # all checks, no changes on the phone
./install.sh --cache PATH --serial SERIAL # pick one of several phones
```

`--cache` names the main cache file on the PC, next to its 83 subcaches. Instead of `--cache` you can set `IOSWINE_DSC`, and instead of `--serial` you can set `ANDROID_SERIAL`. Without either, `adb` must see exactly one authorized phone.

The installer:

1. checks every file of the release against `SHA256SUMS`,
2. generates `tls_sites.bin` from your cache with `tools/tls_sites.py` (this also happens with `--dry-run`) and stops if it differs from the tested table,
3. checks the phone: arm64, API 29 or newer, root for the adb shell, KernelSU BusyBox, `unshare`, free space on `/data`, and the files from the steps above, including the cache UUID, all 83 subcaches and the `trustd` hashes and modes,
4. streams the payload straight into a root-private directory, verifies it again on the phone and publishes it as `classic-gpu/<payload ID>`,
5. creates `trustd-state/` (UID 282, mode 0700) if needed, installs the launcher APK for Android user 0, installs `launch.sh` (owned by the shell user, mode 0755, as in a source install) and selects the payload,
6. records what it created in `classic-gpu/.gh-release-v1`.

It does not overwrite things it did not create. It stops if a different `launch.sh` exists, if another payload is selected, if a different launcher APK is installed, if another release owns the installation, or if an app is running. Running it again with the same release is safe. Without `--dry-run` it creates `/data/local/tmp/ioswine` if needed; `--dry-run` changes nothing, so the directory and your Apple files must already be there.

When it prints `Selected <payload ID>`, open the **ioswine** app on the phone, grant it root and launch an app (section 7).

#### Uninstall a release

```sh
./uninstall.sh                     # lists what it will remove, then asks you to type yes
./uninstall.sh --dry-run           # list only
./uninstall.sh --yes               # no question, for scripts
./uninstall.sh --serial SERIAL     # or set ANDROID_SERIAL
```

It removes only what the installer recorded as its own: the payload in `classic-gpu/`, `classic-gpu/selected`, `launch.sh`, the launcher app together with its Android app data, and `trustd-state/` and `classic-gpu/` if they are empty. It keeps the Apple files (`dsc/`, `root/`, `trustd/`), your `.app` bundles and the app data in `home/`. Stop the running app first. Section 7.6 shows how to remove the rest.

## 7. Run apps

### 7.1 Surface launcher

Open the **ioswine** app on the phone. The first time, the root manager asks to grant it root; allow it.

- **Apps** shows Aidoku, Yattee, Feather and every staged bundle. Tap one, then **Launch**.
- **Status** shows the device, the selected payload (Runtime Candidate), the last launch, **Force Stop session** and **Live Logs**, the tail of `last-run.log`.
- **Settings** has the renderer (GPU or CPU; choose CPU on phones without an Adreno GPU), Guest Resolution, Liquid Glass (CPU renderer only), the Viewer options, the runtime bridges (Apple trustd HTTPS, Yattee Video Playback, Clipboard Sync) and per-app storage.

While an app runs, tap the FPS pill for quick toggles.

### 7.2 Launch from the PC

With the launcher open, `launch.sh` can be started over adb. From the source repository:

```sh
tools/dev.sh run launch.sh              # Aidoku
tools/dev.sh run launch.sh yattee
tools/dev.sh run launch.sh feather
tools/dev.sh run launch.sh Telegram.app # any staged bundle
```

Without the repository, run it as root over plain adb, for example `adb shell "su -c '/data/local/tmp/ioswine/launch.sh yattee'"`.

A wrong key or a missing bundle exits before the running app, its log or its data are touched.

The launcher also accepts broadcasts from `adb shell` (they need the `DUMP` permission, which the shell has). These use the same path and settings as the Launch button:

```sh
adb shell am broadcast -n org.ioswine.surface/.AutomationReceiver -a org.ioswine.surface.action.LAUNCH --es bundle Aidoku.app
adb shell am broadcast -n org.ioswine.surface/.AutomationReceiver -a org.ioswine.surface.action.LAUNCH --es bundle Aidoku.app --es renderer cpu --es screen 1080
adb shell am broadcast -n org.ioswine.surface/.AutomationReceiver -a org.ioswine.surface.action.STATUS
adb shell am broadcast -n org.ioswine.surface/.AutomationReceiver -a org.ioswine.surface.action.STOP
```

Results appear as the broadcast result and in logcat under the tag `ioswine-auto`.

Useful environment variables for `launch.sh` (the launcher sets most of them from Settings):

| Variable | Values | Effect |
| --- | --- | --- |
| `IOSWINE_RENDERER` | `auto`, `gpu`, `cpu` | `auto` and `gpu` use the GPU renderer when a GPU payload is selected, otherwise the CPU renderer. `cpu` forces the CPU renderer and turns off the OpenGL ES, audio, video playback and clipboard sync bridges |
| `IOSWINE_SCREEN` | `1440x3200@4`, `1080x2400@3` | Guest screen geometry |
| `IOSWINE_TRUSTD` | `0`, `1` | HTTPS certificate checks through Apple's `trustd` |
| `IOSWINE_WEBKIT` | `auto`, `0`, `1` | WebKit for apps that link it; `0` disables it |
| `IOSWINE_YATTEE_PLAYBACK` | `0`, `1` | Yattee video through the GLES and audio helpers (GPU payload only) |
| `IOSWINE_LIQUID_GLASS` | `0`, `1` | iOS 26 Liquid Glass look (CPU renderer only, experimental) |

Invalid values stop the launch before anything is changed.

### 7.3 Logs

| Location on the phone | Content |
| --- | --- |
| `/data/local/tmp/ioswine/last-run.log` | Current or last run: launcher checks, guest output, crash reports (`[lsk CRASH]`), the `trustd` log |
| `/data/local/tmp/ioswine/runs/run-*.log` | Archived runs, the newest 500 |
| `/data/local/tmp/ioswine/release.txt` | Version and checksums of the base install |
| logcat tag `ioswine-auto` | Automation broadcast results |

Fetch a log:

```sh
tools/dev.sh pull /data/local/tmp/ioswine/last-run.log build/
adb shell "su -c 'cat /data/local/tmp/ioswine/last-run.log'" > last-run.log   # without the repository
```

Root-owned marker files enable extra traces for later launches: `debug-net`, `debug-webkit`, `debug-profile`, `debug-hangwd` and `debug-boot-timing` in `/data/local/tmp/ioswine/`. Create one with `tools/dev.sh root 'touch /data/local/tmp/ioswine/debug-net'` and delete it to switch the trace off.

### 7.4 Stop an app

Use **Stop** in the launcher (or **Force Stop session** under Status), or the STOP broadcast above. Stop ends the guest and its helpers, archives the log and sets SELinux back to enforcing.

### 7.5 SELinux

`launch.sh` runs `setenforce 0` when a session starts, because the launcher must map the guest's shared memory. When the session ends it runs `setenforce 1`, unless another guest is still running. Stop in the launcher also sets enforcing.

Two consequences:

- If your phone normally runs permissive, it is enforcing after an ioswine session.
- If the launcher process is killed hard, SELinux can stay permissive. Check with `tools/dev.sh root getenforce` and restore with `tools/dev.sh root 'setenforce 1'`.

ioswine adds no SELinux policy rules and does not remount anything.

### 7.6 Uninstall

If you installed the release archive, run its `./uninstall.sh` first (section 6.6). It removes the payload, `launch.sh` and the launcher app and keeps your Apple files, apps and app data.

To remove everything, from either install path:

1. Stop any running app.
2. Remove the launcher app and its data:

   ```sh
   adb uninstall org.ioswine.surface
   ```

3. Delete everything else. This also deletes the Apple files, your `.app` bundles and all app data in `home/`:

   ```sh
   adb shell "su -c 'rm -rf /data/local/tmp/ioswine; setenforce 1; getenforce'"
   ```

To keep the large Apple files for a later reinstall, delete everything except `dsc/`, `root/` and `trustd/` instead. Both install paths can reuse them.

Nothing else on the phone is changed by ioswine.

## 8. Test without a phone

Host unit tests run on the PC and need no Apple files except where noted:

```sh
make -j1 host-tests      # phone_launch_test.py, tools/host_tests.sh, snapshot tests; the loader plug-in test runs only with the cache
tools/host_tests.sh      # every host unit test, plain and ASan/UBSan; HOSTTEST_ONLY='<regexp>' selects a subset
make surface-test        # launcher protocol, UI model, storage and icon tests
```

`tests/host/phone_launch_test.py` runs the real `launch.sh` against a local stand-in of the phone, including payload verification, staging and failure cases.

The repository also has qemu-user tools (`tools/qrun`, `tools/qtap`, `tools/qexplore`, `tools/qmatrix`) that run real apps on the PC for crash testing. They need a QEMU 11.1.3 build with arm64e pointer authentication support that is not published yet, so this path is not usable outside the project for now. The two other QEMU patches it needs are in `tools/qemu-11.1.3-*.patch`.

## 9. Troubleshooting

### Building

| Message | Cause and fix |
| --- | --- |
| `ERROR: Required tool 'ipsw' not found in PATH` (or `7z`, `unzip`, `python3`) | Install the tool. `tools/mksysroot.sh` needs all four. |
| `ERROR: IPSW not found at vendor-local/iPhone17,3_26.6.2_23G90_Restore.ipsw` | Pass the IPSW path as the first argument or move it there. |
| `ERROR: Found N Mach-O files in sysroot!` | Extraction did not finish cleanly. Rerun with `FORCE=1`. |
| `No rule to make target 'vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e'` | The shared cache is missing (section 2.2), or pass `DSC=...`. |
| `LSK CHECK FAILED: ...` | `libsystem_kernel.dylib` has a wrong file type, CPU subtype, install name or a dyld bind. Rebuild with a clean `build/lsk`. Check that `llvm-objdump`, `llvm-readobj` and `llvm-nm` are on `PATH`. |
| `error: Android NDK not found` or `error: NDK at ... lacks aarch64-linux-android<API>-clang` | Set `ANDROID_NDK_HOME` to an r28 NDK. |
| `error: Android SDK components missing for gradle-free APK build` | Install `build-tools;34.0.0` and `platforms;android-34`, and set `ANDROID_SDK_ROOT`. |
| `error: keytool not found` | Install a JDK and put it on `PATH`, or set `JAVA_HOME`. |
| `error: explicit SURFACE_KEYSTORE does not exist or is empty` | Create the key (section 5.2). |
| `error: keystore ... does not contain expected alias 'ioswine-debug'` | The key must use alias `ioswine-debug` and password `android`. |
| `Supply the existing presenter signing key in SURFACE_KEYSTORE` | `--stage-classic-gpu` never creates a key. Use the key from section 5.2. |
| `Build the private zeus HAL with gpu/m2v-probe/build-turnip.sh first` | Run `bash gpu/m2v-probe/build-turnip.sh`, or point `IOSWINE_TURNIP_HAL` at an existing build. |
| `Wrong dependency revision: build/m2v-src` (or `build/mslc`) | Delete that directory; the Metal helper build clones it again. |
| `no matching package named 'ash' found` | The Cargo cache is empty and the build runs offline. Run the online `cargo fetch` from section 5.4 once. |
| `git clone` rejects `--revision` | Git is older than 2.49. Update Git. |
| Make runs a compiler path that does not exist, cut at a space | `ANDROID_NDK_HOME` contains a space. Move or symlink the NDK to a path without spaces. |
| `Unexpected helper dependencies` | The Metal helper linked a shared C++ runtime. Check that `ANDROID_NDK_HOME` points to NDK r28. |
| `error: pinned 23G90 trustd SHA-256 mismatch` | `trustd` comes from another build or another image. Extract it again from the 23G90 IPSW (section 2.4). |
| `error: expected 290 anchor .cer files` or `expected 309 files in Certificates.bundle` | The certificate store is incomplete. Copy the whole `Certificates.bundle` again. |

### Installing

| Message | Cause and fix |
| --- | --- |
| `set DEV_SERIAL in tools/device.env` | Create `tools/device.env` (section 4). |
| `device <serial> not attached` | Check the cable, USB debugging and `tools/dev.sh devices`. |
| `dev.sh: refused (destructive pattern)` | `tools/dev.sh` blocks commands that look destructive. Rewrite the command. |
| `error: pm install failed` | Usually `INSTALL_FAILED_UPDATE_INCOMPATIBLE`: the installed launcher was signed with a different key. Uninstall it (section 7.6, step 2) and install again. |
| `error: SHA256SUMS does not match staged file set` or a checksum error on the phone | The upload was incomplete or changed. Run the stage command again. |

The release installer (section 6.6) prints its errors with the prefix `ioswine:`.

| Message | Cause and fix |
| --- | --- |
| `supply --cache PATH or set IOSWINE_DSC` | Pass the main cache file on the PC with `--cache`. |
| `NumPy is required to generate the TLS table` | Install NumPy for the Python that runs `install.sh`, or use a virtual environment with NumPy. |
| `missing local subcache: ...` or `the generated TLS table does not match the tested payload` | The cache on the PC is incomplete or not 23G90. Extract it again (section 2.2) and keep all 83 subcaches next to the main file. |
| `connect one authorized device or select it with --serial SERIAL` | No phone, several phones, or an unauthorized one. Check `adb devices`, then use `--serial`. |
| `grant root to the adb shell; neither su -c nor su 0 returned UID 0` | Grant root to Shell in the KernelSU manager. |
| `this release requires KernelSU BusyBox at /data/adb/ksu/bin/busybox` or `KernelSU BusyBox lacks required applet` | This release supports KernelSU only (section 1). |
| `prepare a real directory at /data/local/tmp/ioswine and stage your Apple assets` | The base directory is missing or a symlink. Run step 1 of section 6.6 and stage the Apple files. |
| `/data/local/tmp/ioswine must be a non-world-writable adb staging directory (use shell:shell 0755; found ...)` | Fix the owner and mode: `root_sh 'chown 2000:2000 /data/local/tmp/ioswine && chmod 755 /data/local/tmp/ioswine'`. |
| `root/ must be a real guest sysroot directory`, `... resolves outside the guest sysroot`, `invalid guest resource: ...`, `wrong 23G90 WebKit.framework/Info.plist` | `root/` is a symlink, a sysroot link points outside `root/`, or the WebKit or WebCore `Info.plist` is empty or wrong. Repeat steps 3 and 5 of section 6.6. |
| `missing or symlinked /data/local/tmp/ioswine/...` | A cache file, a sysroot file or a `trustd` file is missing or reached through a symlink. Repeat the matching step in section 6.6. |
| `wrong dyld cache`, `invalid 23G90 subcache table`, `incomplete guest sysroot` | `dsc/` or `root/` on the phone is wrong or incomplete (section 6.6, steps 2 and 3). |
| `stage trustd/ as a root-owned directory, mode 0700`, `wrong 23G90 trustd executable`, `incomplete 23G90 Certificates.bundle`, `invalid permissions: ...` | Repeat step 4 of section 6.6. |
| `need N KiB available on /data` | Free space on the phone. |
| `existing launch.sh differs`, `unexpected live launch.sh owner or mode`, `another payload is selected`, `a different Surface APK is installed` | Another installation, for example from source, is present and the installer leaves it alone. Remove its `launch.sh`, `classic-gpu/selected` and launcher app (`adb uninstall org.ioswine.surface`), then run the installer again. The Apple files and apps can stay. |
| `another release owns this installation; use its uninstall.sh first` | Run `uninstall.sh` from the release you installed before. |
| `stop the running guest in Surface before installing or uninstalling` or `another launch or installation holds the lock` | Stop the running app (section 7.4) and retry. |
| `unprotected classic-gpu store (expected a real root-owned directory, mode 0700)` | `classic-gpu/` has the wrong owner or mode, or is a symlink. A store from `tools/release.sh --stage-classic-gpu` is already correct; otherwise fix it with `root_sh 'chown 0:0 /data/local/tmp/ioswine/classic-gpu && chmod 700 /data/local/tmp/ioswine/classic-gpu'`. |

### Launching

These messages appear in Live Logs, `last-run.log` or the launcher's error dialog.

| Message | Cause and fix |
| --- | --- |
| `missing /data/local/tmp/ioswine/launch.sh (run release.sh)` | Run `tools/release.sh` (section 6.2). |
| `launch.sh: missing staged file: .../Aidoku.app/...` | The bundle is not staged or has the wrong name. See sections 3 and 6.5. |
| `missing or symlinked app bundle`, `missing or non-executable bundle binary`, `invalid CFBundleExecutable` | Push the real `.app` directory, not a symlink. Check the executable named in `Info.plist` and its execute bit. |
| `missing installed guest resources or DSC` | `/data/local/tmp/ioswine/root/System/Library` or `dsc/dyld_shared_cache_arm64e` is missing (section 6.1). |
| `protected KernelSU BusyBox required` or `protected GPU store and KernelSU BusyBox required` | `/data/adb/ksu/bin/busybox` is missing or not root-owned. This release supports KernelSU only; Magisk and APatch need a small change to `launch.sh` (section 1). Remove `classic-gpu/selected` to use the CPU renderer without `trustd` and WebKit. |
| `GPU helper did not start; see last-run.log` | The Metal helper or the Turnip driver failed. Turnip needs a Qualcomm Adreno GPU with the KGSL driver. On other phones, set the renderer to CPU in Settings or remove `classic-gpu/selected`. |
| Every app exits right away with an illegal instruction (`SIGILL`) | The CPU lacks pointer authentication. Check for `paca=yes` and `pacg=yes` in `tools/dev.sh info` (section 1). Such phones cannot run ioswine. |
| `invalid GPU selector`, `unprotected GPU candidate`, `GPU candidate checksum mismatch` | `classic-gpu/selected` or the payload is damaged or has wrong owner or mode. Stage and select again (section 6.4). |
| `installed presenter is not the selected scanout APK` | Install the APK from the selected payload (section 6.4). |
| `another GPU launch or guest is running` | Stop the running app first. |
| `Yattee playback requires a selected classic GPU candidate` (also OpenGL ES, AAudio, MediaCodec, Clipboard Sync) | These features need a selected GPU payload. Turn them off or select one. |
| `missing trustd Certificates.bundle`, `invalid trustd executable` | Run `tools/release.sh --stage-trustd` (section 6.3). |
| `trustd broker did not start; see last-run.log` | Look for `trustd` lines in `last-run.log`. Check that `unshare -m` works on the phone. Turn off `trustd` in Settings to continue without it. |
| `webkit: disabled reason=...` | WebKit was refused for this app. `no-candidate`: no GPU payload selected. `no-guest-uid`: UID 2990 or 2000 cannot read the bundle, cache or sysroot; run `chmod -R a+rX` on them. |
| The launcher shows only three apps, "no root" or no payload | Grant root to the ioswine app in KernelSU. A busy phone can also make the probe time out; reopen the launcher. |
| The app shows a white screen or crashes | Read `last-run.log` for `[lsk CRASH]`, `[gap]` and the last lines before exit, and see [app status](app-status.md) for known problems. Try the CPU renderer. |
| SELinux stays permissive | Run `tools/dev.sh root 'setenforce 1'` (section 7.5). |
