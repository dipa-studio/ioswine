#!/system/bin/sh
# This entire script is run as shell, after the trusted namespace bootstrap.
set -eu
umask 077
[ "$(id -u)" = 2000 ] || exit 1
role=$1; run=$2
case "$run" in ''|*[!0-9a-f]*) exit 2;; esac
base=/data/local/tmp/ioswine
stage=tabbar-yattee-$run; dir=$base/$stage
cd "$dir"
[ "${#run}" = 16 ] && [ "$(pwd -P)" = "$dir" ] && [ "$(stat -c '%a:%u' .)" = 700:2000 ] || exit 2
case "$role" in
    collect)
        set --
        for f in binding artifacts.sha256 guest.log gles.log helper.log http.log display.log control.log audio.log audio-[1-4].pcm timeline capture-*.meta capture-*.png; do
            [ ! -f "$f" ] || set -- "$@" "$f"
        done
        [ "$#" -gt 0 ] && tar czf results.tgz "$@"; exit;;
    session) ;;
    *) exit 2;;
esac
[ "$3" != "$4" ] && [ "$(readlink /proc/self/ns/net)" = "$4" ] || exit 1
mode=$5; case "$mode" in video|av) ;; *) exit 2;; esac
mkdir home control
export HOME=$dir/home CFFIXED_USER_HOME=$dir/home TMPDIR=$dir/home/tmp/ IPHONE_SHARED_RESOURCES_DIRECTORY=$dir/home/Library/SharedResources
mkdir -p "$TMPDIR" "$HOME/Documents" "$HOME/Library/Application Support" "$HOME/Library/Preferences" "$HOME/Library/Caches" "$IPHONE_SHARED_RESOURCES_DIRECTORY"
export IOSWINE_SYSROOT=$dir/root IOSWINE_DSC=$base/dsc/dyld_shared_cache_arm64e IOSWINE_TLS=$base/tls_sites.bin IOSWINE_LSK=$dir/kernel.dylib
# Like launch.sh's private overlay: leave real loader/plugin ancestors, link
# the other installed iOS resource entries read-only from the existing stage.
for path in '' /System /System/Library /System/Library/Extensions; do
    for file in "$base/root$path"/* "$base/root$path"/.[!.]* "$base/root$path"/..?*; do
        [ -e "$file" ] || [ -L "$file" ] || continue
        dst=$IOSWINE_SYSROOT$path/${file##*/}
        [ -d "$dst" ] || ln -s "$file" "$dst"
    done
done
app=$base/Yattee.app/Yattee
uuid=$(od -An -tx1 -j88 -N16 "$IOSWINE_DSC" | tr -d ' \n')
[ "$uuid" = f216d3f470643359884041c1d1a2a72e ]
export IOSWINE_VULKAN_HAL=$base/turnip-ad07xx-080.so IOSWINE_METAL_CACHE_DIR=$HOME/Library/Caches
sha256sum "$app" "$base/Yattee.app/Info.plist" "$IOSWINE_VULKAN_HAL" > artifacts.sha256
bundle=root/System/Library/Extensions/IOSwineGLEngine.bundle
sha256sum loader kernel.dylib helper gles-helper "$bundle/IOSwineGLEngine" "$bundle/Info.plist" fixture/clock.mp4 >> artifacts.sha256
grep -Fxq "eed01f9d9c3bacac8861681cccfd701f589fe81dcc4bf3565731683afdf387af  $app" artifacts.sha256
grep -Fxq "83023ec712cd4cac4f544cdaf063f87403508ac3e44828bc44a4a98a1d0fca35  $base/Yattee.app/Info.plist" artifacts.sha256
export IOSWINE_GLES_PLUGIN=1 IOSWINE_GLES_HELPER_SOCK=$dir/g.sock IOSWINE_GLES_TRACE=1
export IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=scanout IOSWINE_CA_SCENE_TRACE=1
export IOSWINE_METAL_HELPER_SOCK=$dir/iwm.sock IOSWINE_SCANOUT_SOCKET=$stage IOSWINE_PRESENTER_UID=2000
export IOSWINE_METAL_SCANOUT=0 IOSWINE_SURFACE_SOCKET=clock-input-$run IOSWINE_LIQUID_GLASS=0
export IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_SNAPSHOT_SCALE=3 IOSWINE_NO_ANIM=0
export IOSWINE_TOUCH=1 IOSWINE_TOUCH_TRACE=1 IOSWINE_TOUCH_DIRECT=1 IOSWINE_TOUCH_TAP_HACK=0
export IOSWINE_FAKEBOARD=1 IOSWINE_RENDERS_LOCALLY=1 IOSWINE_IOKIT=1 IOSWINE_SWIFT_CACHE=1 PTHREAD_MUTEX_USE_ULOCK=1
export FEATUREFLAGS_DISABLED=SwiftUI/Solarium:UIKit/keyboard_oop FEATUREFLAGS_ENABLED=UIKit/UIPreferences IOSWINE_KEYBOARD_LOCAL_TOUCH=1
export IOSWINE_AUDIO_SOCK=$dir/unbound.iswa IOSWINE_AUDIO_REMOTEIO=1
if [ "$mode" = av ]; then
    export IOSWINE_AUDIO_SOCK=$dir/clock.iswa
    sha256sum pcm-sink >> artifacts.sha256
