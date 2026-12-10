#!/system/bin/sh
# Run as uid shell in a fresh private stage containing the fixture and candidate runtime.
set -eu
test "$(id -u)" = 2000
base=/data/local/tmp/ioswine
stage=$(pwd -P)
case "$stage" in "$base"/*) ;; *) exit 2 ;; esac
tag=$1
plan=${2:-stress}
case "$plan" in stress|blocks) ;; *) exit 2 ;; esac
res=results${2:+-$plan}
umask 077
mkdir "$res"
export HOME=$stage/$res/home TMPDIR=$stage/$res/home/tmp/ CFFIXED_USER_HOME=$stage/$res/home
export IPHONE_SHARED_RESOURCES_DIRECTORY=$HOME/Library/SharedResources
mkdir -p "$TMPDIR" "$HOME/Documents" "$HOME/Library/Caches" "$HOME/Library/Preferences" "$IPHONE_SHARED_RESOURCES_DIRECTORY"
export IOSWINE_DSC=${IOSWINE_DSC:-$base/dsc/dyld_shared_cache_arm64e} IOSWINE_TLS=${IOSWINE_TLS:-$base/tls_sites.bin} IOSWINE_SYSROOT=${IOSWINE_SYSROOT:-$base/root}
export IOSWINE_LSK=${IOSWINE_LSK:-$stage/kernel.dylib} CLASSPATH=$stage/warm-http.jar
export IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0
loader=${IOSWINE_HTTP_LOADER:-$stage/loader}
test -x "$loader" && test -r "$IOSWINE_LSK" && test -r "$IOSWINE_DSC" && test -r "$IOSWINE_TLS" || exit 1
{ id; getenforce; uname -a; getprop ro.product.device; getprop ro.build.fingerprint;
  sha256sum "$loader" "$IOSWINE_LSK" warm-http.jar NetProbe.app/NetProbe; } >"$res/identity.txt"
chmod 444 warm-http.jar # ART requires read-only dynamic dex on recent Android.
app_process /system/bin WarmHttp server "$tag" "$plan" >"$res/server.log" 2>&1 & peer=$!
trap 'kill "$peer" 2>/dev/null || :; wait "$peer" 2>/dev/null || :' EXIT
trap 'exit 1' HUP INT TERM
tries=0
until port=$(sed -n 's/^WH READY [a-z0-9]* 127\.0\.0\.1 \([0-9]*\)$/\1/p' "$res/server.log") && test -n "$port"; do
    kill -0 "$peer" && test "$tries" -lt 100 || exit 1
    tries=$((tries+1)); sleep .1
done
for arm in n1 g1 g2 n2; do
    case "$arm" in
        n*) timeout -k 2 120 app_process /system/bin WarmHttp client "$tag" "$arm" "$port" "$plan" >"$res/$arm.log" 2>&1 ;;
        g*) timeout -k 2 120 "$loader" "$stage/NetProbe.app/NetProbe" "$tag" "$arm" "$port" "$plan" >"$res/$arm.log" 2>&1 ;;
    esac
done
wait "$peer"
trap - EXIT
