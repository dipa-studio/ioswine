#!/system/bin/sh
# Run under su 2000 in the new mode-0700 stage prepared by private-zeus.sh.
set -eu
umask 077
dir=$(pwd -P); base=/data/local/tmp/ioswine
[ "$(id -u)" = 2000 ] && [ "${dir%/*}" = "$base" ] || exit 2
export IOSWINE_METAL_PACED=$1 IOSWINE_METAL_SIZE=$2 IOSWINE_METAL_TAG=$3 IOSWINE_METAL_SECONDS=8
export HOME=$dir/home CFFIXED_USER_HOME=$dir/home TMPDIR=$dir/home/tmp/
export IPHONE_SHARED_RESOURCES_DIRECTORY=$HOME/Library/SharedResources
mkdir -p "$TMPDIR" "$HOME/Documents" "$HOME/Library/Application Support" "$HOME/Library/Preferences" \
    "$HOME/Library/Caches" "$IPHONE_SHARED_RESOURCES_DIRECTORY"
export IOSWINE_SYSROOT=$dir/sysroot IOSWINE_LSK=$dir/kernel.dylib
for item in Library usr System/Library/CoreServices System/Library/Fonts System/Library/Frameworks System/Library/PrivateFrameworks; do
    ln -s "$base/root/$item" "$IOSWINE_SYSROOT/$item"
done
export IOSWINE_DSC=$base/dsc/dyld_shared_cache_arm64e IOSWINE_TLS=$base/tls_sites.bin
export IOSWINE_IOKIT=1 IOSWINE_METAL_PLUGIN=1 IOSWINE_FAKEBOARD=1 IOSWINE_RENDERS_LOCALLY=1 PTHREAD_MUTEX_USE_ULOCK=1
export FEATUREFLAGS_DISABLED=SwiftUI/Solarium IOSWINE_LIQUID_GLASS=0 IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0
unset IOSWINE_METAL_COMPILER FEATUREFLAGS_ENABLED
export IOSWINE_METAL_SCANOUT=1 IOSWINE_PRESENTER_UID=2000 IOSWINE_SCANOUT_SOCKET=${dir##*/} IOSWINE_SURFACE_SOCKET=${dir##*/}
export IOSWINE_VULKAN_HAL=$base/turnip-ad07xx-080.so IOSWINE_METAL_HELPER_SOCK=$dir/iwm.sock
sha256sum loader kernel.dylib helper "$IOSWINE_VULKAN_HAL" sysroot/System/Library/Extensions/IOSwineMetal.bundle/IOSwineMetal \
    MetalDrawableProbe.app/MetalDrawableProbe libscanout-test.so display.jar paced.jar
IOSWINE_SCANOUT_PROFILE=${5:-0} IOSWINE_SCANOUT_CREDITS=${6:-1} ./helper "$IOSWINE_METAL_HELPER_SOCK" >helper.log 2>&1 & helper=$!
guest=; display=
finish() {
    for pid in "$guest" "$display" "$helper"; do
        if [ -n "$pid" ]; then kill "$pid" 2>/dev/null || :; wait "$pid" 2>/dev/null || :; fi
    done
}
trap finish EXIT
trap 'exit 1' HUP INT TERM
(
    # exec preserves the PID authenticated by the production helper and receiver.
    n=0
    until [ -f receiver.ready ] && [ -S "$IOSWINE_METAL_HELPER_SOCK" ]; do
        [ "$n" -lt 150 ] || exit 1; n=$((n+1)); sleep .1
    done
    exec ./loader "$dir/MetalDrawableProbe.app/MetalDrawableProbe"
) >guest.log 2>&1 & guest=$!
CLASSPATH=$dir/display.jar:$dir/paced.jar app_process /system/bin org.ioswine.tests.surface.PacedDisplay \
    "$dir" "$guest" "$IOSWINE_METAL_TAG" "$IOSWINE_METAL_PACED" "${4:-default}" >display.log 2>&1 & display=$!
until grep -q '^MetalPaced: end ' guest.log; do
    kill -0 "$guest" && kill -0 "$display" && kill -0 "$helper" || exit 1
    sleep .25
done
sed -n 's/^MetalPaced: end .* completed=\([0-9][0-9]*\) skipped_slots=[0-9][0-9]*$/\1/p' guest.log >guest.done.tmp
[ -s guest.done.tmp ] || exit 1
mv guest.done.tmp guest.done
wait "$display"; display=
