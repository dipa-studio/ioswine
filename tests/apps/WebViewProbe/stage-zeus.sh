#!/system/bin/sh
# Run after dropping privileges: inside a fresh network namespace for the
# offline gate, or in the device namespace when $3 is a live URL.
set -eu
umask 077
base=/data/local/tmp/ioswine
stage=$1
test "$(id -u)" = 2000
url=${3:-}
case $url in
'') test "$(readlink /proc/self/ns/net)" != "$2"; export IOSWINE_NO_DNSSD=1 ;;
captcha) test "$(readlink /proc/self/ns/net)" != "$2"; export IOSWINE_NO_DNSSD=1 IOSWINE_WEBVIEW_PAGE=captcha ;;
# Loopback servers inside the guest; a fresh namespace would have lo down.
local) export IOSWINE_WEBVIEW_PAGE=local IOSWINE_DNSSD_UDS=1 IOSWINE_NECP_TRACE=1 IOSWINE_ERRNO_LOG=1 ;;
https://*|http://*) export IOSWINE_WEBVIEW_URL="$url" IOSWINE_DNSSD_UDS=1 IOSWINE_NECP_TRACE=1 IOSWINE_ERRNO_LOG=1 ;;
*) exit 64 ;;
esac
cd -P "$stage"
test "$PWD" = "$stage"
test "$(stat -c %u:%a .)" = 2000:700
sha256sum -c SHA256SUMS
chmod 555 loader hostpresent WebKitHelper WebViewProbe.app/WebViewProbe
# Preserve real directories along the two paths overlaid in our private sysroot.
# One ln per directory: with the screen off, ~3500 forked ln calls outlived the
# 100 s stage budget before the guest even started.
extra=
if [ -f helper ]; then extra=/System/Library/Extensions; fi
for dir in '' /System /System/Library $extra /System/Library/Frameworks /System/Library/PrivateFrameworks /usr /usr/lib /usr/lib/ioswine; do
    mkdir -p "root$dir"
    set --
    for path in "$base/root$dir"/*; do
        [ -e "$path" ] || [ -L "$path" ] || continue
        dest="root$dir/${path##*/}"
        [ -e "$dest" ] || [ -L "$dest" ] || set -- "$@" "$path"
    done
    [ "$#" -eq 0 ] || ln -s "$@" "root$dir/"
done
export HOME=$PWD/home TMPDIR=$PWD/home/tmp/ CFFIXED_USER_HOME=$PWD/home
export IPHONE_SHARED_RESOURCES_DIRECTORY=$HOME/Library/SharedResources
mkdir -p "$TMPDIR" "$HOME/Documents" "$HOME/Library/Preferences" "$HOME/Library/Caches" \
    "$HOME/Library/Application Support" "$IPHONE_SHARED_RESOURCES_DIRECTORY"
