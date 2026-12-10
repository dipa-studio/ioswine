#!/usr/bin/env bash
# Lead acceptance only. Use the same loader/LSK, cache and resource overlay
# as the successful clear-only run; stage the new bundle in a private copy.
set -euo pipefail
cd "$(dirname "$0")/../.."
make metal-plugin metal-helper metal-drawable-probe
base=${FRAME1_SYSROOT:-$PWD/build/080-metal-frame1-real-FWaeiHL3/sysroot}
run=$(mktemp -d "$PWD/build/080-metal-helper-pc-XXXXXXXX")
echo "Evidence: $run"
cp -a "$base" "$run/sysroot"
bundle=System/Library/Extensions/IOSwineMetal.bundle
install -m755 build/metal-plugin/IOSwineMetal.bundle/IOSwineMetal "$run/sysroot/$bundle/IOSwineMetal"
install -m644 build/metal-plugin/IOSwineMetal.bundle/Info.plist "$run/sysroot/$bundle/Info.plist"
sock=$run/metal.sock
build/metal-helper-host "$sock" >"$run/helper.log" 2>&1 & helper=$!
trap 'kill "$helper" 2>/dev/null || true; wait "$helper" 2>/dev/null || true' EXIT
for i in $(seq 1 100); do [[ ! -S $sock ]] || break; sleep .05; done
[[ -S $sock ]]
qid=metal-helper-${run##*-}
mode=${IOSWINE_METAL_COMPILER:-helper}
rc=0
QID="$qid" QENV="IOSWINE_SYSROOT=$run/sysroot IOSWINE_METAL_PLUGIN=1 IOSWINE_METAL_HELPER_SOCK=$sock IOSWINE_METAL_COMPILER=$mode IOSWINE_IOKIT=1 IOSWINE_RENDERS_LOCALLY=1 IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0" \
    tools/qrun 120 "$PWD/build/tests/apps/MetalDrawableProbe.app/MetalDrawableProbe" || rc=$?
cp "/data/local/tmp/ioswine/q-q$qid.log" "$run/guest.log"
grep -a 'MetalDrawableProbe:' "$run/guest.log" || true
cat "$run/helper.log"
[[ $rc == 0 || $rc == 124 ]]
for frame in 1 2; do
    grep -aqF "MetalDrawableProbe: frame=$frame command-status=4" "$run/guest.log"
    grep -aqF "MetalDrawableProbe: frame=$frame drawable-pixels=4096/4096" "$run/guest.log"
done
grep -aqF 'guest-drawable-readback=ok display=unverified' "$run/guest.log"
if grep -aqE '\[(snapshot|carender)\] frame ' "$run/guest.log"; then exit 1; fi
identity=$(sed -n 's/^IWM1 device: //p' "$run/helper.log" | head -1)
[[ -n $identity ]]
grep -aqF "device-name=$identity registryID=" "$run/guest.log"
grep -qF 'queue-wait=success BGRA8 64x64 draws=1 store=true' "$run/helper.log"
if [[ $mode == apple ]]; then grep -q 'frontend=metal2vulkan AIR' "$run/helper.log"; fi
