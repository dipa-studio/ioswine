#!/usr/bin/env bash
# Build the own-content-only virtual display and the production receiver against the API 36 test target.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
out=${1:?output directory}; name=${2:?private abstract socket name}
[[ $name =~ ^[A-Za-z0-9._-]{1,85}$ ]]
sdk=${ANDROID_SDK_ROOT:-$HOME/Android}; api=$sdk/platforms/android-36/android.jar
ndk=${ANDROID_NDK_HOME:-$HOME/Android/ndk/28.2.13676358}
src=android/surface/tests/device
phases=()
case "${SURFACE_SCANOUT_PHASES:-0}:${SURFACE_PRIVATE_VOTE60:-0}" in
    0:0) ;;
    1:0|1:1)
        phases=(-DIOSWINE_SCANOUT_PHASES=1 android/surface/src/server/scanout_phases.c "$src/private_phases.c" -ldl)
        [[ ${SURFACE_PRIVATE_VOTE60:-0} == 0 ]] || phases+=(-DIOSWINE_PRIVATE_VOTE60=1)
        ;;
    *) echo 'Use SURFACE_SCANOUT_PHASES=1 for the private per-layer vote experiment' >&2; exit 2 ;;
esac
credits=()
if [[ ${SURFACE_SCANOUT_TWO_CREDITS:-0} == 1 ]]; then credits=(-DIOSWINE_SCANOUT_TWO_CREDITS=1 -ldl); fi
mkdir -p "$out/classes"
javac --release 8 -classpath "$api" -d "$out/classes" "$src"/{PrivateDisplay,PrivateScanout}.java \
    tests/apps/MetalDrawableProbe/timing/ProbeImages.java
jar --create --file "$out/classes.jar" -C "$out/classes" .
"$sdk/build-tools/36.0.0/d8" --lib "$api" --min-api 36 --output "$out/display.jar" "$out/classes.jar"
"$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android34-clang" \
    -std=c11 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations -shared -fPIC -DIOSWINE_AHB_SCANOUT=1 \
    "-DIWSC_SOCKET=\"$name\"" -Iandroid/surface/src/{server,common} "$src"/{private_scanout,private_buffer_sender}.c \
    android/surface/src/server/scanout.c android/surface/src/common/protocol.c -Wl,-z,max-page-size=16384 \
    "${phases[@]}" "${credits[@]}" \
    -landroid -llog -lm -o "$out/libscanout-test.so"
