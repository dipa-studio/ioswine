#!/system/bin/sh
# Optional CPU visual stage. Run by the existing test harness, never by the
# timing recorder. Exec preserves the exact parent PID private-host authenticates.
set -eu
umask 077
run=${1:?run}; host=${2:?absolute private-host}; shift 2
case "$run" in ''|*[!0-9a-f]*) exit 2;; esac
[ "${#run}" -eq 16 ] || exit 2
stage=/data/local/tmp/ioswine/scroll-$run
[ -f "$stage/workload.env" ] && [ ! -L "$stage" ] && [ "$(stat -c '%a:%u' "$stage")" = "700:$(id -u)" ] || exit 2
case "$(cat "$stage/owner")" in "$run private 60"|"$run private 600") ;; *) exit 2;; esac
# A private stage can use either the native loader or QEMU + loader. The
# only supported executable is the staged, unmodified Yattee bundle.
case $# in 2) loader=$1 app=$2;; 3) loader=$2 app=$3;; *) exit 2;; esac
case "$app" in /*/Yattee.app/Yattee) ;; *) exit 2;; esac
[ -x "$host" ] && [ -x "$loader" ] && [ -f "$app" ] && [ -f "${IOSWINE_LSK:?stage-only scroll.dylib}" ] || exit 2
mkdir "$stage/launched-once"
. "$stage/workload.env"
"$host" --dir "$stage" --socket "$IOSWINE_SURFACE_SOCKET" > "$stage/present.log" 2>&1 & presenter=$!
n=0
until [ -p "$stage/hostpresent.ctl" ]; do
    kill -0 "$presenter" && [ "$n" -lt 100 ] || exit 1
    n=$((n+1)); sleep 0.05
done
exec "$@" -_UIRemoteKeyboardsEnabled NO -instancesManifest http://127.0.0.1:9/no-instances > "$stage/guest.log" 2>&1
