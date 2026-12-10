#!/usr/bin/env bash
# Lead-only; never starts an Activity or attaches to a physical display.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
mode=${1:?visual or timing}; size=${2:?1080x2400 or 1440x3200}
refresh=${3:-default}
profile=${IOSWINE_SCANOUT_PROFILE:-0}
credits=${IOSWINE_SCANOUT_CREDITS:-1}
case "$credits" in 1|2) ;; *) echo 'IOSWINE_SCANOUT_CREDITS must be 1 or 2' >&2; exit 2 ;; esac
case "$profile" in 0|1) ;; *) echo 'IOSWINE_SCANOUT_PROFILE must be 0 or 1' >&2; exit 2 ;; esac
case "$mode" in visual|timing) ;; *) exit 2 ;; esac
case "$size" in 1080x2400|1440x3200) ;; *) exit 2 ;; esac
case "$refresh" in default|60) ;; *) echo 'Private display request: default or 60' >&2; exit 2 ;; esac
tools/dev.sh verify-device
src=tests/apps/MetalDrawableProbe/paced; app=MetalDrawableProbe.app
make metal-drawable-probe
artifacts=${IOSWINE_METAL_BUILD_DIR:-$PWD/build}
for f in ioswine-loader libsystem_kernel.dylib metal-helper-android metal-plugin/IOSwineMetal.bundle/{Info.plist,IOSwineMetal}; do
    [[ -r $artifacts/$f ]] || { echo "Missing $artifacts/$f" >&2; exit 2; }
done
out=$(mktemp -d "$PWD/build/081-metal-paced-XXXXXXXX")
name=${out##*/}; dir=/data/local/tmp/ioswine/$name; bundle=System/Library/Extensions/IOSwineMetal.bundle
tag=$(python3 -c 'import secrets; print(secrets.token_hex(2))')
echo "Private $mode tag=$tag drawable=$size display_request=$refresh evidence: $out"
bash "$src/build-private.sh" "$out" "$name"
remote() {
    local receipt
    receipt=$(tools/dev.sh root "$1" | tr -d '\r') || return 1
    printf '%s\n' "$receipt"
    [[ ${receipt##*$'\n'} == '[exit 0]' ]]
}
remote "test -r /data/local/tmp/ioswine/turnip-ad07xx-080.so && su 2000 mkdir -m 700 $dir && su 2000 mkdir -p $dir/sysroot/$bundle $dir/$app"
push() { tools/dev.sh push "$1" "$name/$2"; }
push "$artifacts/ioswine-loader" loader
push "$artifacts/libsystem_kernel.dylib" kernel.dylib
push "$artifacts/metal-helper-android" helper
for f in Info.plist IOSwineMetal; do push "$artifacts/metal-plugin/IOSwineMetal.bundle/$f" "sysroot/$bundle/$f"; done
for f in Info.plist MetalDrawableProbe; do push "build/tests/apps/$app/$f" "$app/$f"; done
for f in display.jar paced.jar libscanout-test.so; do push "$out/$f" "$f"; done
push "$src/device.sh" device.sh
rc=0
remote "cd $dir && su 2000 timeout -k 3 80 sh ./device.sh $mode $size $tag $refresh $profile $credits" | tee "$out/device.log" || rc=1
for f in guest.log helper.log display.log; do tools/dev.sh pull "$dir/$f" "$out/$f" || rc=1; done
if [[ $mode == visual ]]; then
    for f in first.png middle.png last.png; do tools/dev.sh pull "$dir/$f" "$out/$f" || rc=1; done
fi
if (( rc )); then tail -n 12 "$out"/{helper,guest,display}.log; exit 1; fi
# A graceful fallback is supported in production, but is not a two-credit A/B arm.
grep -Eq "^IWM2 AHB negotiated: .* buffers=$((credits + 1))$" "$out/helper.log" || { echo "Did not negotiate $credits transaction credit(s)" >&2; exit 1; }
python3 "$src/verify.py" "$out" --tag "$tag" --mode "$mode" --size "$size" --refresh "$refresh"
if [[ $profile == 1 ]]; then python3 "$src/queue_profile.py" "$out/helper.log"; fi
