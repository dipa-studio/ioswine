#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../../.."
src=tests/apps/NetProbe/latency
out=${1:-build/net-latency}
mkdir -p "$out"
ndk=${ANDROID_NDK_HOME:-${ANDROID_SDK_ROOT:-$HOME/Android}/ndk/28.2.13676358}/toolchains/llvm/prebuilt/linux-x86_64/bin
flags=(-std=c11 -O2 -Wall -Wextra -Werror)
"${HOST_CLANG:-/usr/bin/clang}" "${flags[@]}" -D_GNU_SOURCE "$src/latency.c" -o "$out/host"
"$ndk/aarch64-linux-android29-clang" "${flags[@]}" "$src/latency.c" -o "$out/native"
"${HOST_CLANG:-/usr/bin/clang}" -target arm64-apple-ios17 -ffreestanding -fno-stack-protector \
    "${flags[@]}" -c "$src/latency.c" -o "$out/guest.o"
"$ndk/ld64.lld" -arch arm64 -platform_version ios 17.0 17.0 -fixup_chains -e _main \
    -o "$out/guest" "$out/guest.o" "$src/libSystem.tbd"
