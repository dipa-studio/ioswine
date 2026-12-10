#!/usr/bin/env bash
# Build and run the audio_helper host tests (mock AAudio, plain + ASan/UBSan)
# and cross-compile the real Android API 29 arm64 helper with -Werror.
#
#   android/audio/test_audio_helper.sh            # all three
#   SKIP_NDK=1 android/audio/test_audio_helper.sh # host only
#
# HOST_CLANG (default /usr/bin/clang) and ANDROID_NDK_HOME (default: newest
# $HOME/Android/ndk/*) are honoured. Run from anywhere; paths are repo-relative.
set -euo pipefail

cd "$(dirname "$0")/../.."
HOST_CLANG=${HOST_CLANG:-/usr/bin/clang}
OUT=build/tests/host
mkdir -p "$OUT" build/android

SRCS=(tests/host/audio_helper_test.c tests/host/aaudio-mock/aaudio_mock.c
      libsystem_kernel/src/audio_bridge.c)
FLAGS=(-std=c11 -O1 -g -Wall -Wextra -Werror -iquote libsystem_kernel/src
       -I tests/host/aaudio-mock)

"$HOST_CLANG" "${FLAGS[@]}" "${SRCS[@]}" -lpthread -lm -o "$OUT/audio_helper_test_plain"
"$HOST_CLANG" "${FLAGS[@]}" -fsanitize=address,undefined -fno-sanitize-recover=all \
    -fno-omit-frame-pointer "${SRCS[@]}" -lpthread -lm -o "$OUT/audio_helper_test_asan"

AUDIO_HELPER_TEST_DIR="$OUT" "$OUT/audio_helper_test_plain"
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1 \
    AUDIO_HELPER_TEST_DIR="$OUT" "$OUT/audio_helper_test_asan"

if [ "${SKIP_NDK:-0}" != 1 ]; then
    NDK=${ANDROID_NDK_HOME:-$(ls -d "$HOME"/Android/ndk/* 2>/dev/null | sort -V | tail -n 1)}
    CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
    [ -x "$CC" ] || { echo "test_audio_helper: NDK clang not found at $CC" >&2; exit 1; }
    "$CC" -std=c11 -O2 -Wall -Wextra -Werror -iquote libsystem_kernel/src \
        android/audio/audio_helper.c libsystem_kernel/src/audio_bridge.c \
        -laaudio -lm -o build/android/audio_helper
    echo "test_audio_helper: NDK arm64 API 29 build OK: build/android/audio_helper"
fi
