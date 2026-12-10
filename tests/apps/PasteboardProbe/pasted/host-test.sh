#!/usr/bin/env bash
# Run the existing listener transport assertions against the exact private name.
set -euo pipefail
src=tests/apps/PasteboardProbe/pasted
out=build/pasteboard-pasted/host
mkdir -p "$out"
cp libsystem_kernel/src/{ipc.c,launchd.c,xpcwire.c,*.h} "$out/"
cp tests/host/host-shim/linux.h "$out/linux.h"
for variant in plain sanitized; do
    flags=()
    if [[ $variant == sanitized ]]; then flags=(-fsanitize=address,undefined -fno-sanitize-recover=all); fi
    "${CC:-clang}" -std=gnu11 -g -O1 "${flags[@]}" -iquote "$out" -iquote tests/host \
        -include "$src/listener.h" tests/host/launchd_listener_test.c "$out/launchd.c" "$out/xpcwire.c" \
        -pthread -o "$out/transport-$variant"
    "$out/transport-$variant"
done
