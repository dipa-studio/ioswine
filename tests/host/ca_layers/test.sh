#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
out=build/tests/host/ca-layers
cc=${HOST_CLANG:-clang}
opts=(-std=gnu11 -O1 -g -Wall -Wextra -Werror -iquote libsystem_kernel/src -iquote android/surface/src/common)
if [[ ${1:-} == --plain ]]; then
    out+=-plain
else
    opts+=(-fsanitize=address,undefined -fno-sanitize-recover=all)
fi
mkdir -p "$out"
src=libsystem_kernel/src
testdir=tests/host/ca_layers
legacy="$testdir/legacy_batch_fixture.c"
"$cc" "${opts[@]}" "$testdir/scene_test.c" "$src/ca_layer_scene.c" -o "$out/scene"
"$out/scene"
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/backing_test.c" "$legacy" "$src/ca_layer_scene.c" -o "$out/backing"
"$out/backing"
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/drawing_mask_test.c" "$legacy" "$src/ca_layer_scene.c" -o "$out/drawing-mask"
"$out/drawing-mask"
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/image_layer_test.c" "$legacy" "$src/ca_layer_scene.c" -o "$out/image-layer"
"$out/image-layer"
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/nine_slice_test.c" "$legacy" "$src/ca_layer_scene.c" -o "$out/nine-slice"
"$out/nine-slice"
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/navbar_blur_test.c" "$legacy" "$src/ca_layer_scene.c" -o "$out/navbar-blur"
"$out/navbar-blur"
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/vibrant_mask_test.c" "$legacy" "$src/ca_layer_scene.c" -o "$out/vibrant-mask"
"$out/vibrant-mask"
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/corner_radii_test.c" "$legacy" "$src/ca_layer_scene.c" -lm -o "$out/corner-radii"
"$out/corner-radii"
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/keyboard_layer_test.c" "$legacy" "$src/ca_layer_scene.c" -lm -o "$out/keyboard-layer"
"$out/keyboard-layer"
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/gpu_blockers_test.c" "$src/ca_layer_scene.c" -lm -o "$out/gpu-blockers"
"$out/gpu-blockers"
"$out/gpu-blockers" --batch
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/fast_path_test.c" "$legacy" "$src/ca_layer_scene.c" -lm -o "$out/fast-path"
"$out/fast-path"
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/wave15_fastpath_test.c" "$src/ca_layer_scene.c" -lpthread -lm -o "$out/wave15-fastpath"
"$out/wave15-fastpath"
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/w25_sheet_tg_astra_test.c" "$src/ca_layer_scene.c" -lm -o "$out/w25-sheet-tg-astra"
"$out/w25-sheet-tg-astra"
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/webkit_surface_test.c" "$src/ca_layer_scene.c" -lm -o "$out/webkit-surface"
"$out/webkit-surface"
"$cc" "${opts[@]}" -fno-sanitize=function -ffunction-sections -fdata-sections -Wl,--gc-sections \
    "$testdir/video_surface_test.c" "$legacy" "$src/ca_layer_scene.c" -o "$out/video-surface"
"$out/video-surface"
"$cc" "${opts[@]}" -DCA_LAYER_TRANSPORT_TEST "$testdir/transport_test.c" "$src/ca_layer_transport.c" -o "$out/wire"
run=$(mktemp -d "$out/wire-XXXXXXXX")
trap 'rmdir "$run" 2>/dev/null || :' EXIT
# Use an absolute short name (the actual Linux AF_UNIX address limit is 108).
(cd "$run" && "$OLDPWD/$out/wire" "/proc/self/cwd/iwm.sock")
"$cc" "${opts[@]}" -Wno-unused-parameter -Wno-unused-function -Wno-unused-but-set-variable -Wno-unknown-warning-option -Wno-unused-but-set-global -fno-sanitize=function \
    -DSNAPSHOT_HOST_TEST -DCA_LAYER_ENTRY_TEST "$testdir/entry_test.c" "$src/snapshot.c" -o "$out/entry"
"$out/entry"
cp "$src/present.c" tests/host/host-shim-present/linux.h "$out/"
"$cc" "${opts[@]}" -Wno-unused-function -DCA_LAYER_CAPTURE_TEST -DCA_LAYER_TRANSPORT_TEST -DPRESENT_TEST \
    "$testdir/control_test.c" "$out/present.c" android/surface/src/common/protocol.c \
    "$src/ca_layer_capture.c" "$src/ca_layer_scene.c" "$src/ca_layer_transport.c" -lpthread -o "$out/control"
"$out/control"
"$cc" "${opts[@]}" -Wno-unused-parameter -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable \
    -Wno-missing-field-initializers -Wno-sign-compare -fno-sanitize=function \
    "$testdir/ca_diff_harness.c" "$src/ca_layer_scene.c" -lm -o "$out/ca-diff-harness"
"$out/ca-diff-harness" >"$out/ca-diff-harness.log" 2>&1 || { grep -v '^\[ca-layers\]' "$out/ca-diff-harness.log" | tail -n 40; exit 1; }
grep -E '^\[(FIXED|PROOF|REGRESS|NATIVE)|^=>' "$out/ca-diff-harness.log"
