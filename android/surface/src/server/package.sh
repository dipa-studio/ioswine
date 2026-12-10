#!/bin/bash
# ioswine-surface packaging: gradle-free APK build + test client binary.
#
# Prerequisites (see BUILD.md):
#   ANDROID_NDK_HOME = ~/workspace/tools/android-ndk-r28c
#   ANDROID_SDK_ROOT with build-tools 34.0.0+ (aapt2, d8, zipalign, apksigner)
#   JDK with javac (17+).
#   A debug keystore is generated on first run (debug.keystore, "android").
#
# Usage:
#   ./package.sh            # builds APK + client binary into build/
#   ./package.sh install    # also installs the APK on the device ($DEV_SERIAL)
#   ./package.sh client     # only the client binary
set -euo pipefail
# package.sh lives in src/server/; the tree root is two levels up.
cd "$(dirname "$0")/../.."

# Locate NDK: env -> ~/workspace/tools/android-ndk-r28c -> ~/Android/ndk/*
if [ -n "${ANDROID_NDK_HOME:-}" ] && [ -d "$ANDROID_NDK_HOME" ]; then
    NDK="$ANDROID_NDK_HOME"
elif [ -n "${HOME:-}" ] && [ -d "$HOME/workspace/tools/android-ndk-r28c" ]; then
    NDK="$HOME/workspace/tools/android-ndk-r28c"
elif [ -n "${HOME:-}" ]; then
    NDK="$(ls -d "$HOME"/Android/ndk/* 2>/dev/null | sort -V | tail -n 1 || true)"
else
    NDK=""
fi
[ -n "${NDK:-}" ] && [ -d "$NDK" ] || { echo "error: Android NDK not found (checked ANDROID_NDK_HOME, ~/workspace/tools/android-ndk-r28c, ~/Android/ndk)" >&2; exit 1; }
# Export the resolved NDK for CMake and the tools below.
export ANDROID_NDK_HOME="$NDK"
NDK_BIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
[ -x "$NDK_BIN/clang" ] && [ -x "$NDK_BIN/llvm-readelf" ] && [ -x "$NDK_BIN/llvm-strip" ] || {
    echo "error: Android NDK LLVM toolchain incomplete under $NDK_BIN" >&2
    exit 1
}

validate_bool() {
    case "$2" in
        0|1) ;;
        *) echo "error: invalid $1 (expected 0 or 1, got '$2')" >&2; exit 2 ;;
    esac
}

validate_bool SURFACE_SCANOUT "${SURFACE_SCANOUT:-0}"
validate_bool SURFACE_SCANOUT_TIMING "${SURFACE_SCANOUT_TIMING:-0}"
validate_bool SURFACE_SCANOUT_TWO_CREDITS "${SURFACE_SCANOUT_TWO_CREDITS:-0}"

OUT="${SURFACE_OUT_DIR:-build}"
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
REPO_KEYSTORE="$PWD/../../build/surface/debug.keystore"
EXPLICIT_KEYSTORE=0
if [ -n "${SURFACE_KEYSTORE:-}" ]; then
    KEYSTORE="$SURFACE_KEYSTORE"
    EXPLICIT_KEYSTORE=1
elif [ -f "$REPO_KEYSTORE" ] && [ -s "$REPO_KEYSTORE" ]; then
    KEYSTORE="$REPO_KEYSTORE"
else
    KEYSTORE="$OUT/debug.keystore"
fi
api=34
scanout=OFF
timing=OFF
two_credits=OFF
timing_inc=${IOSWINE_TIMING_INCLUDE:-$PWD/../../tests/apps/MetalDrawableProbe/timing}
scanout_src=()
scanout_libs=()
if [[ "${SURFACE_SCANOUT:-0}" == 1 ]]; then
    api=29
    scanout=ON
    scanout_src=(-DIOSWINE_AHB_SCANOUT=1 src/server/scanout.c)
fi
if [[ ${SURFACE_SCANOUT_TIMING:-0} == 1 ]]; then
    [[ $scanout == ON && -f $timing_inc/frame_marker.h ]] || { echo 'timing requires SURFACE_SCANOUT=1 and frame_marker.h' >&2; exit 1; }
    timing=ON
    scanout_src+=(-DIOSWINE_SCANOUT_TIMING=1 -I"$timing_inc" src/server/scanout_timing.c)
    scanout_libs+=(-ldl)
