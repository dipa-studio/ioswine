#!/usr/bin/env bash
# Run at the repository root. Only the native helper needs Vulkan headers.
set -eu
out=${1:?usage: build-helper.sh OUTPUT [compiler flags...]}
shift
flags=()
if [[ ! -f /usr/include/vulkan/vulkan.h ]]; then
    ndks=("$HOME"/Android/ndk/*)
    inc="${ANDROID_NDK_HOME:-${ndks[-1]}}/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include"
    test -f "$inc/vulkan/vulkan.h" || { echo 'Install Vulkan headers or set ANDROID_NDK_HOME' >&2; exit 1; }
    flags+=(-idirafter "$inc")
fi
exec "${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Werror "$@" "${flags[@]}" \
    -DVKSHIM_HELPER -Igpu/air2spirv/src libsystem_kernel/src/vkshim.c \
    gpu/air2spirv/src/air2spirv.c -Wl,-l:libvulkan.so.1 -o "$out"
