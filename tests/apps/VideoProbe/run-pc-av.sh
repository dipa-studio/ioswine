#!/usr/bin/env bash
# Lead PC replay: actual presenter shots and ISWA PCM from the same Yattee process.
set -euo pipefail
src=$(cd "$(dirname "$0")" && pwd -P)
repo=$(dirname "$(git -C "$src" rev-parse --path-format=absolute --git-common-dir)")
export QEMU=${QEMU:-$repo/build/070-batches/079-qemu-net-path/build/necp/qemu/qemu-aarch64-ios-cookie}
if [[ $# == 0 || ( $# == 1 && $1 == --check-namespace ) ]]; then
    ns=(unshare --user --map-root-user --net --pid --fork --kill-child --mount-proc
        bash "$src/run-pc-av.sh" isolated "$(readlink /proc/self/ns/net)")
    if [[ $# == 1 ]]; then exec /usr/bin/timeout -k 1 5 "${ns[@]}" "$1"; fi
    # Take the normal host-wide emulator lock *before* isolating abstract sockets.
    exec python3 "$repo/tools/qhost_lock.py" /usr/bin/timeout -k 5 300 "${ns[@]}"
fi
[[ $# -ge 2 && $1 == isolated && $(readlink /proc/self/ns/net) != "$2" ]]
# QEMU canonicalizes /proc/self/maps before comparing its PID. An inherited
# host procfs exposes host page protections instead of the guest's execute bit.
if [[ ! /proc/$$/maps -ef /proc/self/maps ]]; then
    echo 'PC A/V needs /proc mounted for its PID namespace' >&2
    exit 1
fi
if [[ $# == 3 && $3 == --check-namespace ]]; then
    echo "/proc/self/maps matches /proc/$$/maps in the private namespace"
    exit 0
fi
[[ $# == 2 ]]
python3 "$repo/tools/qhost_lock.py" --held
[[ $(ip -o link show | wc -l) == 1 ]]; ip link set lo up
umask 077
tree=$(cd "$src/../../.." && pwd -P)
mkdir -p "$tree/build"
out=$(mktemp -d "$tree/build/yattee-av-XXXXXXXX")
echo "PC A/V evidence: $out"
cd "$out"
[[ ${#out} -lt 100 ]] || { echo 'Stage path too long for Linux Unix sockets' >&2; exit 1; }
ref=$repo/build/081-yattee-mpv-profile-Q4jmgwWl/feed/clock-a.png
app=$repo/vendor-local/apps/yattee-1.5.1/x/Payload/Yattee.app
dsc=$repo/vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e
[[ $(od -An -tx1 -j88 -N16 "$dsc" | tr -d ' \n') == f216d3f470643359884041c1d1a2a72e ]]
sha256sum -c <<EOF
eed01f9d9c3bacac8861681cccfd701f589fe81dcc4bf3565731683afdf387af  $app/Yattee
83023ec712cd4cac4f544cdaf063f87403508ac3e44828bc44a4a98a1d0fca35  $app/Info.plist
082892206eba8820f33203520a7135602d0fe325e9e6bbc80091fefd72e90280  $ref
EOF
root=$out/root; bundle=System/Library/Extensions/IOSwineGLEngine.bundle
mkdir -p "$root/$bundle" home/{tmp,Documents,Library/{Preferences,Caches,'Application Support',SharedResources}}
# Select the integrated GLES plugin, even if the PC sysroot still holds 081.
shopt -s nullglob dotglob
for dir in '' /System /System/Library /System/Library/Extensions; do
    for path in "$repo/build/sysroot-23G90$dir"/*; do
        dst=$root$dir/${path##*/}; [[ -d $dst ]] || ln -s "$path" "$dst"
    done
done
cp "$repo/build/gles-plugin/IOSwineGLEngine.bundle/"{Info.plist,IOSwineGLEngine} "$root/$bundle/"
lsk=${IOSWINE_PROBE_LSK:-$repo/build/libsystem_kernel.dylib}
sha256sum "$QEMU" "$repo/build/ioswine-loader" "$lsk" "$root/$bundle/IOSwineGLEngine" \
    "$repo/build/hostpresent" "$repo/build/gles-helper/gles-helper-host" > artifacts.sha256
python3 -B "$src/generate.py" "$out/clock.mp4"
name=${out##*/}; children=()
cleanup() {
    if ((${#children[@]})); then
        kill "${children[@]}" 2>/dev/null || :
        sleep .2; kill -KILL "${children[@]}" 2>/dev/null || :; wait || :
    fi
}
trap cleanup EXIT; trap 'exit 143' TERM HUP INT
"$repo/build/gles-helper/gles-helper-host" --serve "$out/g.sock" >gles.log 2>&1 & children+=("$!")
python3 -Bu "$src/server.py" clock.mp4 --port 18780 --seconds 270 --requests 128 >url.log 2>http.log & children+=("$!")
"$repo/build/hostpresent" --socket "$name" --dir "$out" >present.log 2>&1 & children+=("$!")
(
    ready=$((SECONDS + 8))
    until [[ -S a.sock && -S g.sock && -p hostpresent.ctl ]] && grep -Fxq 'http://127.0.0.1:18780/clock.mp4' url.log; do
        (( SECONDS < ready )) || { echo 'EGL, ISWA, presenter or fixture failed to start' >&2; exit 1; }; sleep .05
    done
    cd /data/local/tmp/ioswine
    exec env -i PATH="$PATH" HOME="$out/home" TMPDIR="$out/home/tmp/" CFFIXED_USER_HOME="$out/home" \
        IPHONE_SHARED_RESOURCES_DIRECTORY="$out/home/Library/SharedResources" QEMU_CPU=max \
        IOSWINE_DSC="$dsc" IOSWINE_LSK="$lsk" IOSWINE_SYSROOT="$root" IOSWINE_TLS="$PWD/tls_sites.bin" \
        IOSWINE_VM_BACKING_TRACE="${IOSWINE_VM_BACKING_TRACE:-0}" \
        IOSWINE_GLES_PLUGIN=1 IOSWINE_GLES_HELPER_SOCK="$out/g.sock" IOSWINE_GLES_TRACE=1 \
        IOSWINE_AUDIO_REMOTEIO=1 IOSWINE_AUDIO_SOCK="$out/a.sock" IOSWINE_SURFACE_SOCKET="$name" \
        IOSWINE_SCREEN=1440x3200@4 IOSWINE_SNAPSHOT=1 IOSWINE_SNAPSHOT_SCALE=1 IOSWINE_SNAPSHOT_MS=80 IOSWINE_SNAPSHOT_NAV_RECOVERY=1 \
        IOSWINE_TOUCH=1 IOSWINE_TOUCH_TRACE=1 IOSWINE_TOUCH_DIRECT=1 IOSWINE_TOUCH_TAP_HACK=0 \
        IOSWINE_NO_ANIM=0 IOSWINE_FAKEBOARD=1 IOSWINE_RENDERS_LOCALLY=1 IOSWINE_IOKIT=1 \
        FEATUREFLAGS_DISABLED=SwiftUI/Solarium:UIKit/keyboard_oop FEATUREFLAGS_ENABLED=UIKit/UIPreferences \
        IOSWINE_KEYBOARD_LOCAL_TOUCH=1 IOSWINE_SWIFT_CACHE=1 PTHREAD_MUTEX_USE_ULOCK=1 \
        nice -n 2 "$QEMU" "$repo/build/ioswine-loader" "$app/Yattee" -_UIRemoteKeyboardsEnabled NO \
        -instancesManifest http://127.0.0.1:18780/locations.json -countryOfPublicInstances Loopback-076 \
        -batteryCellularProfile hd1080pMPVProfile -chargingCellularProfile hd1080pMPVProfile \
        -batteryNonCellularProfile hd1080pMPVProfile -chargingNonCellularProfile hd1080pMPVProfile -mpvEnableLogging YES
) >guest.log 2>&1 & guest=$!; children+=("$guest")
echo "$guest $2 $(readlink /proc/self/ns/net)" >binding
python3 -Bu "$src/../AudioProbe/remoteio/iswa_sink.py" --peer-pid "$guest" --sock "$out/a.sock" \
    --clock-windows --sessions 4 --wav "$out/audio.wav" --timeout 270 >audio.log 2>&1 & children+=("$!")
await() {
    local end=$((SECONDS + $3))
    until grep -aFq -- "$2" "$1"; do
        if (( SECONDS >= end )) || ! kill -0 "$guest"; then echo "Missing $2 in $1" >&2; return 1; fi
        sleep .1
    done
}
send() { timeout 2 sh -c 'echo "$1" > hostpresent.ctl' _ "$1"; }
await guest.log '[snapshot] frame 22 ' 95
await http.log 'GET /locations.json 200 ' 12
baseline=$(grep -acE '^\[snapshot\] frame [0-9]+ ' guest.log)
send 'tap 720 3104'
await http.log 'GET /api/v1/trending 200 ' 30
await http.log 'GET /cinema.png 200 ' 25
await guest.log "[snapshot] frame $((baseline+21)) " 35
send 'tap 720 605'
await http.log 'GET /clock.mp4 206 ' 65
# Take the first shot even if it is stale (useful failure evidence), then
# sample distinct presenter frames during the real load, with a fixed budget.
end=$((SECONDS + 30)); count=0; last=0
while (( SECONDS < end )); do
    frame=$(grep -acE '^\[snapshot\] frame [0-9]+ ' guest.log || :)
    if (( frame > last && count < 48 )); then
        last=$frame; count=$((count+1)); send "shot $out/capture-$count.png"
    fi
    kill -0 "$guest" || break; sleep .22
done
# Stop the PCM writer first so the sink can finish its current WAV packet.
kill "$guest" 2>/dev/null || :; sleep .2; kill -KILL "$guest" 2>/dev/null || :; wait "$guest" 2>/dev/null || :
for ((i=0;i<30;i++)); do
    accepted=$(grep -c '^iswa_sink: accepted session=' audio.log || :)
    ended=$(grep -c '^iswa_sink: end=' audio.log || :)
    (( ended < accepted )) || break; sleep .05
done
cleanup; children=()
python3 -B "$src/verify_pc_av.py" "$out" "$ref" \
    > "$out/result.pending"
mv "$out/result.pending" "$out/av.json"; cat "$out/av.json"
