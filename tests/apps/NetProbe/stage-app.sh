#!/system/bin/sh
# Invoked from the private runtime stage by stage-http.sh as uid shell.
set -eu
label=$1; mode=$2; app=$3; library=$4; loader=$5; shift 5
root=$(pwd -P)
out=$root/070-$label
mkdir "$out"
export HOME="$out/home" CFFIXED_USER_HOME="$out/home" TMPDIR="$out/home/tmp/"
export IPHONE_SHARED_RESOURCES_DIRECTORY="$HOME/Library/SharedResources"
mkdir -p "$TMPDIR" "$HOME/Documents" "$HOME/Library/Application Support" \
    "$HOME/Library/Preferences" "$HOME/Library/Caches" "$IPHONE_SHARED_RESOURCES_DIRECTORY"
export IOSWINE_LSK="$root/$library" IOSWINE_TLS="$root/tls_sites.bin" IOSWINE_SYSROOT="$root/root"
export IOSWINE_DSC="$root/dsc/dyld_shared_cache_arm64e" IOSWINE_SURFACE_SOCKET="ioswine-$label"
export IOSWINE_SNAPSHOT=1 IOSWINE_SNAPSHOT_SCALE=2 IOSWINE_SNAPSHOT_MS=50 IOSWINE_SNAPSHOT_PNG="$out/snap.png"
export IOSWINE_TOUCH=1 IOSWINE_TOUCH_DIRECT=1 IOSWINE_TOUCH_TRACE=1 IOSWINE_TOUCH_TAP_HACK=0
export IOSWINE_FAKEBOARD=1 IOSWINE_RENDERS_LOCALLY=1 IOSWINE_IOKIT=1 IOSWINE_NO_ANIM=1
export FEATUREFLAGS_DISABLED=SwiftUI/Solarium:UIKit/keyboard_oop FEATUREFLAGS_ENABLED=UIKit/UIPreferences

./hostpresent-071 --dir "$out" --socket "$IOSWINE_SURFACE_SOCKET" >"$out/present.log" 2>&1 & hp=$!
guest=
cleanup() {
    if [ -n "$guest" ]; then kill "$guest" 2>/dev/null || :; wait "$guest" 2>/dev/null || :; fi
    kill "$hp" 2>/dev/null || :; wait "$hp" 2>/dev/null || :
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
start_guest() {
    "$root/$loader" "$app.app/$app" -_UIRemoteKeyboardsEnabled NO "$@" >"$out/guest.log" 2>&1 & guest=$!
}
if [ "$mode" = yattee-feed ]; then
    start_guest -instancesManifest http://127.0.0.1:18776/locations.json -countryOfPublicInstances Loopback-076
else
    start_guest
fi
fifo=$out/hostpresent.ctl
i=0
until [ -p "$fifo" ] && [ "$(grep -ac '\[snapshot\] frame ' "$out/guest.log" || :)" -ge 10 ]; do
    kill -0 "$guest" && kill -0 "$hp" || exit 1
    i=$((i+1)); [ "$i" -lt 150 ] || { echo 'no usable app frame' >&2; exit 1; }
    sleep 0.5
done
send() { timeout 3 sh -c 'echo "$1" > "$2"' _ "$1" "$fifo"; }
for action do
    kill -0 "$guest" || exit 1
    case "$action" in
        wait:*) sleep "${action#wait:}" ;;
        tap:*) point=${action#tap:}; send "tap ${point%,*} ${point#*,}" ;;
        shot:check)
            send "shot $out/check.png"
            i=0; until [ -s "$out/check.png" ]; do
                i=$((i+1)); [ "$i" -lt 40 ] || exit 1; sleep 0.1
            done ;;
        *) exit 2 ;;
    esac
done
kill -0 "$guest"
