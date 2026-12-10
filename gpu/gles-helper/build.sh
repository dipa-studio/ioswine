#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

cd "$(dirname "$0")/../.."
root=$PWD
out=$root/build/gles-helper
mkdir -p "$out"

mode=${1:---host}
cc=${HOST_CC:-clang}
if ! command -v "$cc" >/dev/null 2>&1; then
    cc=gcc
fi

build_host() {
    "$cc" -std=c11 -O2 -Wall -Wextra -Werror \
        gpu/gles-helper/gles_helper.c -ldl -lpthread \
        -o "$out/gles-helper-host"
    "$cc" -std=c11 -O2 -Wall -Wextra -Werror \
        gpu/gles-helper/test_gles_helper.c -lm \
        -o "$out/test-gles-helper-host"
    ls -lh "$out/gles-helper-host" "$out/test-gles-helper-host"
}

run_tests() {
    build_host
    echo "=== Host plain (-O2) EGL/GLES 2.0 tests ==="
    "$out/test-gles-helper-host" "$out/gles-helper-host" build/gles-helper

    echo "=== Host ASan + UBSan EGL/GLES 2.0 tests ==="
    "$cc" -std=c11 -O1 -g -Wall -Wextra -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        gpu/gles-helper/gles_helper.c -ldl -lpthread \
        -o "$out/gles-helper-asan"
    "$cc" -std=c11 -O1 -g -Wall -Wextra -Werror \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        gpu/gles-helper/test_gles_helper.c -lm \
        -o "$out/test-gles-helper-asan"

    # Hardware Mesa runs cleanly with LeakSanitizer enabled; llvmpipe LLVM JIT
    # keeps internal allocations after dlclose, so disable LSan only for software GL.
    local default_asan="detect_leaks=1:halt_on_error=1"
    if [[ ${LIBGL_ALWAYS_SOFTWARE:-0} == 1 ]]; then
        default_asan="detect_leaks=0:halt_on_error=1"
    fi
    ASAN_OPTIONS="${ASAN_OPTIONS:-$default_asan}" \
    UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
        "$out/test-gles-helper-asan" "$out/gles-helper-asan" build/gles-helper
}

build_android() {
    local ndk=${ANDROID_NDK_HOME:-$HOME/Android/ndk/28.2.13676358}
    local tools=$ndk/toolchains/llvm/prebuilt/linux-x86_64
    local acc=$tools/bin/aarch64-linux-android29-clang
    local readelf=$tools/bin/llvm-readelf

    if [[ ! -x $acc ]]; then
        echo "Android NDK clang not found at $acc" >&2
        exit 1
    fi

    "$acc" -std=c11 -O2 -Wall -Wextra -Werror \
        -ffunction-sections -fdata-sections -Wl,--gc-sections \
        -Wl,-z,max-page-size=16384 -s \
        gpu/gles-helper/gles_helper.c -ldl \
        -o "$out/gles-helper-android"

    "$acc" -std=c11 -O2 -Wall -Wextra -Werror \
        -ffunction-sections -fdata-sections -Wl,--gc-sections \
        -Wl,-z,max-page-size=16384 -s \
        gpu/gles-helper/test_gles_helper.c -lm \
        -o "$out/test-gles-helper-android"

    for elf in "$out/gles-helper-android" "$out/test-gles-helper-android"; do
        # Verify DT_NEEDED strictly subset of {libc.so, libdl.so, libm.so}
        local deps
        deps=$("$readelf" -d "$elf" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort)
        while IFS= read -r dep; do
            [[ -z $dep ]] && continue
            case "$dep" in
                libc.so|libdl.so|libm.so) ;;
                *)
                    echo "Unexpected DT_NEEDED in $elf: $dep" >&2
                    exit 1
                    ;;
            esac
        done <<< "$deps"

        # Verify every PT_LOAD segment has 16 KiB (0x4000) alignment
        "$readelf" -lW "$elf" | awk '
            $1 == "LOAD" { seen++; if ($NF != "0x4000") bad = 1 }
            END { exit (bad || !seen) }
        '
    done

    local size
    size=$(stat -c%s "$out/gles-helper-android")
    if (( size >= 102400 )); then
        echo "gles-helper-android too large: ${size} bytes (>= 100 KiB)" >&2
        exit 1
    fi

    echo "=== Android arm64 build verified ==="
    echo "Binary: $out/gles-helper-android (${size} bytes)"
    echo "DT_NEEDED:"
    "$readelf" -d "$out/gles-helper-android" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/  \1/p'
    echo "PT_LOAD alignments:"
    "$readelf" -lW "$out/gles-helper-android" | awk '$1 == "LOAD" { printf "  %s %s align=%s\n", $1, $2, $NF }'
}

case "$mode" in
    --host)    build_host ;;
    --test)    run_tests ;;
    --android) build_android ;;
    --all)     run_tests; build_android ;;
    *)
        echo "Usage: $0 [--host|--test|--android|--all]" >&2
        exit 2
        ;;
esac
