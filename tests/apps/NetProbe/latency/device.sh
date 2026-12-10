#!/system/bin/sh
# Called via tools/dev.sh in a new, shell-owned stage; both clients inherit one UID and namespace.
set -eu
test "$(id -u)" = 2000
base=/data/local/tmp/ioswine
stage=$(pwd -P)
ip=$1 port=$2 tag=$3
umask 077
mkdir results
export HOME=$stage/results/home TMPDIR=$stage/results/home/tmp/ CFFIXED_USER_HOME=$stage/results/home
mkdir -p "$TMPDIR" "$HOME/Documents" "$HOME/Library/Caches"
export IOSWINE_DSC=$base/dsc/dyld_shared_cache_arm64e IOSWINE_TLS=$base/tls_sites.bin IOSWINE_SYSROOT=$base/root
export IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0
loader=$base/ioswine-loader
test ! -f "$stage/loader" || loader=$stage/loader
export IOSWINE_LSK=$base/libsystem_kernel.dylib
if test -f "$stage/kernel.dylib"; then IOSWINE_LSK=$stage/kernel.dylib
elif test ! -f "$IOSWINE_LSK"; then IOSWINE_LSK=$base/root/usr/lib/system/libsystem_kernel.dylib; fi
test -r "$IOSWINE_DSC" && test -r "$IOSWINE_TLS" && test -r "$IOSWINE_LSK" && test -x "$loader" || exit 1
{ id; getenforce; uname -a; sha256sum "$loader" "$IOSWINE_LSK" "$IOSWINE_TLS" native guest; } >results/identity.txt
peer=
cleanup() { if test -n "$peer"; then kill "$peer" 2>/dev/null || :; wait "$peer" 2>/dev/null || :; fi; }
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
if test "$ip" = 127.0.0.1; then
    ./native serve "$ip" "$ip" "$tag" >results/peer.log 2>&1 & peer=$!
    n=0
    until port=$(sed -n 's/^IWRT port //p' results/peer.log) && test -n "$port"; do
        kill -0 "$peer" && test "$n" -lt 50 || exit 1
        n=$((n+1)); sleep .1
    done
fi
run_client() {
    log=$1; shift
    rc=0
    timeout -k 2 120 "$@" "$ip" "$port" "$tag" >"results/$log.log" 2>&1 || rc=$?
    echo "IWRT process $rc" >>"results/$log.log"
    return "$rc"
}
run_client preflight ./native preflight
run_client 1-native ./native client
run_client 2-guest "$loader" "$stage/guest" client
run_client 3-guest "$loader" "$stage/guest" client
run_client 4-native ./native client
if test -n "$peer"; then wait "$peer"; peer=; fi