fi
if [[ ${SURFACE_SCANOUT_TWO_CREDITS:-0} == 1 ]]; then
    [[ $scanout == ON ]] || { echo 'two credits require SURFACE_SCANOUT=1' >&2; exit 1; }
    two_credits=ON
    scanout_src+=(-DIOSWINE_SCANOUT_TWO_CREDITS=1)
    scanout_libs+=(-ldl)
fi
[ -x "$NDK_BIN/aarch64-linux-android${api}-clang" ] || {
    echo "error: NDK at $NDK lacks aarch64-linux-android${api}-clang (arm64 API $api required)" >&2
    exit 1
}

find_sdk_tools() {
    local candidates=() seen=""
    add_candidate() {
        local dir=$1
        [ -n "$dir" ] && [ -d "$dir" ] || return 0
        case ":$seen:" in *":$dir:"*) return 0 ;; esac
        seen="${seen:+$seen:}$dir"
        candidates+=("$dir")
    }
    add_candidate "${ANDROID_SDK_ROOT:-}"
    add_candidate "${ANDROID_HOME:-}"
    [ -n "${HOME:-}" ] && add_candidate "$HOME/workspace/tools/android-sdk"
    [ -n "${HOME:-}" ] && add_candidate "$HOME/Android/Sdk"
    [ -n "${HOME:-}" ] && add_candidate "$HOME/Android"

    SDK=""
    BT=""
    ANDROID_JAR=""
    for cand in "${candidates[@]+"${candidates[@]}"}"; do
        local bt="" jar=""
        if [ -d "$cand/build-tools/34.0.0" ]; then
            bt="$cand/build-tools/34.0.0"
        else
            bt="$(ls -d "$cand"/build-tools/*/ 2>/dev/null | sort -V | tail -1 || true)"
            bt="${bt%/}"
        fi
        if [ -f "$cand/platforms/android-34/android.jar" ]; then
            jar="$cand/platforms/android-34/android.jar"
        else
            jar="$(ls "$cand"/platforms/android-*/android.jar 2>/dev/null | sort -V | tail -1 || true)"
        fi
        if [ -n "$bt" ] && [ -n "$jar" ]; then
            SDK="$cand"; BT="$bt"; ANDROID_JAR="$jar"; break
        fi
        [ -z "$SDK" ] && SDK="$cand"
        [ -z "$BT" ] && [ -n "$bt" ] && BT="$bt"
        [ -z "$ANDROID_JAR" ] && [ -n "$jar" ] && ANDROID_JAR="$jar"
    done

    local missing=()
    if [ -z "$BT" ] || [ ! -x "$BT/aapt2" ]; then missing+=("build-tools/<ver>/aapt2"); fi
    if [ -z "$BT" ] || [ ! -x "$BT/d8" ]; then missing+=("build-tools/<ver>/d8"); fi
    command -v javac >/dev/null || missing+=("JDK javac on PATH");
    if [ -z "$BT" ] || [ ! -x "$BT/zipalign" ]; then missing+=("build-tools/<ver>/zipalign"); fi
    if [ -z "$BT" ] || [ ! -x "$BT/apksigner" ]; then missing+=("build-tools/<ver>/apksigner"); fi
    if [ -z "$ANDROID_JAR" ] || [ ! -f "$ANDROID_JAR" ]; then missing+=("platforms/android-34/android.jar"); fi

    if [ ${#missing[@]} -gt 0 ]; then
        echo "error: Android SDK components missing for gradle-free APK build:" >&2
        for m in "${missing[@]}"; do echo "  - missing: $m" >&2; done
        echo "  searched SDK roots: ${candidates[*]:-(none found)}" >&2
        echo "  install build-tools;34.0.0 and platforms;android-34 under \$ANDROID_SDK_ROOT or ~/workspace/tools/android-sdk" >&2
        exit 1
    fi

    AAPT2="$BT/aapt2"; ZIPALIGN="$BT/zipalign"; APKSIGNER="$BT/apksigner"

    # keytool: prefer PATH, then JAVA_HOME, then the Temurin JRE kept in
    # ~/workspace/tools.
    if command -v keytool >/dev/null 2>&1; then
        KEYTOOL="keytool"
    elif [ -n "${JAVA_HOME:-}" ] && [ -x "$JAVA_HOME/bin/keytool" ]; then
        KEYTOOL="$JAVA_HOME/bin/keytool"
    elif [ -n "${HOME:-}" ]; then
        KEYTOOL="$(ls -d "$HOME"/workspace/tools/jdk-*/bin/keytool 2>/dev/null | head -1 || true)"
    else
        KEYTOOL=""
    fi
    [ -n "${KEYTOOL:-}" ] || { echo "error: keytool not found (need a JDK/JRE with keytool)" >&2; exit 1; }
}

verify_native_libs() {
    local lib_root=$1 abis so name deps dep
    abis=$(find "$lib_root" -mindepth 1 -maxdepth 1 -type d -printf '%f\n' | LC_ALL=C sort)
    [ "$abis" = "arm64-v8a" ] || { echo "error: unexpected ABI set in APK lib/: $abis" >&2; exit 1; }
    for so in "$lib_root/arm64-v8a"/*.so; do
        [ -f "$so" ] || { echo "error: no native .so libraries staged in $lib_root/arm64-v8a" >&2; exit 1; }
        name=${so##*/}
        # Drain the full header: under pipefail, grep -q can close the pipe
        # just before llvm-readelf flushes, failing even a valid arm64 binary.
        "$NDK_BIN/llvm-readelf" -h "$so" | grep -E 'Machine:[[:space:]]+AArch64' >/dev/null || {
            echo "error: $name is not an AArch64 ELF binary" >&2
            exit 1
        }
        "$NDK_BIN/llvm-readelf" -lW "$so" | awk '
            $1 == "LOAD" { seen++; if ($NF != "0x4000") bad = 1 }
            END { exit (bad || !seen) }
        ' || {
            echo "error: $name does not have 16 KiB (0x4000) PT_LOAD alignment" >&2
            exit 1
        }
        deps=$("$NDK_BIN/llvm-readelf" -d "$so" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort)
        while IFS= read -r dep; do
            [ -n "$dep" ] || continue
            case "$name:$dep" in
                libioswine-surface.so:libandroid.so|libioswine-surface.so:liblog.so|libioswine-surface.so:libEGL.so|libioswine-surface.so:libGLESv2.so|libioswine-surface.so:libm.so|libioswine-surface.so:libdl.so|libioswine-surface.so:libc.so) ;;
                libioswine-document-copy.so:libc.so|libioswine-document-copy.so:libdl.so|libioswine-document-copy.so:libm.so) ;;
                libioswine-storage.so:libc.so|libioswine-storage.so:libdl.so|libioswine-storage.so:libm.so) ;;
                *)
                    echo "error: unexpected DT_NEEDED in $name: $dep" >&2
                    exit 1
                    ;;
            esac
        done <<< "$deps"
    done
}

