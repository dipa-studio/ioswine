#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/../.."
mkdir -p build
out=${IOSWINE_BACKDROP_OUT:-$(mktemp -d "$PWD/build/backdrop-host-XXXXXXXX")}
mkdir -p "$out"
echo "Evidence: $out"
bash gpu/backdrop/build.sh --host 2>&1 | tee "$out/build.log"
build/backdrop-host evidence "$out" 2>&1 | tee "$out/render.log"
python3 gpu/backdrop/check-evidence.py "$out" | tee "$out/check.log"
for width in 1080 1440; do
    height=$((width*20/9))
    build/backdrop-host bench "$width" "$height" "${IOSWINE_BACKDROP_FRAMES:-600}" 2>&1 | tee "$out/bench-$width.log"
done
