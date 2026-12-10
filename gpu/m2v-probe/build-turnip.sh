#!/usr/bin/env bash
# Build the private Android Vulkan HAL from the Mesa release tarball, without installing it.
set -euo pipefail
out=$(cd "$(dirname "$0")/../.." && pwd)/build/080-turnip
ndk=${ANDROID_NDK_HOME:-$HOME/Android/ndk/28.2.13676358}
toolchain=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin
mkdir -p "$out"
scratch=$(mktemp -d "$out/mesa-build.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
cd "$scratch"

tarball=mesa-26.3.1.tar.xz
curl --fail --location --retry 2 --output "$tarball" "https://archive.mesa3d.org/$tarball"
echo "4e4e438eac7b840a9383988cbb7c08dad8041da544b9319fc26d319fa7348961  $tarball" | sha256sum -c -
tar -xf "$tarball"
cat > android.ini <<EOF
[constants]
toolchain = '$toolchain'
[binaries]
c = toolchain / 'aarch64-linux-android29-clang'
cpp = toolchain / 'aarch64-linux-android29-clang++'
ar = toolchain / 'llvm-ar'
strip = toolchain / 'llvm-strip'
pkg-config = 'pkgconf'
[built-in options]
cpp_args = ['-fno-exceptions', '-fno-rtti']
cpp_link_args = ['-static-libstdc++']
[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8'
endian = 'little'
[properties]
needs_exe_wrapper = true
pkg_config_libdir = '/nonexistent'
EOF
meson setup out mesa-26.3.1 --cross-file android.ini --wrap-mode=nofallback --buildtype=release \
    -Doptimization=2 -Dplatforms=android -Dplatform-sdk-version=29 -Dandroid-stub=true \
    -Dandroid-libbacktrace=disabled -Degl=disabled -Dgallium-drivers= -Dvulkan-drivers=freedreno \
    -Dfreedreno-kmds=kgsl -Dllvm=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dzstd=disabled
ninja -C out -j "${JOBS:-2}" src/freedreno/vulkan/{libvulkan_freedreno.so,freedreno_icd.armv8.json}
meson install -C out --no-rebuild --tags runtime --strip --destdir "$scratch/stage"
hal=stage/usr/local/lib/libvulkan_freedreno.so
file "$hal"
readelf -d "$hal"
mv "$hal" "$out/turnip-ad07xx-080.so"
sha256sum "$out/turnip-ad07xx-080.so"
