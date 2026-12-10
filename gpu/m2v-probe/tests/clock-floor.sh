#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
build=$(cd "$here/../../.." && pwd)/build
probe=$build/m2v-probe-host
scratch=$(mktemp -d "$build/clock-floor.XXXXXX")
trap 'rm -r "$scratch"' EXIT

# Use the NDK's Vulkan declarations if the host lacks the Vulkan development headers.
include=()
if [[ ! -f /usr/include/vulkan/vulkan_core.h ]]; then
    ndk=${ANDROID_NDK_HOME:-$HOME/Android/ndk/28.2.13676358}
    include=(-idirafter "$ndk/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include")
fi
cc -shared -fPIC -Wall -Wextra -Werror "${include[@]}" "$here/clock-mask.c" -lvulkan -o "$scratch/mask.so"
export VK_DRIVER_FILES=${VK_DRIVER_FILES:-/usr/share/vulkan/icd.d/intel_icd.json}
for mask in none clock storage8 both clock-bda clock-indexing domain; do
    rc=0
    log=$scratch/$mask.log
    M2V_TEST_MASK=$mask "$probe" --driver "$scratch/mask.so" > "$log" 2>&1 || rc=$?
    echo "=== $mask (exit $rc) ==="
    cat "$log"
    case $mask in
        none|clock)
            [[ $rc == 0 ]]
            grep -q '^floor PASS' "$log"
            grep -q '^compute PASS: 1000/1000' "$log"
            grep -q '^render PASS: 4096/4096' "$log"
            if [[ $mask == none ]]; then
                [[ $(grep -c '^command clock: calibrated GPU' "$log") == 2 ]]
            else
                [[ $(grep -c '^CLOCK_MONOTONIC host observations' "$log") == 2 ]]
            fi ;;
        *)
            [[ $rc == 2 ]]
            grep -qx 'floor FAIL: 1 missing' "$log"
            case $mask in
                domain) missing=VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT ;;
                clock-bda) missing=bufferDeviceAddress ;;
                clock-indexing) missing=runtimeDescriptorArray ;;
                *) missing=storageBuffer8BitAccess ;;
            esac
            grep -q "^  missing: .*${missing}$" "$log" ;;
    esac
done
