#!/usr/bin/env bash
# Build and verify the standalone IWPB v1 Android <-> iOS guest clipboard bridge
# on the Linux host (plain + ASan/UBSan C tests, Android API 34/36 javac checks,
# Java unit tests + live C-client <-> Java-server Unix socket interop,
# arm64e freestanding LSK object, and Android NDK JNI cross-compile).
set -euo pipefail

cd "$(dirname "$0")/../../../.."
mkdir -p build/tmp
out_rel=$(mktemp -d "build/tmp/cb.XXXXXXXX")
out="$PWD/$out_rel"
trap 'rm -rf -- "$out"' EXIT

CC="${CC:-clang}"
SDK_ROOT="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/Android}}"
NDK="${ANDROID_NDK_HOME:-$(ls -d "$HOME"/Android/ndk/* 2>/dev/null | sort -V | tail -n 1 || true)}"

echo "== 1. Compile Java bridge against Android API 34 and API 36 =="
compiled_api=0
for api in 34 36; do
    jar="$SDK_ROOT/platforms/android-$api/android.jar"
    if [[ -f "$jar" ]]; then
        mkdir -p "$out/classes-$api"
        javac --release 8 -Xlint:all -Werror -classpath "$jar" -d "$out/classes-$api" \
            android/surface/src/server/ClipboardBridgeCore.java \
            android/surface/src/server/ClipboardBridge.java
        echo "javac android-$api: OK"
        compiled_api=$((compiled_api + 1))
    fi
done
if [[ "$compiled_api" -eq 0 ]]; then
    echo "error: neither android-34 nor android-36 android.jar found under $SDK_ROOT" >&2
    exit 1
fi

echo "== 2. Host C unit & integration tests (plain + ASan/UBSan) =="
for variant in plain asan; do
    flags=(-std=gnu11 -O1 -g -Wall -Wextra -Werror)
    if [[ "$variant" == asan ]]; then
        flags+=(-fsanitize=address,undefined -fno-sanitize-recover=all)
    fi
    "$CC" "${flags[@]}" \
        -iquote libsystem_kernel/src \
        -iquote android/surface/src/server \
        -iquote guest/pasteboard \
        tests/host/pasteboard_bridge_test.c \
        libsystem_kernel/src/pasteboard_bridge.c \
        android/surface/src/server/clipboard_bridge_jni.c \
        guest/pasteboard/bridge_adapter.c \
        -lpthread -o "$out/pasteboard_bridge_test_$variant"
    "$out/pasteboard_bridge_test_$variant" "$out_rel"
done

echo "== 3. Host Java tests + live C <-> Java Unix socket interop =="
mkdir -p "$out/java-host"
javac --release 8 -Xlint:all -Werror -d "$out/java-host" \
    android/surface/src/server/ClipboardBridgeCore.java
javac -Xlint:all -Werror -cp "$out/java-host" -d "$out/java-host" \
    android/surface/tests/host/ClipboardBridgeTest.java
java -cp "$out/java-host" org.ioswine.surface.ClipboardBridgeTest \
    --c-client "$out/pasteboard_bridge_test_plain" "$out_rel/interop-plain.sock"
java -cp "$out/java-host" org.ioswine.surface.ClipboardBridgeTest \
    --c-client "$out/pasteboard_bridge_test_asan" "$out_rel/interop-asan.sock"

echo "== 4. Freestanding arm64e LSK object check (zero undefined symbols) =="
"$CC" -target arm64e-apple-ios17.0 -ffreestanding -nostdlib \
    -fno-stack-protector -fno-builtin -O2 -Wall -Wextra -Werror \
    -fptrauth-calls -fptrauth-returns \
    -Ilibsystem_kernel/src \
    -c libsystem_kernel/src/pasteboard_bridge.c \
    -o "$out/pasteboard_bridge_lsk.o"
if [[ -n "$NDK" && -x "$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm" ]]; then
    undef=$("$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm" -u "$out/pasteboard_bridge_lsk.o")
    if [[ -n "$undef" ]]; then
        echo "error: undefined symbols in freestanding pasteboard_bridge.o:" >&2
        echo "$undef" >&2
        exit 1
    fi
    echo "freestanding arm64e pasteboard_bridge.o: OK (0 undefined symbols)"
fi

echo "== 5. Android NDK API 34 JNI cross-compile check =="
if [[ -n "$NDK" && -x "$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android34-clang" ]]; then
    "$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android34-clang" \
        -std=gnu11 -O2 -shared -fPIC -Wall -Wextra -Werror \
        -DIOSWINE_CLIPBOARD_JNI \
        -iquote libsystem_kernel/src \
        -iquote android/surface/src/server \
        android/surface/src/server/clipboard_bridge_jni.c \
        libsystem_kernel/src/pasteboard_bridge.c \
        -llog -o "$out/libioswine-clipboard-jni.so"
    echo "NDK aarch64-linux-android34 JNI .so: OK"
fi

echo "test_clipboard_bridge: ALL CHECKS PASSED"
