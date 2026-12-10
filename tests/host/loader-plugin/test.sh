#!/bin/sh
set -eu
src=tests/host/loader-plugin
out=build/tests/host/loader-plugin
root=$out/root
guest=/System/Library/Extensions/Probe.bundle/Probe
mkdir -p "$root/usr/lib" "$root$(dirname "$guest")"
cc=${HOST_CLANG:-clang}
ld=${LD64:?run make loader-plugin-test}
compile() { "$cc" -target "$1-apple-ios17" -ffreestanding -fno-stack-protector -O1 -c "$2" -o "$3"; }
link() { arch=$1; shift; "$ld" -arch "$arch" -platform_version ios 17.0 17.0 -fixup_chains "$@"; }
compile arm64 "$src/cache.c" "$out/cache.o"
link arm64 -dylib -install_name /usr/lib/libobjc.A.dylib "$out/cache.o" -o "$root/usr/lib/libobjc.A.dylib"
compile arm64 "$src/probe.m" "$out/probe.o"
link arm64 -bundle "$out/probe.o" "$src/libobjc.tbd" -o "$root$guest"
cp "$src/Info.plist" "$(dirname "$root$guest")/Info.plist"
link arm64 -dylib -install_name /Library/Probe.dylib "$out/probe.o" "$src/libobjc.tbd" -o "$root$guest.dylib"
compile arm64 "$src/guest.m" "$out/guest.o"
link arm64 -e _main "$out/guest.o" "$src/libobjc.tbd" "$src/libdyld.tbd" "$src/Foundation.tbd" -needed_library tests/libsys/libSystem.tbd -o "$out/guest-probe"
ln -sfn Probe "$root$guest.link"
ln -sfn Probe.bundle "$(dirname "$root$(dirname "$guest")")/Alias.bundle"
python3 "$src/fixture_variants.py" "$root$guest"
"$cc" -target arm64e-apple-ios17 -ffreestanding -fno-builtin -O2 -S -emit-llvm -Iloader \
    libsystem_kernel/src/init.c -o "$out/init.ll"
python3 "$src/tpro_pac.py" "$out/init.ll"
build_iokit_test() {
    name=$1; shift
    "$cc" -std=gnu11 -Wall -Wextra -Werror -O1 -g -fno-sanitize-recover=all "$@" \
        -DIOSWINE_LOADER_HOST_TEST -ffunction-sections -fdata-sections -I"$src" -Iloader -Wl,--gc-sections \
        "$src/iokit_trap_test.c" loader/lsk.c loader/macho.c loader/dsc.c loader/dsc_path.c -o "$out/$name"
}
build_iokit_test iokit-sigsys -fsanitize=address,undefined
"$out/iokit-sigsys"
if [ -f "${DSC:-}" ]; then
    # The cache's fixed virtual addresses overlap the x86 ASan shadow gap.
    build_iokit_test iokit-cache -fsanitize=undefined
    "$out/iokit-cache" "$DSC" build/libsystem_kernel.dylib
else
    echo 'SKIP IOKit export/patch inspection: no DSC supplied'
fi
for variant in plain sanitized; do
    flags=
    if [ "$variant" = sanitized ]; then flags='-fsanitize=address,undefined -fno-sanitize-recover=all'; fi
    "$cc" -std=gnu11 -Wall -Wextra -Werror -O1 -g $flags -DIOSWINE_LOADER_HOST_TEST \
        -ffunction-sections -fdata-sections -I"$src" -Iloader -Wl,--gc-sections \
        "$src/export_sort_test.c" -o "$out/sort-$variant"
    "$out/sort-$variant"
    "$cc" -std=gnu11 -Wall -Wextra -Werror -O1 -g $flags -pthread -DIOSWINE_LOADER_HOST_TEST \
        -ffunction-sections -fdata-sections -I"$src" -Iloader -Wl,--gc-sections \
        -Wl,--wrap=dsc_image,--wrap=dsc_cached_image "$src/host_test.c" \
        loader/dyld_apis.c loader/macho.c loader/plugin.c "$src/pac_test.c" loader/dsc_path.c \
        loader/swift_opt.c loader/objc_opt.c -o "$out/$variant"
    "$out/$variant" "$root" "$guest" pac
    "$out/$variant" "$root" "$guest" load
    "$out/$variant" "$root" "$guest.dylib" load
    "$out/$variant" "$root" "$guest.arm64e-parser" load
    for suffix in link missing truncated badcpu badtype badcmd badseg badchain badbind missingdep; do
        "$out/$variant" "$root" "$guest.$suffix" reject
    done
    for path in /proc/self/exe "${guest%/Probe}/../Probe.bundle/Probe" /System/Library/Extensions/Alias.bundle/Probe; do
        "$out/$variant" "$root" "$path" reject
    done
    echo "$variant: negative controls passed"
done
