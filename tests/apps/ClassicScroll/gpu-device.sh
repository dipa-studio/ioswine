#!/system/bin/sh
# The entire bundle/DSC/sysroot and Turnip HAL are read-only shared inputs. All
# input, image and renderer endpoints are unique to the shell-owned test stage.
set -eu
umask 077
run=$1; role=$2; shift 2
case "$run" in ''|*[!0-9a-f]*) exit 2;; esac
[ "${#run}" -eq 16 ] && [ "$(id -u)" = 2000 ] || exit 2
base=/data/local/tmp/ioswine
dir=$(pwd -P)
case "$dir" in "$base/yattee-$run") timed=0;; "$base/scroll-$run") timed=1;; *) exit 2;; esac
[ "$(stat -c '%a:%u' .)" = 700:2000 ] || exit 2
if [ "$role" = check-receiver ]; then
    pid=$1
    [ "$timed" = 1 ] && [ "$(cat display.pid)" = "$pid" ] &&
        [ "$(tr '\000' '\n' < /proc/$pid/cmdline | head -n1)" = "iwscroll.$run" ]
    exit $?
fi

case "$role" in wait-hit|wait-end|wait-finished)
    [ "$timed" = 1 ] || exit 2
    n=0; limit=180
    if [ "$role" = wait-hit ]; then limit=75; fi  # Leave room for recorder startup inside the motion guards.
    while [ "$n" -lt "$limit" ]; do
        case "$role" in
            wait-hit) grep -Fxq "IWSCROLL/$run/hit/stream.yattee.app/174/Browsing/collection-cell" guest.log &&
                grep -q "^IWSCENE/$run/" guest.log && grep -q "^IWGPU/$run/" helper.log && exit 0;;
            wait-end) grep -Eq "^IWSCROLL/$run/end/[0-9]+/no-selection/same-switch$" guest.log && exit 0;;
            wait-finished) [ -f timing.finished ] && exit 0;;
        esac
        grep -Fq "IWSCROLL/$run/stop/" guest.log && exit 1
        n=$((n+1)); sleep .1
    done
    exit 1;;
esac

if [ "$role" = action ]; then
    # Also recheck the grant and sequence here; no caller may supply coordinates.
    pid=$1; action=$2
    case "$pid" in ''|*[!0-9]*) exit 2;; esac
    [ "$timed" = 0 ] || [ ! -e granted-once ] || exit 2
    [ "$(cat guest.pid)" = "$pid" ] && [ -d "allow-$pid" ] && kill -0 "$pid" || exit 2
    grep -Fxq "[classic-scroll] accepted single guest pid=$pid" control.log || exit 2
    [ -p control/hostpresent.ctl ] || exit 2
    case "$action" in
        home) command='tap 164 124';;
        settings) [ -d sent-home ]; command='tap 1228 572';;
        browsing) [ "$timed" = 0 ] && [ -d sent-settings ] || exit 2; command='swipe 304 2000 304 1200 1200';;
        moved) [ "$timed" = 0 ] && [ -d sent-browsing ] || exit 2; command='swipe 304 1200 304 1550 700';;
        *) exit 2;;
    esac
    mkdir "sent-$action"
    timeout 3 sh -c 'printf "%s\n" "$1" > control/hostpresent.ctl' _ "$command"
    exit 0
