#!/bin/sh
# Run from the repository root; real bundles are optional extra arguments.
set -eu
out=build/tests/host/loader-trie-lazybind
mkdir -p "$out"
for variant in plain sanitized; do
    flags=
    if [ "$variant" = sanitized ]; then flags='-fsanitize=address,undefined -fno-sanitize-recover=all'; fi
    "${HOST_CLANG:-clang}" -std=gnu11 -Wall -Wextra -Werror -O1 -g $flags \
        -DIOSWINE_LOADER_HOST_TEST -ffunction-sections -fdata-sections -Wl,--gc-sections \
        -Itests/host/loader-plugin -Iloader tests/host/loader_trie_lazybind_test.c \
        loader/dsc_path.c -o "$out/$variant"
    "$out/$variant" "$@"
    echo "$variant: passed"
done
