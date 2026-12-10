#!/usr/bin/env bash
# Build only. Optional third argument is the lead fixture's native GPU sender.
# The caller supplies an isolated socket name, never the Activity's endpoint.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
out=${1:?output shared library}
name=${2:?private abstract socket name}
[[ $name =~ ^[a-zA-Z0-9._-]{1,85}$ && $name != ioswine-scanout ]]
ndk=${ANDROID_NDK_HOME:-$HOME/Android/ndk/28.2.13676358}
api=${SCANOUT_TEST_API:-29}
incs=${IOSWINE_TIMING_INCLUDE:-tests/apps/MetalDrawableProbe/timing}
src=android/surface
credits=()
if [[ ${SURFACE_SCANOUT_TWO_CREDITS:-0} == 1 ]]; then credits=(-DIOSWINE_SCANOUT_TWO_CREDITS=1); fi
mkdir -p "$(dirname "$out")"
"$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android$api-clang" \
    -std=c11 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations -fPIC -shared -Wl,-z,defs \
    -DIOSWINE_AHB_SCANOUT=1 -DIOSWINE_SCANOUT_TIMING=1 "-DIWSC_SOCKET=\"$name\"" \
    "${credits[@]}" \
    -I"$src/src/server" -I"$src/src/common" -I"$incs" "$src/tests/device/"{private_scanout,private_timing}.c \
    "$src/src/server/"{scanout,scanout_timing}.c "$src/src/common/protocol.c" ${3:+"$3"} \
    -landroid -llog -lm -ldl -o "$out"
