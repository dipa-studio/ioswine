#!/usr/bin/env bash
# Run under the same compiler/build lock as the other host tests.
set -eu
cd "$(dirname "$0")/../.."
src=libsystem_kernel/src
out=build/tests/host/secitem-ipc
mkdir -p "$out"
# Resolve quoted linux.h from the host syscall shim for these sources.
cp "$src"/{ipc,launchd,svchost}.c "$out/"
for variant in plain sanitized; do
    flags=()
    if [[ $variant == sanitized ]]; then
        flags=(-fsanitize=address,undefined -fno-sanitize-recover=all)
    fi
    "${HOST_CLANG:-clang}" -std=gnu11 -O1 -g "${flags[@]}" -DSECITEM_REAL_IPC \
        -iquote tests/host/host-shim -iquote "$src" -pthread \
        tests/host/{secitem_test,secitem_ipc_transport}.c "$out"/{ipc,launchd,svchost}.c \
        "$src"/{secitem,secitem_store,container,xpcwire,pasteboard_bridge}.c -o "$out/$variant"
    "$out/$variant"
done
