#!/usr/bin/env bash
# Real UNIX packet/fd transport and production presenter, with host NDK stubs.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
out=${SCANOUT_TEST_OUT:-$PWD/build/scanout-host}
mkdir -p "$out"
surface=android/surface
sources=("$surface/tests/host/test_scanout.c" "$surface/tests/host/stubs/test_server_stubs.c"
         "$surface/src/server/sysinfo.c" "$surface/src/server/media_export_bridge.c"
         libsystem_kernel/src/export_share_bridge.c libsystem_kernel/src/photos_bridge.c
         "$surface/src/common/protocol.c" "$surface/src/common/touch_input.c")
flags=(-std=c11 -Wall -Wextra -Werror -g -O1 -DIOSWINE_AHB_SCANOUT=1
       -DMEB_NO_JNI=1 -DESB_CODEC_ONLY=1 -DPHOTOS_WIRE_ONLY=1 -iquote libsystem_kernel/src
       "-DIWSC_SOCKET=\"ioswine-scanout-test-$$\"" -I"$surface/tests/host/stubs"
       -I"$surface/src/server" -I"$surface/src/common")
if [[ ${SURFACE_SCANOUT_TWO_CREDITS:-0} == 1 ]]; then
    flags+=(-DIOSWINE_SCANOUT_TWO_CREDITS=1 -rdynamic)
    sources[0]="$surface/tests/host/test_scanout_credits.c"
fi
if [[ ${SURFACE_SCANOUT_TIMING:-0} == 1 ]]; then
    flags+=(-DIOSWINE_SCANOUT_TIMING=1 -I"${IOSWINE_TIMING_INCLUDE:-tests/apps/MetalDrawableProbe/timing}" -rdynamic)
    sources[0]="$surface/tests/host/test_scanout_timing.c"
fi
if [[ ${SURFACE_SCANOUT_PHASES:-0} == 1 ]]; then
    flags+=(-DIOSWINE_SCANOUT_PHASES=1 -DIOSWINE_PRIVATE_VOTE60=1 -rdynamic)
    sources[0]="$surface/tests/host/test_scanout_phases.c"
fi
for mode in plain sanitized; do
    extra=()
    if [[ $mode == sanitized ]]; then
        extra=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    fi
    "${CC:-cc}" "${flags[@]}" "${extra[@]}" "${sources[@]}" -pthread -lm -o "$out/$mode"
    "$out/$mode"
done
