#!/system/bin/sh
# Invoked as shell UID, with an empty environment and a fresh stage.
set -eu
umask 077
base=/data/local/tmp/ioswine
stage=$1
test "$(id -u)" = 2000
test "$(pwd -P)" = "$stage"
test "$(stat -c %u:%a .)" = 2000:700
export CTS_LIVE_WIFI=$3
case $CTS_LIVE_WIFI in
    0) test "$(readlink /proc/self/ns/net)" != "$2";;
    1|2) test "$(readlink /proc/self/ns/net)" = "$2";;
    *) exit 2;;
esac
only=$4
sha256sum -c SHA256SUMS
chmod 555 loader helper hostpresent PlatformCTS.app/PlatformCTS
for dir in '' /System /System/Library /System/Library/Extensions; do
    for path in "$base/root$dir"/*; do
        [ -e "$path" ] || continue
        dest="root$dir/${path##*/}"
        [ -e "$dest" ] || ln -s "$path" "$dest"
    done
done
export HOME=$PWD/home TMPDIR=$PWD/home/tmp/ CFFIXED_USER_HOME=$PWD/home
export CTS_DEFAULT_GROUP=IOSWINECTS.org.ioswine.fixture.platformcts
export IPHONE_SHARED_RESOURCES_DIRECTORY=$HOME/Library/SharedResources
mkdir -p "$TMPDIR" "$HOME/Documents" "$HOME/Library/Preferences" "$HOME/Library/Caches" \
    "$HOME/Library/Application Support" "$IPHONE_SHARED_RESOURCES_DIRECTORY" control
export IOSWINE_SYSROOT=$PWD/root IOSWINE_LSK=$PWD/kernel
export IOSWINE_DSC=$base/dsc/dyld_shared_cache_arm64e IOSWINE_TLS=$base/tls_sites.bin
test "$(od -An -tx1 -j88 -N16 "$IOSWINE_DSC" | tr -d ' \n')" = f216d3f470643359884041c1d1a2a72e
export IOSWINE_FAKEBOARD=1 IOSWINE_IOKIT=1 IOSWINE_RENDERS_LOCALLY=1 IOSWINE_SWIFT_CACHE=1 PTHREAD_MUTEX_USE_ULOCK=1
# Without carender, snapshot's periodic pump is the display-link clock.
# Use the CPU snapshot path (not Metal layer readback) at logical resolution.
export IOSWINE_METAL_PLUGIN=1 IOSWINE_METAL_SCANOUT=0 IOSWINE_CA_LAYERS=0
export IOSWINE_VULKAN_HAL=$base/turnip-ad07xx-080.so IOSWINE_METAL_HELPER_SOCK=$PWD/iwm.sock
export IOSWINE_CARENDER=0 IOSWINE_LIQUID_GLASS=0 IOSWINE_SNAPSHOT=1 IOSWINE_NO_ANIM=0
export IOSWINE_SNAPSHOT_MS=17 IOSWINE_SNAPSHOT_SCALE=1 IOSWINE_ATT_DEFAULT=denied
export IOSWINE_SCREEN=1080x2400@3 IOSWINE_SURFACE_SOCKET=${stage##*/}
export FEATUREFLAGS_DISABLED=SwiftUI/Solarium:UIKit/keyboard_oop FEATUREFLAGS_ENABLED=UIKit/UIPreferences
hp=; helper=
finish() {
    for pid in "$hp" "$helper"; do
        if [ -n "$pid" ]; then kill "$pid" 2>/dev/null || :; wait "$pid" 2>/dev/null || :; fi
    done
}
trap finish EXIT
trap 'exit 1' INT TERM HUP
./helper "$IOSWINE_METAL_HELPER_SOCK" >helper.log 2>&1 & helper=$!
./hostpresent --dir "$PWD/control" --socket "$IOSWINE_SURFACE_SOCKET" >present.log 2>&1 & hp=$!
n=0
until [ -S "$IOSWINE_METAL_HELPER_SOCK" ] && [ -p control/hostpresent.ctl ]; do
    kill -0 "$helper" && kill -0 "$hp" && test "$n" -lt 50 || exit 1
    n=$((n+1)); sleep .1
done
set -- -_UIRemoteKeyboardsEnabled NO
if [ "$only" != all ]; then set -- --only "$only" "$@"; fi
read -r started _ < /proc/uptime
rc=0
# A missing reply costs one second per request; leave time to record later checks.
timeout -s KILL 35 ./loader "$PWD/PlatformCTS.app/PlatformCTS" "$@" >guest.log 2>&1 || rc=$?
read -r ended _ < /proc/uptime
echo "guest_boot_seconds=$started..$ended"
echo "guest_exit=$rc"