export IOSWINE_SYSROOT=$PWD/root IOSWINE_DSC=$base/dsc/dyld_shared_cache_arm64e IOSWINE_TLS=$base/tls_sites.bin IOSWINE_LSK=$PWD/kernel
test "$(od -An -tx1 -j88 -N16 "$IOSWINE_DSC" | tr -d ' \n')" = f216d3f470643359884041c1d1a2a72e
export IOSWINE_WEBKIT_HELPER=1 IOSWINE_WEBKIT_REPLY_TRACE=1 IOSWINE_VM_BACKING_TRACE=1 IOSWINE_LOADER=$PWD/loader IOSWINE_WEBKIT_HELPER_BIN=$PWD/WebKitHelper
export IOSWINE_FAKEBOARD=1 IOSWINE_IOKIT=1 IOSWINE_RENDERS_LOCALLY=1 IOSWINE_SWIFT_CACHE=1 PTHREAD_MUTEX_USE_ULOCK=1
export IOSWINE_SCREEN=1080x2400@3 IOSWINE_SNAPSHOT=1 IOSWINE_SNAPSHOT_SCALE=2 IOSWINE_SNAPSHOT_MS=200
export IOSWINE_CARENDER=0 IOSWINE_LIQUID_GLASS=0 IOSWINE_SURFACE_SOCKET=${stage##*/}
export FEATUREFLAGS_DISABLED=SwiftUI/Solarium:UIKit/keyboard_oop FEATUREFLAGS_ENABLED=UIKit/UIPreferences
export JavaScriptCoreUseJIT=0 JSC_useJIT=0 GIGACAGE_ENABLED=0

./hostpresent --dir "$PWD" --socket "$IOSWINE_SURFACE_SOCKET" >present.log 2>&1 & hp=$!
gp= metal= relay=
# Thread states of the guest and its WebContent/Networking helpers: names
# the blocked syscall when a delegate or JS reply never arrives.
threads() {
    for p in "$gp" $(sed -n 's/^\[webkit\] spawned [A-Za-z]* pid=\([0-9]*\)$/\1/p' guest.log); do
        [ "$(cut -d' ' -f5 "/proc/$p/stat" 2>/dev/null)" = "$gp" ] || continue
        for t in /proc/"$p"/task/[0-9]*; do
            echo "[threads] pid=$p tid=${t##*/} comm=$(cat "$t/comm" 2>/dev/null) state=$(cut -d' ' -f3 "$t/stat" 2>/dev/null)" \
                "wchan=$(cat "$t/wchan" 2>/dev/null) syscall=$(cat "$t/syscall" 2>/dev/null)"
        done
    done
}
finish() {
    # The guest leads its own process group: also kill helpers it spawned.
    if [ -n "$gp" ]; then kill -KILL -- "-$gp" 2>/dev/null || :; wait "$gp" 2>/dev/null || :; fi
    for p in "$relay" "$metal"; do
        [ -z "$p" ] || { kill -KILL "$p" 2>/dev/null || :; wait "$p" 2>/dev/null || :; }
    done
    kill "$hp" 2>/dev/null || :
    n=0
    while kill -0 "$hp" 2>/dev/null && [ "$n" -lt 20 ]; do n=$((n+1)); sleep .1; done
    kill -KILL "$hp" 2>/dev/null || :; wait "$hp" 2>/dev/null || :
}
trap finish EXIT
trap 'exit 1' INT TERM HUP
n=0
until [ -p hostpresent.ctl ]; do
    kill -0 "$hp" && test "$n" -lt 50 || exit 1
    n=$((n+1)); sleep .1
done
if [ -f helper ]; then
    chmod 555 helper relay root/System/Library/Extensions/IOSwineMetal.bundle/IOSwineMetal
    export IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=readback IOSWINE_CA_SCENE_TRACE=1 IOSWINE_SNAPSHOT=0
    export IOSWINE_METAL_PLUGIN=1 IOSWINE_METAL_SCANOUT=0 IOSWINE_METAL_HELPER_SOCK=$PWD/client.sock
    export IOSWINE_VULKAN_HAL=$base/turnip-ad07xx-080.so
    ./helper "$PWD/gpu.sock" >helper.log 2>&1 & metal=$!
    # Keep the loader's PID across exec for the capture relay's peer check.
    setsid sh -c 'n=0; until [ -S client.sock ] && [ -S gpu.sock ]; do n=$((n+1)); [ "$n" -lt 100 ] || exit 1; sleep .05; done; exec ./loader "$PWD/WebViewProbe.app/WebViewProbe" -_UIRemoteKeyboardsEnabled NO' >guest.log 2>&1 </dev/null & gp=$!
    ./relay "$PWD/client.sock" "$PWD/gpu.sock" "$gp" "$metal" >relay.log 2>&1 & relay=$!
else
    setsid ./loader "$PWD/WebViewProbe.app/WebViewProbe" -_UIRemoteKeyboardsEnabled NO >guest.log 2>&1 </dev/null & gp=$!
fi
# Wait until JS eval completes (or 75 s cap), then let CommitLayerTree render 2 s
# before taking one clean hostpresent shot (avoids burning 40 s encoding 8 blank PNGs).
tick=0
while [ "$tick" -lt 38 ]; do
    sleep 2
    if ! kill -0 "$gp" 2>/dev/null; then
        rc=0; wait "$gp" || rc=$?; gp=; echo "guest-exit=$rc"; break
    fi
    if grep -q '^WebViewProbe: eval result=' guest.log 2>/dev/null || \
       grep -q '^WebViewProbe: live result=' guest.log 2>/dev/null || \
       grep -q '^WebViewProbe: captcha result=' guest.log 2>/dev/null; then
        # Give the 1 s layer/surface dump and follow-up commits time to land.
        n=0
        until grep -q '^WebViewProbe: layer ' guest.log 2>/dev/null || [ "$n" -ge 15 ]; do n=$((n+1)); sleep 1; done
        grep -q "^WebViewProbe: layer " guest.log 2>/dev/null || { threads >>guest.log 2>&1; kill -QUIT "$gp"; sleep 1; } || :
        # No committed IOSurface yet: dump WebContent stack chains too (SIGQUIT
        # makes the LSK print every thread without exiting).
        if ! grep -q '^WebViewProbe: surface ' guest.log 2>/dev/null; then
            for p in $(sed -n 's/^\[webkit\] spawned WebContent pid=\([0-9]*\)$/\1/p' guest.log); do kill -QUIT "$p" 2>/dev/null || :; done
            sleep 1
        fi
        sleep 3
        break
    fi
    tick=$((tick + 1))
done
shots=0
if [ -z "$metal" ] && [ -n "$gp" ] && kill -0 "$gp" 2>/dev/null; then
    timeout 5 sh -c 'echo shot > hostpresent.ctl' && shots=1 || :
fi
# hostpresent logs each shot after its atomic PNG rename (or no-frame result).
if [ -n "$gp" ]; then
    echo 'guest alive at capture deadline'
    if [ "$tick" -eq 38 ]; then threads >>guest.log 2>&1 || :; fi
    if [ "$shots" -gt 0 ]; then
        n=0
        until [ "$(grep -c '^\[hostpresent\] shot ' present.log || :)" -ge "$shots" ]; do
            test "$n" -lt 50 || break
            n=$((n+1)); sleep .1
        done
    fi
fi
test ! -s host-frame.png || echo 'snapshot available'
