#!/usr/bin/env bash
# Stage and check the IWM1/IWM2 client and helper on zeus. The helper runs as a
# child of the test client; its inherited environment selects the private HAL.
set -euo pipefail
cd "$(dirname "$0")/../.."
dev=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")/tools/dev.sh
"$dev" verify-device
artifacts=${IOSWINE_METAL_BUILD_DIR:-$PWD/build}
base=/data/local/tmp/ioswine
"$dev" push "$artifacts/metal-helper-android" metal-helper-turnip-080
"$dev" push "$artifacts/metal-selftest-android" metal-selftest-turnip-080
result=$("$dev" root "cd $base && IOSWINE_METAL_CACHE_DIR=$base/metal-cache IOSWINE_VULKAN_HAL=$base/turnip-ad07xx-080.so ./metal-selftest-turnip-080 ./metal-helper-turnip-080" 2>&1)
echo "$result"
for required in 'direct Android Vulkan HAL vk0' 'Turnip Adreno (TM) 730' 'Mesa 26.3.1' 'Vulkan 1.4.363' \
    'frame=1 status=4 4096/4096' 'frame=2 status=4 4096/4096' 'textured alpha quad: 4096/4096' \
    'AIR metallib: 4096/4096' 'AIR textured alpha quad: 4096/4096' '[exit 0]'; do
    grep -Fq "$required" <<<"$result"
done
