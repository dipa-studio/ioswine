#!/bin/sh
# Run the visibility wire regression with the same syscall shims as host_tests.sh.
set -eu
cd "$(dirname "$0")/../.."
mkdir -p build
work=$(mktemp -d build/fakeboard-visibility.XXXXXXXX)
trap 'rm -rf "$work"' EXIT
mkdir "$work/fb" "$work/present"
src=libsystem_kernel/src
protocol=android/surface/src/common
cp "$src/fakeboard.c" tests/host/host-shim/linux.h "$work/fb/"
cp "$src/present.c" tests/host/host-shim-present/linux.h "$work/present/"
for mode in plain sanitized; do
    set --
    if [ "$mode" = sanitized ]; then
        set -- -fsanitize=address,undefined -fno-sanitize-recover=all
    fi
    "${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra "$@" -DPRESENT_TEST \
        -iquote "$work/present" -iquote "$src" -iquote "$protocol" \
        tests/host/fakeboard_visibility_test.c "$work/fb/fakeboard.c" \
        "$src/xpcwire.c" "$src/bsxpc.c" "$protocol/protocol.c" -o "$work/$mode"
    "$work/$mode"
done
