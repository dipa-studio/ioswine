#!/bin/sh
# Run from the repository root, independently of the Apple cache and SDK.
set -eu
out=build/tests/host/loader-boot
pinned=vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e
mkdir -p "$out"
for variant in plain sanitized; do
    flags=
    if [ "$variant" = sanitized ]; then flags='-fsanitize=address,undefined -fno-sanitize-recover=all'; fi
    "${HOST_CLANG:-clang}" -std=gnu11 -Wall -Wextra -Werror -O1 -g $flags \
        -DIOSWINE_LOADER_HOST_TEST -ffunction-sections -fdata-sections -Wl,--gc-sections \
        -Itests/host/loader-plugin -Iloader tests/host/loader_boot_test.c \
        loader/dyld_apis.c loader/macho.c loader/plugin.c tests/host/loader-plugin/pac_test.c \
        loader/dsc_path.c loader/swift_opt.c loader/objc_opt.c -o "$out/$variant"
    if [ "${1:-}" = --build-gate-fixture ]; then exit 0; fi
    "${HOST_CLANG:-clang}" -std=gnu11 -Wall -Wextra -Werror -O1 -g $flags \
        tools/prepare-dsc.c -o "$out/prepare-dsc-$variant"
    python3 tests/host/prepare_dsc_test.py "$out/prepare-dsc-$variant" "$out/$variant"
    for mode in paths slides order reexports rebase tpidrro gate-go gate-eof gate-bad; do
        "$out/$variant" "$mode"
        echo "$variant: $mode passed"
    done
    # The cache's preferred VA lies in the x86 ASan shadow gap. Use the plain
    # binary for the optional full pin; the synthetic fixtures run in both.
    if [ "$variant" = plain ] && [ -f "$pinned" ]; then
        for mode in pinned-cache pinned-cache-samples; do
            IOSWINE_DSC="$pinned" "$out/$variant" "$mode"
            echo "plain: $mode passed"
        done
    fi
done
