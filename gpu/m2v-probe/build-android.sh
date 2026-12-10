#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
build=$(cd "$here/../.." && pwd)/build
rev=edfe6cad9d113f7647eafa46d13cfaf6fac94cd1
src=$build/m2v-src
export CARGO_HOME=$build/m2v-cargo CARGO_TARGET_DIR=$build/m2v-target TMPDIR=$build/m2v-tmp
mkdir -p "$TMPDIR"

case "$#:${1:-}" in
    1:--host)
        target_args=()
        release=$CARGO_TARGET_DIR/release
        output=m2v-probe-host
        ;;
    0:)
        target_args=(--target aarch64-linux-android)
        release=$CARGO_TARGET_DIR/aarch64-linux-android/release
        output=m2v-probe-android
        ndk=${ANDROID_NDK_HOME:-$HOME/Android/ndk/28.2.13676358}
        export CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang
        if [[ ! -x $CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER ]]; then
            echo "Missing NDK linker: $CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER" >&2
            exit 1
        fi
        ;;
    *) echo "usage: $0 [--host]" >&2; exit 1 ;;
esac

(
    flock 9
    if [[ ! -d $src ]]; then
        git clone --depth 1 --revision "$rev" https://github.com/UniXNU/metal2vulkan.git "$src"
    fi
    if [[ $(git -C "$src" rev-parse HEAD) != "$rev" ]]; then
        echo "Unexpected checkout at $src" >&2
        exit 1
    fi
    for patch in "$here/offscreen-icd.patch" "$here/host-monotonic-timestamps.patch"; do
        if ! git -C "$src" apply --reverse --check "$patch" 2>/dev/null; then
            git -C "$src" apply "$patch"
        fi
    done
) 9>"$build/m2v-fetch.lock"

cargo build --manifest-path "$here/Cargo.toml" --locked --release --features host-monotonic-timestamps \
    "${target_args[@]}" -j "${CARGO_BUILD_JOBS:-1}"
artifact=$(mktemp "$build/$output.XXXXXX")
trap 'rm -f "$artifact"' EXIT
install -m755 "$release/m2v-probe" "$artifact"
mv -f "$artifact" "$build/$output"
echo "$build/$output"
