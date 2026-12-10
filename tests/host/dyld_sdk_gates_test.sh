#!/bin/sh
# Plain + ASan/UBSan run of the dyld linked-SDK gate test.
set -eu
cd "$(dirname "$0")/../.."
cc=${HOST_CLANG:-clang}
out=${OUT:-build/host-tests}
mkdir -p "$out"
for variant in plain sanitized; do
    flags=
    if [ "$variant" = sanitized ]; then flags='-fsanitize=address,undefined -fno-sanitize-recover=all'; fi
    "$cc" -std=gnu11 -Wall -Wextra -Werror -O1 -g $flags -DIOSWINE_LOADER_HOST_TEST \
        -Itests/host/loader-plugin -Iloader tests/host/dyld_sdk_gates_test.c tests/host/dyld_sdk_gates_stubs.c \
        -o "$out/dyld-sdk-gates-$variant"
    "$out/dyld-sdk-gates-$variant"
done
