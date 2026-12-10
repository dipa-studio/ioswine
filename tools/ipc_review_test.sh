#!/usr/bin/env bash
# Build and run tests/host/ipc_review_test.c against the real ipc.c + kevent.c
# (same flags and shim layout as tools/host_tests.sh). RAM-safe: one compile
# at a time under the shared C build lock.
#   tools/ipc_review_test.sh [plain|asan] [--perf]
set -euo pipefail
cd "$(dirname "$0")/.."
variant=${1:-plain}
shift || true
B=build/review-ipc-$variant${IPC_REVIEW_BASE:+-base}
rm -rf "$B"
mkdir -p "$B/src"
cp libsystem_kernel/src/*.[ch] "$B/src/"
if [ -d "${IPC_REVIEW_BASE:-}" ]; then  # baseline copies of ipc.c ipc.h kevent.c
  cp "$IPC_REVIEW_BASE"/ipc.c "$IPC_REVIEW_BASE"/ipc.h "$IPC_REVIEW_BASE"/kevent.c "$B/src/"
elif [ -n "${IPC_REVIEW_BASE:-}" ]; then  # baseline: ipc/kevent as of the given commit
  for f in ipc.c ipc.h kevent.c; do git show "$IPC_REVIEW_BASE:libsystem_kernel/src/$f" >"$B/src/$f"; done
fi
cp tests/host/host-shim/linux.h "$B/src/linux.h"
cp android/surface/src/common/protocol.[ch] android/surface/src/common/visibility_socket.h \
   android/surface/src/common/touch_input.[ch] "$B/src/"
F="-std=gnu11 -O1 -g -w -iquote $B/src -iquote tests/host -DKEVENT_HOST_TEST=1"
[ "$variant" = asan ] && F="$F -fsanitize=address,undefined -fno-sanitize-recover=all"
main=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")
LOCK=${IOSWINE_BUILD_LOCK:-$main/build/ipc-review.lock}
mkdir -p "$(dirname "$LOCK")"
lock=(flock -x "$LOCK")
[ -n "${IPC_REVIEW_NOLOCK:-}" ] && lock=()  # remote build server: no shared lock
"${lock[@]}" ${CC:-cc} $F -o "$B/ipc_review_test" tests/host/ipc_review_test.c \
  "$B/src/kevent.c" "$B/src/ipc.c" -lpthread
timeout 120 "$B/ipc_review_test" "$@"
