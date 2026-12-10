#!/usr/bin/env bash
# Host only. Package the API 36 consumer with the existing opt-in timed receiver.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
out=${1:?output directory}; name=${2:?isolated socket name}
two_credits=${SURFACE_SCANOUT_TWO_CREDITS:-0}
case "$two_credits" in 0|1) ;; *) echo 'Expected SURFACE_SCANOUT_TWO_CREDITS=0 or 1' >&2; exit 2 ;; esac
sdk=${ANDROID_SDK_ROOT:-$HOME/Android}; api=$sdk/platforms/android-36/android.jar
t=tests/apps/MetalDrawableProbe/timing; src=android/surface/tests/device
mkdir -p "$out/classes"
javac --release 8 -cp "$api" -d "$out/classes" "$src"/{PrivateDisplay,PrivateScanout,PrivateTiming}.java \
    "$t"/{ProbeImages,ClassicTimingDisplay}.java
jar cf "$out/classes.jar" -C "$out/classes" .
"$sdk/build-tools/36.0.0/d8" --lib "$api" --min-api 36 --output "$out/display.jar" "$out/classes.jar"
SCANOUT_TEST_API=34 SURFACE_SCANOUT_TWO_CREDITS="$two_credits" bash "$src/build-timing-receiver.sh" "$out/libscanout-test.so" "$name"
