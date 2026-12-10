#!/system/bin/sh
# Read-only shared inputs: app bundle, DSC, sysroot, TLS sites and Turnip HAL.
# All input, image, home and renderer endpoints are unique to this 0700 stage.
set -eu
umask 077
app=$1; run=$2; role=$3; shift 3
case "$app" in aidoku|feather) ;; *) exit 2;; esac
case "$run" in ''|*[!0-9a-f]*) exit 2;; esac
[ "${#run}" -eq 16 ] && [ "$(id -u)" = 2000 ] || exit 2
base=/data/local/tmp/ioswine
dir=$base/tabbar-$app-$run
cd "$dir"
[ "$(pwd -P)" = "$dir" ] && [ "$(stat -c '%a:%u' .)" = 700:2000 ] || exit 2

if [ "$role" = action ]; then
    # The repeat grant only permits two fixed round trips, in order. Never
    # accept caller-supplied coordinates or retry a possibly delivered tap.
    pid=$1; action=$2
    case "$pid" in ''|*[!0-9]*) exit 2;; esac
    [ "$(cat guest.pid)" = "$pid" ] && [ -d "allow-$pid" ] && kill -0 "$pid" || exit 2
    grep -Fxq "[tabbar-visual] accepted single guest pid=$pid" control.log || exit 2
    [ -p control/hostpresent.ctl ] || exit 2
    if [ -d "repeat-$pid" ]; then
        [ "$#" = 3 ] || exit 2
        step=$3
        case "$app:$step:$action" in
            aidoku:[13]:browse) command='tap 432 3152';;
            aidoku:[24]:library) command='tap 144 3152';;
            feather:[13]:library) command='tap 720 3152';;
            feather:[24]:sources) command='tap 240 3152';;
            *) exit 2;;
        esac
        [ "$step" = 1 ] || [ -d "sent-step-$((step-1))" ] || exit 2
        mkdir "sent-step-$step"
    else
        [ "$#" = 2 ] && [ "$app:$action" = feather:library ] || exit 2
        command='tap 720 3152'
        mkdir "sent-$action"
    fi
    timeout 3 sh -c 'printf "%s\n" "$1" > control/hostpresent.ctl' _ "$command"
    exit 0
fi

[ "$role" = run ]
scale=$1; case "$scale" in 3|4) ;; *) exit 2;; esac
mode=${2:-once}; case "$mode" in once|repeat) ;; *) exit 2;; esac
mkdir home control
export HOME=$dir/home CFFIXED_USER_HOME=$dir/home TMPDIR=$dir/home/tmp/
export IPHONE_SHARED_RESOURCES_DIRECTORY=$dir/home/Library/SharedResources
mkdir -p "$TMPDIR" "$HOME/Documents" "$HOME/Library/Application Support" \
    "$HOME/Library/Preferences" "$HOME/Library/Caches" "$IPHONE_SHARED_RESOURCES_DIRECTORY"
export IOSWINE_SYSROOT=$base/root IOSWINE_DSC=$base/dsc/dyld_shared_cache_arm64e
export IOSWINE_TLS=$base/tls_sites.bin IOSWINE_LSK=$dir/kernel.dylib
export IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=scanout IOSWINE_CA_SCENE_TRACE=1
export IOSWINE_METAL_HELPER_SOCK=$dir/iwm.sock
export IOSWINE_VULKAN_HAL=$base/turnip-ad07xx-080.so IOSWINE_METAL_SCANOUT=1
export IOSWINE_PRESENTER_UID=2000 IOSWINE_SCANOUT_SOCKET=tabbar-$app-$run
export IOSWINE_SURFACE_SOCKET=tabbar-v1-$app-$run
export IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_SNAPSHOT_SCALE=$scale
export IOSWINE_SCREEN="$((360 * scale))x$((800 * scale))@$scale"
export IOSWINE_FAKEBOARD=1 IOSWINE_RENDERS_LOCALLY=1 IOSWINE_IOKIT=1 IOSWINE_NO_ANIM=1
export IOSWINE_SWIFT_CACHE=1 IOSWINE_TOUCH=1 IOSWINE_TOUCH_DIRECT=1 IOSWINE_TOUCH_TRACE=1
export PTHREAD_MUTEX_USE_ULOCK=1
export IOSWINE_LIQUID_GLASS=0 FEATUREFLAGS_DISABLED=SwiftUI/Solarium:UIKit/keyboard_oop
export FEATUREFLAGS_ENABLED=UIKit/UIPreferences
unset IOSWINE_TIMING_RUN IOSWINE_SCROLL_RUN IOSWINE_TOUCH_SELFTEST IOSWINE_TOUCH_TAP_HACK
unset IOSWINE_METAL_COMPILER IOSWINE_SNAPSHOT_PNG

case "$app" in
    aidoku)
        bin=$base/Aidoku.app/Aidoku
        plist=$base/Aidoku.app/Info.plist
        bin_sha=9fb728032741641614d6d775becee8ec0aa5750665ad8437b00b836848b97063
        plist_sha=9b229d69d8ec71b7e52a9db40bf37e558f73c58e222d3047a24c502a4e7ed032
        ;;
    feather)
        bin=$base/Feather.app/Feather
        plist=$base/Feather.app/Info.plist
        bin_sha=d8de64675df6b8c3088341aeb481d0357796269e32837025f9dd43a75cd3ef4e
        plist_sha=9b14ec60e81b090fb96fe609a84681925383306627bf92148814f514590a495a
        ;;
esac

test -f "$bin" && test -f "$plist" && test -r "$IOSWINE_DSC" && test -r "$IOSWINE_VULKAN_HAL"
sha256sum "$bin" "$plist" loader kernel.dylib helper libscanout-test.so private-host "$IOSWINE_VULKAN_HAL" > artifacts.sha256
grep -Fxq "$bin_sha  $bin" artifacts.sha256
grep -Fxq "$plist_sha  $plist" artifacts.sha256

: > guest.log; : > helper.log; : > display.log; : > control.log
guest=; display=; helper=
cleanup() {
    for p in "$guest" "$helper" "$display"; do if [ -n "$p" ]; then kill "$p" 2>/dev/null || :; fi; done
    for p in "$guest" "$helper" "$display"; do if [ -n "$p" ]; then wait "$p" 2>/dev/null || :; fi; done
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

./helper "$IOSWINE_METAL_HELPER_SOCK" >helper.log 2>&1 & helper=$!
(
    # Exec preserves guest PID for IWM/receiver and parent-PID for private-host.
    ./private-host --dir "$dir/control" --socket "$IOSWINE_SURFACE_SOCKET" >control.log 2>&1 &
    n=0; until [ -f receiver.ready ] && [ -p control/hostpresent.ctl ] && [ -S "$IOSWINE_METAL_HELPER_SOCK" ]; do
        [ "$n" -lt 250 ] || exit 1; n=$((n+1)); sleep .05
    done
    exec ./loader "$bin" -_UIRemoteKeyboardsEnabled NO
) >guest.log 2>&1 & guest=$!
echo "$guest" > guest.pid
mkdir "allow-$guest"
if [ "$mode" = repeat ]; then mkdir "repeat-$guest"; fi
CLASSPATH=$dir/tabbar.jar app_process /system/bin org.ioswine.tests.surface.TabBarDisplay "$app" "$run" "$guest" "$scale" >display.log 2>&1 & display=$!
n=0
until [ -d stop ]; do
    kill -0 "$guest" && kill -0 "$helper" && kill -0 "$display" && [ "$n" -lt 550 ] || exit 1
    n=$((n+1)); sleep .2
done
