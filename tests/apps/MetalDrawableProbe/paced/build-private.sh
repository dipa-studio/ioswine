#!/usr/bin/env bash
# Reuse the static probe's production scanout receiver and PrivateScanout JNI interface.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
out=${1:?absolute build directory}; name=${2:?private socket name}
bash android/surface/tests/device/build-private-display.sh "$out" "$name"
sdk=${ANDROID_SDK_ROOT:-$HOME/Android}; api=$sdk/platforms/android-36/android.jar
javac --release 8 -classpath "$api:$out/classes" -d "$out/paced-classes" tests/apps/MetalDrawableProbe/paced/PacedDisplay.java
jar --create --file "$out/paced-classes.jar" -C "$out/paced-classes" .
"$sdk/build-tools/36.0.0/d8" --lib "$api" --classpath "$out/classes.jar" --min-api 36 --output "$out/paced.jar" "$out/paced-classes.jar"
