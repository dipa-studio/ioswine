#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../../.."
src=tests/apps/NetProbe/warm-http
out=${1:-build/net-warm-http}
sdk=${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/Android}}
ndk=${ANDROID_NDK_HOME:-$sdk/ndk/28.2.13676358}
mkdir -p "$out/classes" "$out/NetProbe.app"
"${HOST_CLANG:-/usr/bin/clang}" -target arm64-apple-ios17 -ffreestanding -fno-stack-protector \
    -fobjc-arc -fblocks -O2 -Wall -Wextra -Werror -c "$src/guest.m" -o "$out/guest.o"
"${LD64:-$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/ld64.lld}" \
    -arch arm64 -platform_version ios 17.0 17.0 -fixup_chains -e _main -o "$out/NetProbe.app/NetProbe" \
    "$out/guest.o" tests/apps/NetProbe/Foundation.tbd tests/apps/TapLamp/libobjc.tbd \
    tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd
cp tests/apps/NetProbe/Info.plist "$out/NetProbe.app/Info.plist"
javac -J-Xmx384m --release 8 -d "$out/classes" "$src/WarmHttp.java"
"${D8:-$sdk/build-tools/36.0.0/d8}" -JXmx384m --min-api 29 --thread-count 1 \
    --lib "${ANDROID_JAR:-$sdk/platforms/android-35/android.jar}" --output "$out/warm-http.jar" "$out"/classes/WarmHttp*.class
