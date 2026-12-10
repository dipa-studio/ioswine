#!/usr/bin/env bash
# Build android/vdec/vdec_helper for aarch64-linux-android29 (16 KB page aligned).
# Usage: android/vdec/build.sh [OUT]   (default build/android/vdec_helper)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
NDK="${ANDROID_NDK_HOME:-$(ls -d "$HOME"/Android/ndk/* 2>/dev/null | sort -V | tail -n 1)}"
CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
OUT="${1:-$ROOT/build/android/vdec_helper}"
mkdir -p "$(dirname "$OUT")"
"$CC" -std=c11 -O2 -Wall -Wextra -Werror -fPIE -pie \
  -iquote "$ROOT/libsystem_kernel/src" \
  -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384 \
  -o "$OUT" "$ROOT/android/vdec/vdec_helper.c" "$ROOT/libsystem_kernel/src/vdec_bridge.c" \
  -lmediandk -llog
READELF="$(command -v llvm-readelf || echo "$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf")"
if "$READELF" -lW "$OUT" | awk '$1=="LOAD" && $NF!="0x4000" {bad=1} END {exit bad}'; then
  echo "vdec_helper: $OUT (LOAD align 0x4000 OK)"
else
  echo "vdec_helper: LOAD segment not 16 KB aligned" >&2; exit 1
fi
