#!/usr/bin/env bash
# Exercise an app-owned virtual display on zeus; never mirror display 0.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
tools/dev.sh verify-device
mode=${1:-scanout}
case "$mode" in parent|scanout) ;; *) exit 2 ;; esac
out=$(mktemp -d "$PWD/build/081-vdisplay-XXXXXXXX")
echo "Evidence: $out"
name=${out##*/}
bash android/surface/tests/device/build-private-display.sh "$out" "$name"
dir=/data/local/tmp/ioswine/$name
tools/dev.sh root "su 2000 mkdir -m 700 $dir" | tr -d '\r' | grep -Fx '[exit 0]'
tools/dev.sh push "$out/display.jar" "$name/display.jar"
if [[ $mode == scanout ]]; then
    tools/dev.sh push "$out/libscanout-test.so" "$name/libscanout-test.so"
fi
tools/dev.sh root "cd $dir && su 2000 env CLASSPATH=$dir/display.jar timeout -k 2 20 app_process /system/bin org.ioswine.tests.surface.PrivateDisplay $dir $mode" \
    | tr -d '\r' | tee "$out/device.log"
grep -Fxq '[exit 0]' "$out/device.log"
grep -Fq 'PASS: private virtual display composed ' "$out/device.log"
tools/dev.sh pull "$dir/private-display.png" "$out/private-display.png"