fi
unset IOSWINE_METAL_COMPILER IOSWINE_TIMING_RUN IOSWINE_SCROLL_RUN IOSWINE_TOUCH_SELFTEST IOSWINE_SCANOUT_CREDITS
: > guest.log; : > control.log; : > timeline
guest=; display=; metal=; gles=; server=; audio=
cleanup() {
    for p in "$audio" "$guest" "$display" "$metal" "$gles" "$server"; do [ -z "$p" ] || kill "$p" 2>/dev/null || :; done
    for p in "$guest" "$display" "$metal" "$gles" "$server" "$audio"; do [ -z "$p" ] || wait "$p" 2>/dev/null || :; done
}
trap cleanup EXIT; trap 'exit 1' HUP INT TERM
CLASSPATH=$dir/clock-server.jar app_process /system/bin org.ioswine.tests.video.ClockServer fixture 18780 128 145 >http.log 2>&1 & server=$!
IOSWINE_METAL_SCANOUT=1 ./helper "$IOSWINE_METAL_HELPER_SOCK" >helper.log 2>&1 & metal=$!
./gles-helper --serve "$IOSWINE_GLES_HELPER_SOCK" >gles.log 2>&1 & gles=$!
(
    # The v1 server authenticates this exact PID before HELLO and follows its death.
    ./private-host --dir "$dir/control" --socket "$IOSWINE_SURFACE_SOCKET" >control.log 2>&1 &
    n=0
    until [ -f receiver.ready ] && [ -p control/hostpresent.ctl ] && [ -S "$IOSWINE_METAL_HELPER_SOCK" ] &&
            [ -S "$IOSWINE_GLES_HELPER_SOCK" ] && { [ "$mode" = video ] || [ -S "$IOSWINE_AUDIO_SOCK" ]; } && grep -Fxq 'loopback port=18780' http.log; do
        n=$((n+1)); [ "$n" -lt 250 ] || exit 1; sleep .05
    done
    exec ./loader "$app" -_UIRemoteKeyboardsEnabled NO -instancesManifest http://127.0.0.1:18780/locations.json \
        -countryOfPublicInstances Loopback-076 -batteryCellularProfile hd1080pMPVProfile -chargingCellularProfile hd1080pMPVProfile \
        -batteryNonCellularProfile hd1080pMPVProfile -chargingNonCellularProfile hd1080pMPVProfile
) >guest.log 2>&1 & guest=$!
if [ "$mode" = av ]; then ./pcm-sink "$IOSWINE_AUDIO_SOCK" "$guest" >audio.log 2>&1 & audio=$!; fi
mkdir "allow-$guest"
echo "$run $guest $3 $4 $uuid $mode" > binding
CLASSPATH=$dir/tabbar.jar app_process /system/bin org.ioswine.tests.surface.TabBarDisplay yattee "$run" "$guest" 3 >display.log 2>&1 & display=$!
alive() { kill -0 "$guest" "$metal" "$gles" "$server" "$display" && [ -d "allow-$guest" ]; }
await_line() {
    n=0; until grep -Fq -- "$2" "$1"; do
        alive && [ "$n" -lt "${3:-350}" ] || { echo "Missing $2 in $1" >&2; exit 1; }; n=$((n+1)); sleep .1
    done
}
capture() {
    alive || exit 1
    before=$(stat -c %s guest.log); gpu=$(stat -c %s helper.log)
    mkdir "request-$1"
    n=0; until [ -f "capture-$1.meta" ]; do alive && [ "$n" -lt 60 ] || { echo "ImageReader timeout #$1" >&2; exit 1; }; n=$((n+1)); sleep .05; done
    echo "$1 $before $gpu" >> timeline
}
tap() {
    alive && [ -p control/hostpresent.ctl ] && grep -Fxq "[tabbar-visual] accepted single guest pid=$guest" control.log || exit 1
    timeout 2 sh -c 'echo "$1" > control/hostpresent.ctl' _ "$1"
}
await_line control.log '-> INFO 1440x3200'
await_line helper.log 'IWC1 complete generation='
await_line http.log 'GET /locations.json 200 '
# Allow the anonymous account selection to install Trending in the tab bar.
sleep 2
capture 1; tap 'tap 720 3104'
await_line http.log 'GET /api/v1/trending 200 '
await_line http.log 'GET /cinema.png 200 '
sleep .5; capture 2; tap 'tap 720 605'
await_line http.log 'GET /clock.mp4 206 ' 650
await_line guest.log '[ioswine-gles] glTexSubImage2D(0, 0, 640, 360)'
# Sample on the device, before any adb pulls. Each request changes only the
# receiver's external gutter, so frozen guest content can also be diagnosed.
seq=3; while [ "$seq" -le 24 ]; do capture "$seq"; seq=$((seq+1)); sleep .30; done
# Allow the last quiet interval to reach disk, including drivers that keep the unit open.
if [ "$mode" = av ]; then
    n=0
    until grep -Fq 'finished clip-length session=' audio.log; do
        [ "$n" -lt 100 ] && alive && kill -0 "$audio" 2>/dev/null || break
        n=$((n+1)); sleep .1
    done
fi
