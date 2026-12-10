#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
root=$PWD; build=$root/build
mkdir -p "$build"
common=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")
m2v_rev=edfe6cad9d113f7647eafa46d13cfaf6fac94cd1
mslc_rev=878fb060f0f0b68e05c1bad7697ed31e6e5e76ee
mslc=${MSLC_SRC:-$build/mslc}
# Worktrees reuse the main checkout's mslc source instead of cloning it again.
if [[ -z ${MSLC_SRC:-} && ! -d $build/mslc && $common != "$root" && -d $common/build/mslc ]] &&
   [[ $(git -C "$common/build/mslc" rev-parse HEAD 2>/dev/null) = "$mslc_rev" ]]; then
    mslc=$common/build/mslc
fi
checkout() {
    if [[ ! -d $1 ]]; then git clone --quiet --depth 1 --revision "$3" "$2" "$1"; fi
    [[ $(git -C "$1" rev-parse HEAD) = "$3" ]] || { echo "Wrong dependency revision: $1" >&2; exit 1; }
}
(
    flock 9
    if [[ ! -d $build/m2v-src && -d $common/build/m2v-src ]]; then ln -s "$common/build/m2v-src" "$build/m2v-src"; fi
    checkout "$build/m2v-src" https://github.com/UniXNU/metal2vulkan.git "$m2v_rev"
) 9>"$build/m2v-fetch.lock"
(
    flock 9
    checkout "$mslc" https://github.com/darlinghq/mslc.git "$mslc_rev"
) 9>"$build/mslc-fetch.lock"
cache=$(dirname "$(realpath "$build/m2v-src")")/m2v-cargo
if [[ -d $cache/registry ]]; then export CARGO_HOME=${CARGO_HOME:-$cache}; fi
export CARGO_TARGET_DIR=${CARGO_TARGET_DIR:-$build/metal-helper-cargo}
if [[ -n ${SCCACHE:-} && -z ${RUSTC_WRAPPER:-} ]]; then
    if [[ $SCCACHE == 1 ]]; then SCCACHE=$(command -v sccache || true); fi
    if [[ -x $SCCACHE ]]; then export RUSTC_WRAPPER=$SCCACHE; fi
fi
args=(); cmake_args=(); action=build; platform=host
case ${1:---host} in
    --test) action=test;;
    --android)
        platform=android; args+=(--target aarch64-linux-android)
        ndk=${ANDROID_NDK_HOME:-$HOME/Android/ndk/28.2.13676358}
        tools=$ndk/toolchains/llvm/prebuilt/linux-x86_64
        export CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER=$tools/bin/aarch64-linux-android29-clang
        export NDK_CXX_DIR=$tools/sysroot/usr/lib/aarch64-linux-android
        cmake_args+=(-DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=29 -DANDROID_STL=c++_static);;
    --host) ;;
    *) exit 2;;
esac
export MSLC_LIB_DIR=$build/mslc-$platform
# The stamp records what built libmslc.a; a matching stamp skips cmake entirely.
mslc_stamp="$mslc_rev ${cmake_args[*]}"
mslc_fresh() {
    [[ -f $1/.rev && $(<"$1/.rev") == "$mslc_stamp" ]] && [[ -n $(find "$1" -name libmslc.a -print -quit 2>/dev/null) ]]
}
if ! mslc_fresh "$MSLC_LIB_DIR" && [[ -z ${MSLC_SRC:-} && $common != "$root" && ${IOSWINE_BUILD_YATTEE_REVISIONS:-0} != 1 ]] && mslc_fresh "$common/build/mslc-$platform"; then
    MSLC_LIB_DIR=$common/build/mslc-$platform
fi
(
    flock 9
    if ! mslc_fresh "$MSLC_LIB_DIR"; then
        rm -f "$MSLC_LIB_DIR/.rev"
        cmake -S "$mslc" -B "$MSLC_LIB_DIR" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE=-O1 "${cmake_args[@]}"
        cmake --build "$MSLC_LIB_DIR" --target mslc -j "${JOBS:-2}"
        printf '%s\n' "$mslc_stamp" > "$MSLC_LIB_DIR/.rev"
    fi
) 9>"$MSLC_LIB_DIR.lock"
if [[ -d $cache/registry || ${CARGO_NET_OFFLINE:-false} == true ]]; then args+=(--offline); fi
suffix=
if [[ ${IOSWINE_BUILD_YATTEE_REVISIONS:-0} == 1 ]]; then
    cc=${HOST_CLANG:-clang}; ar=${AR:-ar}
    if [[ $platform == android ]]; then cc=$tools/bin/aarch64-linux-android29-clang; ar=$tools/bin/llvm-ar; fi
    "$cc" -std=c11 -O2 -fPIC -Wall -Wextra -Werror -c tests/apps/ClassicScroll/revision.c -o "$MSLC_LIB_DIR/scroll-revision.o"
    "$ar" rcs "$MSLC_LIB_DIR/libscroll_revision.a" "$MSLC_LIB_DIR/scroll-revision.o"
    args+=(--features yattee-scroll)
    suffix=-scroll
fi
cargo "$action" --locked --release --manifest-path gpu/metal-helper/Cargo.toml "${args[@]}" -j "${JOBS:-2}"
if [[ $action == build ]]; then
    from=$CARGO_TARGET_DIR; if [[ $platform == android ]]; then from+=/aarch64-linux-android; fi
    binary=$(mktemp "$build/metal-helper-$platform.XXXXXXXX")
    trap 'rm -f "$binary"' EXIT
    install -m755 "$from/release/ioswine-metal-helper" "$binary"
    mv -f "$binary" "$build/metal-helper-$platform$suffix"
    target=$(rustc -vV | sed -n 's/^host: //p')
    if [[ $platform == android ]]; then target=aarch64-linux-android; fi
    fixture=$build/metal-helper-fixture-$target
    xxd -i -n iw_air "$fixture/colored.metallib" > "$fixture/fixture.h"
    if [[ $platform == android ]]; then
        "$CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER" -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -O2 \
            -Wl,-z,max-page-size=16384 -I"$fixture" gpu/metal-helper/test_client.c gpu/metal-plugin/{wire,wire087,pixels}.c -o "$build/metal-selftest-android"
        # Do not accidentally link NDK unversioned static libdl stubs or a shared C++ runtime.
        deps=$("$tools/bin/llvm-readelf" -d "$build/metal-helper-android$suffix" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort)
        [[ $deps = $'libc.so\nlibdl.so\nlibm.so' ]] || { echo "Unexpected helper dependencies: $deps" >&2; exit 1; }
        for elf in "$build/metal-helper-android$suffix" "$build/metal-selftest-android"; do
            "$tools/bin/llvm-readelf" -lW "$elf" | awk '$1 == "LOAD" { seen++; if ($NF != "0x4000") bad=1 } END { exit bad || !seen }'
        done
    fi
fi
