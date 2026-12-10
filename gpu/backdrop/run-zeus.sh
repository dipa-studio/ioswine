#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# A headless acceptance run. The lead runs this with zeus selected in tools/device.env.
set -euo pipefail
cd "$(dirname "$0")/../.."
tools/dev.sh verify-device
base=/data/local/tmp/ioswine
hal=$base/turnip-ad07xx-080.so
binary=${IOSWINE_BACKDROP_BIN:-$PWD/build/backdrop-android}
if [[ ! -x $binary && -z ${IOSWINE_BACKDROP_BIN:-} ]]; then bash gpu/backdrop/build.sh --android; fi
test -x "$binary"
frames=${IOSWINE_BACKDROP_FRAMES:-600}
if [[ ! $frames =~ ^[1-9][0-9]{0,5}$ ]] || (( frames < 4 || frames > 100000 )); then
    echo 'IOSWINE_BACKDROP_FRAMES must be an integer from 4 to 100000' >&2
    exit 2
fi
mkdir -p build
out=$(mktemp -d "$PWD/build/081-backdrop-zeus-XXXXXXXX")
name=${out##*/}; dir=$base/$name
echo "Evidence: $out"
remote() {
    local receipt
    receipt=$(tools/dev.sh root "$1" 2>&1 | tr -d '\r') || return 1
    printf '%s\n' "$receipt"
    [[ ${receipt##*$'\n'} == '[exit 0]' ]]
}
remote "test -r $hal && su 2000 mkdir -m 700 $dir"
tools/dev.sh push "$binary" "$name/probe"
remote "sha256sum $dir/probe $hal" | tee "$out/hashes.log"
run() {
    local cmd=$1 log=$2
    remote "cd $dir && su 2000 env IOSWINE_VULKAN_HAL=$hal timeout -k 3 300 ./probe $cmd" | tee "$out/$log"
    grep -Fq "direct Android Vulkan HAL vk0: $hal" "$out/$log"
    grep -Fq 'device=Turnip Adreno (TM) 730' "$out/$log"
}
run "evidence evidence" evidence.log
for file in bg-0 bg-1 fg light-0 light-1 dark-0 dark-1 stack-input stack strip identity; do
    tools/dev.sh pull "$dir/evidence/$file.rgba" "$out/$file.rgba"
done
python3 gpu/backdrop/check-evidence.py "$out" | tee "$out/check.log"
for width in 1080 1440; do
    height=$((width*20/9)); log=bench-$width.log
    run "bench $width $height $frames" "$log"
    grep -Fq "headless=${width}x${height} frames=$frames " "$out/$log"
    grep -Fq 'pixel_readbacks=0 display=unmeasured' "$out/$log"
    # ClassicToolbarProbe (360 points wide): measured gaussianBlur(30 pt),
    # followed by colorSaturate(1.8). Keep separate from the small-radius control.
    sigma=$((30*width/360)); log=classic-$width.log
    run "bench $width $height $frames $sigma 1.8" "$log"
    grep -Fq "sigma_px=$sigma.00 saturation=1.800" "$out/$log"
    grep -Fq 'pixel_readbacks=0 display=unmeasured' "$out/$log"
done
echo 'PASS: physical Turnip GPU pixels and headless frame timings; Android presentation not measured.'
