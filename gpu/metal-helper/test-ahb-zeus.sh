#!/usr/bin/env bash
# Lead-only headless gralloc/Vulkan check: does not start an Activity or connect to the presenter.
set -euo pipefail
cd "$(dirname "$0")/../.."
dev=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")/tools/dev.sh
"$dev" verify-device
src=${IOSWINE_METAL_BUILD_DIR:-$PWD/build}/metal-helper-android
name=metal-ahb-control-$(sha256sum "$src" | cut -c1-12)
base=/data/local/tmp/ioswine
"$dev" push "$src" "$name"
out=$("$dev" root "cd $base && su 2000 env IOSWINE_VULKAN_HAL=$base/turnip-ad07xx-080.so timeout -k 2 20 ./$name --ahb-headless" 2>&1)
echo "$out"
grep -Fq 'AHB import/render/reuse PASS; display unmeasured' <<<"$out"
grep -Fq '[exit 0]' <<<"$out"
