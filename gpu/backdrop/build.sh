#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/../.."
common=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")
shared=$common/build/m2v-src/../m2v-cargo
if [[ -d $shared/registry ]]; then export CARGO_HOME=${CARGO_HOME:-$(realpath "$shared")}; fi
export CARGO_TARGET_DIR=${CARGO_TARGET_DIR:-$PWD/build/backdrop-cargo}
export ANDROID_NDK_HOME=${ANDROID_NDK_HOME:-$HOME/Android/ndk/28.2.13676358}
target=(); platform=host; subdir=
case ${1:---host} in
    --host) ;;
    --android)
        platform=android; target=(--target aarch64-linux-android); subdir=/aarch64-linux-android
        tools=$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin
        export CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER=$tools/aarch64-linux-android29-clang;;
    *) echo "usage: $0 [--host|--android]" >&2; exit 2;;
esac
cargo build --locked --release --manifest-path gpu/backdrop/Cargo.toml --features probe "${target[@]}"
mkdir -p build
binary=$(mktemp "$PWD/build/backdrop-$platform.XXXXXXXX")
trap 'rm -f "$binary"' EXIT
install -m755 "$CARGO_TARGET_DIR$subdir/release/backdrop-probe" "$binary"
if [[ $platform == android ]]; then
    "$tools/llvm-readelf" -lW "$binary" | awk '$1 == "LOAD" { n++; if ($NF != "0x4000") bad=1 } END { exit bad || !n }'
    "$tools/llvm-readelf" -d "$binary" | grep NEEDED
fi
mv "$binary" "build/backdrop-$platform"
echo "$PWD/build/backdrop-$platform"