fi
[ "$role" = run ]
scale=$1; case "$scale" in 3|4) ;; *) exit 2;; esac
mkdir -p home; mkdir control
export HOME=$dir/home CFFIXED_USER_HOME=$dir/home TMPDIR=$dir/home/tmp/ IPHONE_SHARED_RESOURCES_DIRECTORY=$dir/home/Library/SharedResources
mkdir -p "$TMPDIR" "$HOME/Documents" "$HOME/Library/Application Support" "$HOME/Library/Preferences" "$HOME/Library/Caches" "$IPHONE_SHARED_RESOURCES_DIRECTORY"
export IOSWINE_SYSROOT=$base/root IOSWINE_DSC=$base/dsc/dyld_shared_cache_arm64e IOSWINE_TLS=$base/tls_sites.bin IOSWINE_LSK=$dir/kernel.dylib
export IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=scanout IOSWINE_CA_SCENE_TRACE=1 IOSWINE_METAL_HELPER_SOCK=$dir/iwm.sock
export IOSWINE_VULKAN_HAL=$base/turnip-ad07xx-080.so IOSWINE_METAL_SCANOUT=1 IOSWINE_PRESENTER_UID=2000 IOSWINE_SCANOUT_SOCKET=yattee-$run
export IOSWINE_SURFACE_SOCKET=yattee-v1-$run IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_SNAPSHOT_SCALE=$scale
export IOSWINE_FAKEBOARD=1 IOSWINE_RENDERS_LOCALLY=1 IOSWINE_IOKIT=1 IOSWINE_NO_ANIM=1 IOSWINE_SWIFT_CACHE=1 IOSWINE_TOUCH=1 IOSWINE_TOUCH_DIRECT=1 IOSWINE_TOUCH_TRACE=1 PTHREAD_MUTEX_USE_ULOCK=1
export IOSWINE_LIQUID_GLASS=0 FEATUREFLAGS_DISABLED=SwiftUI/Solarium:UIKit/keyboard_oop FEATUREFLAGS_ENABLED=UIKit/UIPreferences
unset IOSWINE_TIMING_RUN IOSWINE_SCROLL_RUN IOSWINE_TOUCH_SELFTEST IOSWINE_TOUCH_TAP_HACK IOSWINE_METAL_COMPILER
if [ "$timed" = 1 ]; then
    seconds=$2; case "$seconds" in 60|600) ;; *) exit 2;; esac
    [ "$(cat owner)" = "$run private $seconds" ] || exit 2
    . "$dir/revisions.env"
    export IOSWINE_SCANOUT_CREDITS=2 IOSWINE_SCANOUT_SOCKET=scroll-$run IOSWINE_SNAPSHOT_SCALE=$scale IOSWINE_TOUCH_TRACE=1
fi
app=$base/Yattee.app/Yattee
test -f "$app" && test -f "$base/Yattee.app/Info.plist" && test -r "$IOSWINE_DSC" && test -r "$IOSWINE_VULKAN_HAL"
sha256sum "$app" "$base/Yattee.app/Info.plist" loader kernel.dylib helper libscanout-test.so "$IOSWINE_VULKAN_HAL" > artifacts.sha256
grep -Fxq "eed01f9d9c3bacac8861681cccfd701f589fe81dcc4bf3565731683afdf387af  $app" artifacts.sha256
grep -Fxq "83023ec712cd4cac4f544cdaf063f87403508ac3e44828bc44a4a98a1d0fca35  $base/Yattee.app/Info.plist" artifacts.sha256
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
    # This shell execs the guest, preserving both its authorized IWM/receiver
    # PID and its parent-PID relationship to the single-peer v1 hostpresent.
    ./private-host --dir "$dir/control" --socket "$IOSWINE_SURFACE_SOCKET" >control.log 2>&1 &
    n=0; until [ -f receiver.ready ] && [ -p control/hostpresent.ctl ] && [ -S "$IOSWINE_METAL_HELPER_SOCK" ]; do
        [ "$n" -lt 250 ] || exit 1; n=$((n+1)); sleep .05
    done
    exec ./loader "$app" -_UIRemoteKeyboardsEnabled NO -instancesManifest http://127.0.0.1:9/no-instances
) >guest.log 2>&1 & guest=$!
echo "$guest" > guest.pid
mkdir "allow-$guest"
if [ "$timed" = 1 ]; then
    CLASSPATH=$dir/yattee.jar app_process /system/bin "--nice-name=iwscroll.$run" org.ioswine.tests.surface.YatteeDisplay "$run" "$guest" "$scale" "$seconds" >display.log 2>&1 & display=$!
    echo "$display" > display.pid
    while kill -0 "$display" 2>/dev/null && [ ! -d stop ]; do
        kill -0 "$guest" && kill -0 "$helper" || exit 1; sleep .2
    done
    [ ! -d stop ] || exit 1
    wait "$display"; display=
    : > timing.finished
    exit 0
fi
CLASSPATH=$dir/yattee.jar app_process /system/bin org.ioswine.tests.surface.YatteeDisplay "$run" "$guest" "$scale" >display.log 2>&1 & display=$!
n=0
until [ -d stop ]; do
    kill -0 "$guest" && kill -0 "$helper" && kill -0 "$display" && [ "$n" -lt 550 ] || exit 1
    n=$((n+1)); sleep .2
done
