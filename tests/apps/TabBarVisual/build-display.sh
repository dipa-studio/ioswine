#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
out=${1:?new build directory}; name=${2:?private socket name}
bash android/surface/tests/device/build-private-display.sh "$out" "$name"
sdk=${ANDROID_SDK_ROOT:-$HOME/Android}; api=$sdk/platforms/android-36/android.jar
ndk=${ANDROID_NDK_HOME:-$HOME/Android/ndk/28.2.13676358}
javac --release 8 -cp "$api:$out/classes" -d "$out/classes" \
    tests/apps/TabBarVisual/TabBarRequestGate.java \
    tests/apps/TabBarVisual/TabBarDisplay.java
jar --create --file "$out/tabbar-classes.jar" -C "$out/classes" .
"$sdk/build-tools/36.0.0/d8" --lib "$api" --min-api 36 --output "$out/tabbar.jar" "$out/tabbar-classes.jar"
"$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang" \
    -std=c11 -O2 -Wall -Wextra -Werror -Iandroid/surface/src/common \
    tests/apps/TabBarVisual/private-host.c \
    android/surface/src/common/protocol.c \
    android/surface/src/common/touch_input.c \
    -o "$out/private-host"
