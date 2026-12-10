#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
make metal-plugin metal-helper
dir=$(mktemp -d "$PWD/build/iwm1.XXXXXXXX")
trap 'rm -r "$dir"' EXIT
export IOSWINE_METAL_CACHE_DIR=$dir/unit-cache
bash gpu/metal-helper/build.sh --test
python3 gpu/metal-helper/test-layer-scene.py build/metal-helper-host "$dir/layer-scene"
export IOSWINE_METAL_CACHE_DIR=$dir/cache
fixture=build/metal-helper-fixture-$(rustc -vV | sed -n 's/^host: //p')
for mode in plain sanitized; do
    flags=(); if [[ $mode == sanitized ]]; then flags+=(-fsanitize=address,undefined -fno-sanitize-recover=all); fi
    bin=$dir/client-$mode
    "${HOST_CLANG:-clang}" -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -g -O1 "${flags[@]}" \
        -I"$fixture" gpu/metal-helper/test_client.c gpu/metal-plugin/{wire,wire087,pixels}.c -o "$bin"
    # sockaddr_un.sun_path is bounded even when the worktree prefix is long.
    echo "C client: $mode"; "$bin" build/metal-helper-host "${dir#"$PWD"/}/socket-$mode" 2>&1 | tee "$dir/$mode.log"
done
for artifact in 'msl SPIR-V' 'AIR SPIR-V' 'Vulkan pipeline data'; do
    grep -Fq "cache hit: $artifact" "$dir/sanitized.log"
    echo "fresh helper cache hit: $artifact"
done
