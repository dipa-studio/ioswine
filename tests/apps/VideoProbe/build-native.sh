#!/usr/bin/env bash
# Host-only. Package the exact, device-verified IWG1 engine/helper pair.
set -euo pipefail
src=$(cd "$(dirname "$0")" && pwd -P)
tree=$(cd "$src/../../.." && pwd -P)
repo=$(dirname "$(git -C "$tree" rev-parse --path-format=absolute --git-common-dir)")
out=$(realpath "${1:?new empty host stage}"); run=${2:?16 hex run ID}
mode=${3:-video}; [[ $run =~ ^[0-9a-f]{16}$ && ( $mode == video || $mode == av ) ]]
umask 077
p=$out/payload; mkdir "$p"
bundle=root/System/Library/Extensions/IOSwineGLEngine.bundle
mkdir -p "$p/$bundle"
cp "${IOSWINE_VIDEO_GLES_BUNDLE:-$repo/build/gles-plugin/IOSwineGLEngine.bundle}/"{Info.plist,IOSwineGLEngine} "$p/$bundle/"
cp "${IOSWINE_VIDEO_GLES_HELPER:-$repo/build/gles-helper/gles-helper-android}" "$p/gles-helper"
python3 -B "$src/gles_inputs.py" "$out" ${IOSWINE_GLESPROBE_MANIFEST:+"$IOSWINE_GLESPROBE_MANIFEST"}
if [[ $mode == av ]]; then
    ndk=${ANDROID_NDK_HOME:-$HOME/Android/ndk/28.2.13676358}
    "$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang" \
        -std=c11 -O2 -Wall -Wextra -Werror -ffunction-sections -Wl,--gc-sections -iquote "$tree/libsystem_kernel/src" \
        "$src/pcm-sink.c" "$tree/libsystem_kernel/src/audio_bridge.c" -o "$p/pcm-sink"
fi
bash "$tree/tests/apps/TabBarVisual/build-display.sh" "$out" "tabbar-yattee-$run"
cp "$out"/{tabbar.jar,libscanout-test.so,private-host} "$p/"
sdk=${ANDROID_SDK_ROOT:-$HOME/Android}; api=$sdk/platforms/android-36/android.jar
mkdir "$out/clock-classes"
javac --release 8 -d "$out/clock-classes" "$src/ClockServer.java"
jar --create --file "$out/clock-classes.jar" -C "$out/clock-classes" .
"$sdk/build-tools/36.0.0/d8" --lib "$api" --min-api 36 --output "$p/clock-server.jar" "$out/clock-classes.jar"
python3 -B "$src/stage_fixture.py" "$p/fixture"
cp "${IOSWINE_PROBE_LSK:-$repo/build/libsystem_kernel.dylib}" "$p/kernel.dylib"
cp "${IOSWINE_VISUAL_HELPER:-$repo/build/metal-helper-android}" "$p/helper"
cp "${IOSWINE_VISUAL_LOADER:-$repo/build/ioswine-loader}" "$p/loader"
cp "$src/video-device.sh" "$p/"
cd "$p"
find . -type f -print0 | sort -z | xargs -0 sha256sum > "$out/SHA256SUMS"
cp "$out/SHA256SUMS" .
tar czf "$out/inputs.tgz" .