build_client() {
    echo "== building test client (arm64, API 34) =="
    # NOTE: no -lpthread here — bionic has pthread in libc and the NDK
    # linker has no libpthread.a; -lpthread is host-only (see BUILD.md).
    "$NDK_BIN/clang" \
        --target=aarch64-linux-android34 \
        -std=c11 -O2 -Wall -Wextra -Wl,-z,max-page-size=16384 \
        -I src/common \
        src/client/ioswine-client.c src/common/protocol.c \
        -o "$OUT/ioswine-client" -lm
    "$NDK_BIN/llvm-strip" "$OUT/ioswine-client" || true
    ls -l "$OUT/ioswine-client"
}

build_apk() {
    find_sdk_tools
    if [ "$EXPLICIT_KEYSTORE" = 1 ] && [ "${SURFACE_ALLOW_NEW_KEYSTORE:-0}" != 1 ]; then
        [ -f "$KEYSTORE" ] && [ -s "$KEYSTORE" ] || {
            echo "error: explicit SURFACE_KEYSTORE does not exist or is empty: $KEYSTORE" >&2
            exit 1
        }
    fi

    echo "== building server .so (NDK r28, arm64-v8a, API $api) =="
    rm -rf "$OUT/server-cmake"
    if command -v cmake >/dev/null 2>&1 && cmake --version >/dev/null 2>&1; then
        [ -f "$NDK/build/cmake/android.toolchain.cmake" ] || {
            echo "error: missing NDK CMake toolchain: $NDK/build/cmake/android.toolchain.cmake" >&2
            exit 1
        }
        # Keep the Ninja tree between APK builds so only changed sources rebuild; CLEAN=1 starts fresh.
        cmake_gen=()
        if command -v ninja >/dev/null 2>&1; then cmake_gen=(-G Ninja); fi
        cmake_key=$(printf '%s\n' "$NDK" "$api" "$scanout" "$timing" "$timing_inc" "$two_credits" "${cmake_gen[*]-}" | cksum | cut -d' ' -f1)
        cmake_dir=$(cd ../.. && pwd)/build/surface/cmake-$api-$cmake_key
        [ "${CLEAN:-0}" != 1 ] || rm -rf "$cmake_dir"
        mkdir -p "$OUT/server-cmake"
        cmake -S src/server -B "$cmake_dir" ${cmake_gen[@]+"${cmake_gen[@]}"} \
            -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
            -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="android-$api" -DIOSWINE_AHB_SCANOUT="$scanout" \
            -DIOSWINE_SCANOUT_TIMING="$timing" -DIOSWINE_TIMING_INCLUDE="$timing_inc" \
            -DIOSWINE_SCANOUT_TWO_CREDITS="$two_credits" \
            -DCMAKE_SHARED_LINKER_FLAGS="-Wl,-z,max-page-size=16384" \
            -DCMAKE_BUILD_TYPE=Release
        cmake --build "$cmake_dir" --parallel "${JOBS:-${RELEASE_JOBS:-2}}"
        cp "$cmake_dir/libioswine-surface.so" "$OUT/server-cmake/libioswine-surface.so"
    else
        echo "note: cmake unavailable; compiling libioswine-surface.so directly with NDK clang"
        mkdir -p "$OUT/server-cmake"
        "$NDK_BIN/clang" \
            --target="aarch64-linux-android$api" \
            -shared -fPIC -std=c11 -O2 -Wall -Wextra -fvisibility=hidden \
            -Wl,-soname,libioswine-surface.so -Wl,-z,max-page-size=16384 \
            -I src/common -iquote ../../libsystem_kernel/src -DESB_CODEC_ONLY=1 -DPHOTOS_WIRE_ONLY=1 \
            src/server/server.c \
            ${scanout_src[@]+"${scanout_src[@]}"} \
            src/server/presenter_jni.c \
            src/server/document_picker.c \
            src/server/safari_bridge.c \
            src/server/media_export_bridge.c \
            src/server/sysinfo.c \
            src/common/protocol.c \
            src/common/touch_input.c \
            ../../libsystem_kernel/src/export_share_bridge.c \
            ../../libsystem_kernel/src/photos_bridge.c \
            -o "$OUT/server-cmake/libioswine-surface.so" \
            -landroid -llog -lEGL -lGLESv2 ${scanout_libs[@]+"${scanout_libs[@]}"}
    fi

    echo "== packaging APK (aapt2, no gradle) =="
    rm -rf "$OUT/apk" "$OUT/ioswine-surface.unaligned.apk" "$OUT/ioswine-surface.aligned.apk"
    mkdir -p "$OUT/apk/lib/arm64-v8a"
    cp "$OUT/server-cmake/libioswine-surface.so" "$OUT/apk/lib/arm64-v8a/"
    "$NDK_BIN/clang" --target="aarch64-linux-android$api" \
        -std=c11 -O2 -Wall -Wextra -Werror -Wl,-z,max-page-size=16384 -DPHOTOS_STAGING_ONLY=1 \
        -iquote ../../libsystem_kernel/src src/server/document_copy.c ../../libsystem_kernel/src/photos_bridge.c \
        -o "$OUT/apk/lib/arm64-v8a/libioswine-document-copy.so"
    "$NDK_BIN/clang" --target="aarch64-linux-android$api" \
        -std=c11 -O2 -Wall -Wextra -Werror -Wl,-z,max-page-size=16384 -DISWS_STORAGE_HELPER src/server/sysinfo.c \
        -o "$OUT/apk/lib/arm64-v8a/libioswine-storage.so"
    verify_native_libs "$OUT/apk/lib"
    mkdir -p "$OUT/apk/classes"
    javac --release 8 -Xlint:-options -classpath "$ANDROID_JAR" -d "$OUT/apk/classes" \
        src/server/*.java
    "$BT/d8" --min-api "$api" --lib "$ANDROID_JAR" --output "$OUT/apk" \
        "$OUT"/apk/classes/org/ioswine/surface/*.class
    # Only the launch theme is a resource; Java builds every view.
    rm -rf "$OUT/res"
    mkdir -p "$OUT/res"
    "$AAPT2" compile --dir src/server/res -o "$OUT/res/theme.zip"
    "$AAPT2" link -o "$OUT/ioswine-surface.unaligned.apk" \
        -I "$ANDROID_JAR" \
        --manifest src/server/AndroidManifest.xml \
        --min-sdk-version "$api" --target-sdk-version 34 \
        --version-code 1 --version-name 2.0 \
        "$OUT/res/theme.zip"
    # Add the native library (uncompressed, page-aligned for the loader).
    (cd "$OUT/apk" && zip -0 -r "$OUT/ioswine-surface.unaligned.apk" lib/ classes.dex >/dev/null)
    "$ZIPALIGN" -f -p 4 "$OUT/ioswine-surface.unaligned.apk" "$OUT/ioswine-surface.aligned.apk"

    if [ ! -f "$KEYSTORE" ]; then
        echo "== generating debug keystore at $KEYSTORE =="
        "$KEYTOOL" -genkeypair -keystore "$KEYSTORE" -storepass android \
            -keypass android -alias ioswine-debug -keyalg RSA -keysize 2048 \
            -validity 10000 -dname "CN=ioswine debug, OU=ioswine, O=ioswine, C=HU"
    fi
    "$KEYTOOL" -list -keystore "$KEYSTORE" -storepass android -alias ioswine-debug >/dev/null || {
        echo "error: keystore $KEYSTORE does not contain expected alias 'ioswine-debug'" >&2
        exit 1
    }
    "$APKSIGNER" sign --ks "$KEYSTORE" --ks-pass pass:android \
        --key-pass pass:android --ks-key-alias ioswine-debug \
        --out "$OUT/ioswine-surface.apk" "$OUT/ioswine-surface.aligned.apk"
    "$ZIPALIGN" -c -p 4 "$OUT/ioswine-surface.apk"
    "$APKSIGNER" verify --verbose --print-certs "$OUT/ioswine-surface.apk"
    if [ -n "${SURFACE_KEYSTORE_SHA256:-}" ]; then
        expected_cert_sha=$(printf '%s' "$SURFACE_KEYSTORE_SHA256" | tr 'A-F' 'a-f' | tr -d ':')
        case "$expected_cert_sha" in
            *[!0-9a-f]*) echo "error: invalid SURFACE_KEYSTORE_SHA256" >&2; exit 2 ;;
        esac
        [ "${#expected_cert_sha}" = 64 ] || {
            echo "error: invalid SURFACE_KEYSTORE_SHA256 (expected 64 hex chars)" >&2
            exit 2
        }
        actual_cert_sha=$("$APKSIGNER" verify --print-certs "$OUT/ioswine-surface.apk" \
            | sed -n 's/.*certificate SHA-256 digest: //p' | head -n 1 | tr 'A-F' 'a-f')
        [ "$actual_cert_sha" = "$expected_cert_sha" ] || {
            echo "error: APK signer cert SHA-256 mismatch (got '$actual_cert_sha', expected '$expected_cert_sha')" >&2
            exit 1
        }
    fi
    ls -l "$OUT/ioswine-surface.apk"
}

case "${1:-all}" in
    client) build_client ;;
    apk)    build_apk ;;
    all)    build_client; build_apk ;;
    install)
        build_client; build_apk
        adb ${DEV_SERIAL:+-s "$DEV_SERIAL"} install -r "$OUT/ioswine-surface.apk"
        adb ${DEV_SERIAL:+-s "$DEV_SERIAL"} push "$OUT/ioswine-client" /data/local/tmp/ioswine-client
        adb ${DEV_SERIAL:+-s "$DEV_SERIAL"} shell chmod 755 /data/local/tmp/ioswine-client
        echo "installed. Launch the app, then run:"
        echo "  adb shell /data/local/tmp/ioswine-client"
        ;;
    *) echo "usage: $0 [all|apk|client|install]"; exit 2 ;;
esac
