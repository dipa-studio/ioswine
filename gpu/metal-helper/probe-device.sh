#!/system/bin/sh
# Invoked as shell in a newly created private stage by run-probe-zeus.sh.
set -eu
umask 077
[ "$(id -u)" = 2000 ]
dir=$(pwd -P)
base=/data/local/tmp/ioswine
export HOME=$dir/home CFFIXED_USER_HOME=$dir/home TMPDIR=$dir/home/tmp/
export IPHONE_SHARED_RESOURCES_DIRECTORY=$HOME/Library/SharedResources
mkdir -p "$TMPDIR" "$HOME/Documents" "$HOME/Library/Application Support" "$HOME/Library/Preferences" \
    "$HOME/Library/Caches" "$IPHONE_SHARED_RESOURCES_DIRECTORY"
export IOSWINE_SYSROOT=$dir/sysroot IOSWINE_LSK=$dir/kernel.dylib
for resource in Library usr System/Library/CoreServices System/Library/Fonts System/Library/Frameworks System/Library/PrivateFrameworks; do
    ln -s "$base/root/$resource" "$IOSWINE_SYSROOT/$resource"
done
export IOSWINE_DSC=$base/dsc/dyld_shared_cache_arm64e IOSWINE_TLS=$base/tls_sites.bin
export IOSWINE_METAL_PLUGIN=1 IOSWINE_IOKIT=1 IOSWINE_FAKEBOARD=1 IOSWINE_RENDERS_LOCALLY=1
export IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_SURFACE_SOCKET=${dir##*/}
export PTHREAD_MUTEX_USE_ULOCK=1 FEATUREFLAGS_DISABLED=SwiftUI/Solarium
export IOSWINE_VULKAN_HAL=$base/turnip-ad07xx-080.so IOSWINE_METAL_HELPER_SOCK=$dir/iwm.sock
unset IOSWINE_METAL_COMPILER
mode=${1:-offscreen}
case "$mode" in
    private-display|classic|classic-timing)
        export IOSWINE_METAL_SCANOUT=1 IOSWINE_PRESENTER_UID=2000 IOSWINE_SCANOUT_SOCKET=${dir##*/}
        case "${IOSWINE_SCANOUT_CREDITS:-1}" in
            1|2) export IOSWINE_SCANOUT_CREDITS=${IOSWINE_SCANOUT_CREDITS:-1} ;;
            *) exit 2 ;;
        esac
        ;;
    offscreen) ;;
    *) exit 2 ;;
esac
app=MetalDrawableProbe
capture=guest
control=
if [ "$mode" = classic ] || [ "$mode" = classic-timing ]; then
    app=ClassicToolbarProbe
    capture=classic
    case ${2:-4} in 3|4) export IOSWINE_SNAPSHOT_SCALE=${2:-4} ;; *) exit 2 ;; esac
    case "$IOSWINE_SNAPSHOT_SCALE" in
        3) export IOSWINE_SCREEN=1080x2400@3 ;;
        4) export IOSWINE_SCREEN=1440x3200@4 ;;
    esac
    export IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=scanout IOSWINE_CA_SCENE_TRACE=1 IOSWINE_TIMING_RUN=${dir##*-}
    export IOSWINE_LIQUID_GLASS=0 IOSWINE_TOUCH=1
    mkdir "$dir/control"
fi
if [ "$mode" = classic-timing ]; then
    case ${3:-} in 60|600) ;; *) exit 2 ;; esac
    unset FEATUREFLAGS_ENABLED
    # The v1 socket is input/geometry only. Keep it distinct from SOCK_SEQPACKET
    # scanout (both abstract names must be unique in the same net namespace).
    export IOSWINE_SURFACE_SOCKET="ctl-${IOSWINE_SCANOUT_SOCKET}"
fi
sha256sum loader kernel.dylib helper "$IOSWINE_VULKAN_HAL" "$IOSWINE_SYSROOT/System/Library/Extensions/IOSwineMetal.bundle/IOSwineMetal"
: > guest.log
./helper "$IOSWINE_METAL_HELPER_SOCK" >helper.log 2>&1 & helper=$!
guest=
display=
finish() {
    if [ -n "$guest" ]; then kill "$guest" 2>/dev/null || :; wait "$guest" 2>/dev/null || :; fi
    if [ -n "$display" ]; then kill "$display" 2>/dev/null || :; wait "$display" 2>/dev/null || :; fi
    if [ -n "$control" ]; then kill "$control" 2>/dev/null || :; wait "$control" 2>/dev/null || :; fi
    kill "$helper" 2>/dev/null || :; wait "$helper" 2>/dev/null || :
    if [ "$mode" = classic-timing ]; then : > "$dir/workload.stopped"; fi
}
trap finish EXIT
trap 'exit 1' INT TERM HUP
i=0
until [ -S "$IOSWINE_METAL_HELPER_SOCK" ]; do
    kill -0 "$helper" && [ "$i" -lt 100 ] || exit 1
    i=$((i + 1)); sleep .05
done
if [ "$app" = ClassicToolbarProbe ]; then
    # The private input presenter supplies the real ISWS v1 control connection.
    # GPU pixels go exclusively to the separately scoped SurfaceFlinger receiver.
    "$base/067-calloc-20261205/hostpresent-071" --dir "$dir/control" --socket "$IOSWINE_SURFACE_SOCKET" >control.log 2>&1 & control=$!
fi
# Gate exec, not the guest binary. The receiver and the IWM peer then see the
# same kernel PID. The private fixture supplies canvas geometry in lieu of an Activity.
(
    if [ "$mode" != offscreen ]; then
        i=0; until [ -f "$dir/receiver.ready" ]; do [ "$i" -lt 100 ] || exit 1; i=$((i+1)); sleep .1; done
    fi
    exec ./loader "$dir/$app.app/$app"
) >guest.log 2>&1 & guest=$!
if [ "$mode" = classic-timing ]; then
    CLASSPATH=$dir/display.jar app_process /system/bin "--nice-name=iwclassic.$IOSWINE_TIMING_RUN" \
        org.ioswine.tests.surface.ClassicTimingDisplay "$dir" "$guest" "$2" "$3" >display.log 2>&1 & display=$!
elif [ "$mode" != offscreen ]; then
    CLASSPATH=$dir/display.jar app_process /system/bin org.ioswine.tests.surface.PrivateDisplay "$dir" "$capture" "$guest" >display.log 2>&1 & display=$!
fi
if [ "$app" = ClassicToolbarProbe ]; then
    while kill -0 "$display" 2>/dev/null; do
        if ! kill -0 "$helper" 2>/dev/null; then
            status=0; wait "$helper" || status=$?; helper=
            echo "Vulkan helper exited during classic scanout (status $status)" >&2
            exit 1
        fi
        kill -0 "$guest" 2>/dev/null || exit 1
        sleep .15
    done
    rc=0; wait "$display" || rc=$?; display=; exit "$rc"
fi
i=0
until grep -Fq 'guest-drawable-readback=ok display=unverified' guest.log; do
    kill -0 "$guest" && kill -0 "$helper" && [ "$i" -lt 400 ] || exit 1
    i=$((i + 1)); sleep .2
done
if [ -n "$display" ]; then rc=0; wait "$display" || rc=$?; display=; exit "$rc"; fi
