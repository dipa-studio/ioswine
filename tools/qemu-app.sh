#!/bin/bash
# Offline Linux build-server lane. Usage: tools/qemu-app.sh APP OUT ["tap X Y" ...]
set -euo pipefail
if (( $# < 2 )); then echo 'usage: qemu-app.sh OpenCode|RedditApp|YouTube|DuckDuckGo|SpeedTest OUT ["tap X Y"|"swipe X Y X2 Y2 MS"|"wait S" ...]' >&2; exit 2; fi
root=$(cd "$(dirname "$0")/.." && pwd)
runtime=${QEMU_APP_RUNTIME:-$HOME/vendor-local/phonefree-runtime}
test -d "$runtime/bin" || { echo "Missing host runtime: $runtime" >&2; exit 2; }
export QEMU_APP_RUNTIME=$runtime
umask 077
ulimit -c 0
mkdir -p "$runtime/slots"
# Keep the ordinary host-wide QEMU lock *inside* each isolated PID/network
# namespace. All jobs on this server also share the following admission limit.
for slot in 1 2 3 4; do
    exec 9>"$runtime/slots/$slot"
    if flock -n 9; then
        exec unshare --map-current-user --net --mount --pid --fork --kill-child --mount-proc \
            timeout -k 8 285 python3 "$root/tools/qemu_app.py" "$@"
    fi
done
echo 'All four QEMU app slots are busy' >&2
exit 75
