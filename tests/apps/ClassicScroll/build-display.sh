#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
out=${1:?new build directory}; name=${2:?private socket name}
src=android/surface/tests/device
sdk=${ANDROID_SDK_ROOT:-$HOME/Android}; api=$sdk/platforms/android-36/android.jar
sources=("$src/PrivateTiming.java" tests/apps/ClassicScroll/{RequestedImage,YatteeDisplay}.java)
if [[ ${3:-visual} == timing ]]; then
    mkdir -p "$out/classes"
    sources+=("$src/PrivateScanout.java")
    SCANOUT_TEST_API=34 SURFACE_SCANOUT_TWO_CREDITS=1 bash "$src/build-timing-receiver.sh" "$out/libscanout-test.so" "$name"
else
    bash "$src/build-private-display.sh" "$out" "$name"
fi
javac --release 8 -cp "$api:$out/classes" -d "$out/classes" "${sources[@]}"
jar --create --file "$out/yattee-classes.jar" -C "$out/classes" .
"$sdk/build-tools/36.0.0/d8" --lib "$api" --min-api 36 --output "$out/yattee.jar" "$out/yattee-classes.jar"
