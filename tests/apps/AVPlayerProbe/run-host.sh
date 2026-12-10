#!/usr/bin/env bash
# Host acceptance for the IWVD v1 vdec bridge: plain + ASan/UBSan, mock helper.
# No device is touched. Usage: tests/apps/AVPlayerProbe/run-host.sh [OUTDIR]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
CC="${HOST_CLANG:-/usr/bin/clang}"
B="${1:-$ROOT/build/tests/vdec}"
mkdir -p "$B" /tmp/opencode
S="$ROOT/libsystem_kernel/src"
for v in plain asan; do
  F="-std=c11 -O1 -g -Wall -Wextra -Werror -DVDEC_HOST_MOCK -iquote $S"
  [ "$v" = asan ] && F="$F -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
  $CC $F -o "$B/vdec_helper_mock_$v" "$ROOT/android/vdec/vdec_helper.c" "$S/vdec_bridge.c"
  $CC $F -DVDEC_HELPER_NO_MAIN -o "$B/vdec_bridge_test_$v" \
    "$ROOT/tests/host/vdec_bridge_test.c" "$ROOT/android/vdec/vdec_helper.c" "$S/vdec_bridge.c"
  VDEC_HELPER_BIN="$B/vdec_helper_mock_$v" "$B/vdec_bridge_test_$v"
done
