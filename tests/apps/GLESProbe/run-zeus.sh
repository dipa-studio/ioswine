#!/bin/sh
# Verify the guest drawable on Adreno without an Activity or a display surface.
set -eu
base=/data/local/tmp/ioswine
bundle=System/Library/Extensions/IOSwineGLEngine.bundle

if [ "${1:-}" = --device-part ]; then
    test "$(id -u)" = 2000
    umask 077
    stage=$(pwd -P)
    export HOME="$stage/home" CFFIXED_USER_HOME="$stage/home" TMPDIR="$stage/home/tmp/"
    export IPHONE_SHARED_RESOURCES_DIRECTORY="$HOME/Library/SharedResources"
    mkdir -p "$TMPDIR" "$HOME/Documents" "$HOME/Library/Application Support" "$HOME/Library/Preferences" \
        "$HOME/Library/Caches" "$IPHONE_SHARED_RESOURCES_DIRECTORY"
    export IOSWINE_SYSROOT="$stage/sysroot" IOSWINE_LSK="$stage/kernel.dylib"
    for path in Library usr System/Library/CoreServices System/Library/Fonts System/Library/Frameworks System/Library/PrivateFrameworks; do
        ln -s "$base/root/$path" "$IOSWINE_SYSROOT/$path"
    done
    export IOSWINE_DSC="$base/dsc/dyld_shared_cache_arm64e" IOSWINE_TLS="$base/tls_sites.bin"
    export IOSWINE_IOKIT=1 IOSWINE_GLES_PLUGIN=1 IOSWINE_GLES_HELPER_SOCK="$stage/g.sock"
    export IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_FAKEBOARD=0 IOSWINE_SURFACE_SOCKET="${stage##*/}"
    sha256sum loader kernel.dylib helper GLESProbe "sysroot/$bundle/IOSwineGLEngine" "sysroot/$bundle/Info.plist"
    ./helper --serve "$IOSWINE_GLES_HELPER_SOCK" --once >helper.log 2>&1 & hp=$!
    trap 'kill "$hp" 2>/dev/null || :; wait "$hp" 2>/dev/null || :; : > workload.stopped' EXIT
    trap 'exit 1' INT TERM HUP
    tries=0
    until [ -S "$IOSWINE_GLES_HELPER_SOCK" ]; do
        kill -0 "$hp" && [ "$tries" -lt 100 ] || exit 1
        tries=$((tries+1)); sleep .05
    done
    timeout -k 2 45 ./loader "$stage/GLESProbe" >guest.log 2>&1
    exit 0
fi

test "$#" = 0
cd "$(dirname "$0")/../../.."
tools/dev.sh verify-device
make -j"${JOBS:-1}" loader lsk gles-plugin gles-probe
bash gpu/gles-helper/build.sh --android
out=$(mktemp -d "$PWD/build/iwgles-XXXXXXXX")
name=${out##*/}; stage=$base/$name
echo "Native GLES evidence: $out"
remote() {
    reply=$(tools/dev.sh root "$1") || return 1
    printf '%s\n' "$reply"
    [ "$(printf '%s\n' "$reply" | tr -d '\r' | tail -1)" = '[exit 0]' ]
}
remote "su 2000 mkdir -m 700 $stage"
started=0
cleanup() {
    if [ "$started" = 0 ] || remote "su 2000 test -f $stage/workload.stopped" >/dev/null; then
        remote "su 2000 rm -rf $stage" >/dev/null || :
    else
        echo "Could not confirm probe teardown; retained $stage" >&2
    fi
}
trap cleanup EXIT
remote "su 2000 mkdir -p $stage/sysroot/$bundle"
push() { tools/dev.sh push "$1" "$name/$2"; }
push build/ioswine-loader loader
push build/libsystem_kernel.dylib kernel.dylib
push build/gles-helper/gles-helper-android helper
push build/tests/apps/GLESProbe GLESProbe
push tests/apps/GLESProbe/run-zeus.sh run.sh
for f in Info.plist IOSwineGLEngine; do push "build/gles-plugin/IOSwineGLEngine.bundle/$f" "sysroot/$bundle/$f"; done
rc=0
started=1
remote "cd $stage && su 2000 timeout -k 4 65 sh ./run.sh --device-part" >"$out/device.log" || rc=1
tools/dev.sh pull "$stage/helper.log" "$out/helper.log"
tools/dev.sh pull "$stage/guest.log" "$out/guest.log" || rc=1
cat "$out/helper.log"; grep -a '^GLESProbe:' "$out/guest.log" || :
test "$rc" = 0
grep -Fq 'Qualcomm | Adreno (TM) 730' "$out/helper.log"
grep -Fxq 'GLESProbe: triangle=ok readback=4096/4096 iosurface=64x64/BGRA' "$out/guest.log"
grep -Fq 'glkview_layout1=ok iosurface=96x64/BGRA matched=6144/6144' "$out/guest.log"
grep -Fq 'glkview_resize=ok iosurface=64x48/BGRA matched=3072/3072' "$out/guest.log"
grep -Fxq 'GLESProbe: glkview_lifecycle=ok (0x0->96x64->64x48->0x0)' "$out/guest.log"
grep -Fxq 'GLESProbe: PASS' "$out/guest.log"
