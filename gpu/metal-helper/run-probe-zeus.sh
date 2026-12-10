#!/usr/bin/env bash
# Exercise the guest's real CAMetalLayer without opening an Android Activity.
set -euo pipefail
cd "$(dirname "$0")/../.."
tools/dev.sh verify-device
mode=${1:-offscreen}
case "$mode" in offscreen|private-display|classic) ;; *) exit 2 ;; esac
scale=${IOSWINE_PROBE_RENDER_SCALE:-4}
case "$scale" in 3|4) ;; *) echo 'Expected IOSWINE_PROBE_RENDER_SCALE=3 or 4' >&2; exit 2 ;; esac
credits=${IOSWINE_SCANOUT_CREDITS:-1}
case "$credits" in 1|2) ;; *) echo 'Expected IOSWINE_SCANOUT_CREDITS=1 or 2' >&2; exit 2 ;; esac
if [[ $credits == 2 && ($mode == offscreen || ${SURFACE_SCANOUT_TWO_CREDITS:-0} != 1) ]]; then
    echo 'Two credits require a two-credit private display receiver' >&2; exit 2
fi
make loader lsk metal-plugin metal-drawable-probe
artifacts=${IOSWINE_METAL_BUILD_DIR:-$PWD/build}
helper=$artifacts/metal-helper-android
test -x "$helper"
base=/data/local/tmp/ioswine
run=$(mktemp -d "$PWD/build/081-metal-drawable-XXXXXXXX")
name=${run##*/}
dir=$base/$name
bundle=System/Library/Extensions/IOSwineMetal.bundle
app=MetalDrawableProbe.app
if [[ $mode == classic ]]; then
    make classic-toolbar-probe
    app=ClassicToolbarProbe.app
fi
echo "Evidence: $run"
remote() {
    local receipt
    receipt=$(tools/dev.sh root "$1" | tr -d '\r') || return 1
    printf '%s\n' "$receipt"
    [[ ${receipt##*$'\n'} == '[exit 0]' ]]
}
remote "test -r $base/turnip-ad07xx-080.so && su 2000 mkdir -m 700 $dir && su 2000 mkdir -p $dir/sysroot/$bundle $dir/$app"
push() { tools/dev.sh push "$1" "$name/$2"; }
push build/ioswine-loader loader
push "${IOSWINE_PROBE_LSK:-build/libsystem_kernel.dylib}" kernel.dylib
push "$helper" helper
push gpu/metal-helper/probe-device.sh probe-device.sh
if [[ $mode != offscreen ]]; then
    bash android/surface/tests/device/build-private-display.sh "$run" "$name"
    push "$run/display.jar" display.jar
    push "$run/libscanout-test.so" libscanout-test.so
fi
for f in Info.plist IOSwineMetal; do push "build/metal-plugin/IOSwineMetal.bundle/$f" "sysroot/$bundle/$f"; done
for f in Info.plist "${app%.app}"; do push "build/tests/apps/$app/$f" "$app/$f"; done
rc=0
remote "cd $dir && su 2000 timeout -k 3 95 env IOSWINE_SCANOUT_CREDITS=$credits sh ./probe-device.sh $mode $scale" | tee "$run/device.log" || rc=1
for f in helper.log guest.log; do tools/dev.sh pull "$dir/$f" "$run/$f"; done
if [[ $mode != offscreen ]]; then tools/dev.sh pull "$dir/display.log" "$run/display.log"; fi
if (( rc != 0 )); then
    # Preserve any independently observed frames even if a later frame never arrived.
    if [[ $mode == classic ]]; then
        for n in 1 2 3; do
            if remote "test -s $dir/classic-$n.png" >/dev/null; then tools/dev.sh pull "$dir/classic-$n.png" "$run/classic-$n.png"; fi
        done
        cat "$run/display.log"
    fi
    tail -n 10 "$run/helper.log"
    grep -aE 'declined|STOP|FATAL' "$run/guest.log" | tail -8 || :
    exit 1
fi
grep -Fq 'direct Android Vulkan HAL vk0' "$run/helper.log"
identity=$(sed -n 's/^IWM1 device: //p' "$run/helper.log" | head -n1)
[[ $identity == *'Turnip Adreno (TM) 730'*'Mesa 26.3.1'* ]]
if [[ $mode != offscreen ]]; then
    # A compatible one-credit fallback is valid in production, but must never
    # pass a test explicitly comparing the negotiated two-credit path.
    grep -Eq "^IWM2 AHB negotiated: .* buffers=$((credits + 1))$" "$run/helper.log"
fi
if [[ $mode == classic ]]; then
    grep -Fq 'PASS: three distinct classic guest patterns on private display' "$run/display.log"
    for n in 1 2 3; do tools/dev.sh pull "$dir/classic-$n.png" "$run/classic-$n.png"; done
    grep -Eq '\[ca-layers\] accepted .*backdrops=[1-9][0-9]* .*output=scanout' "$run/guest.log"
    grep -Fq 'IWM2 AHB negotiated:' "$run/helper.log"
    token=${name##*-}
    python3 tests/apps/MetalDrawableProbe/timing/blur.py --run "$token" --guest "$run/guest.log" --gpu "$run/helper.log" "$run"/classic-{1,2,3}.png
    exit 0
fi
grep -Fq "device-name=$identity registryID=" "$run/guest.log"
grep -Fq 'frontend=mslc' "$run/helper.log"
if [[ $mode == offscreen ]]; then grep -Fq 'queue-wait=success BGRA8 64x64 draws=1 store=true' "$run/helper.log"; fi
for frame in 1 2; do
    grep -Fq "frame=$frame command-status=4" "$run/guest.log"
    grep -Fq "frame=$frame drawable-pixels=4096/4096" "$run/guest.log"
done
grep -Fq 'guest-drawable-readback=ok display=unverified' "$run/guest.log"
if grep -Eq '\[(snapshot|carender)\] frame ' "$run/guest.log"; then exit 1; fi
if [[ $mode == private-display ]]; then
    grep -Fq 'IWM2 AHB negotiated:' "$run/helper.log"
    grep -Fq 'PASS: both guest drawables composed on private display' "$run/display.log"
    for f in guest-1.png guest-2.png; do tools/dev.sh pull "$dir/$f" "$run/$f"; done
    python3 tests/apps/MetalDrawableProbe/verify.py "$run/guest.log" "$run/guest-1.png" "$run/guest-2.png"
    echo 'PASS: both real Metal drawables reached the private Android display via Turnip; physical FPS unmeasured'
else
    echo 'PASS: two guest drawables on Adreno 730; display unverified'
fi
