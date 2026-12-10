#!/bin/sh
# Lead-only: isolate CFBundle discovery from XPC, the UI process and its teardown.
set -eu
base=/data/local/tmp/ioswine
sha=1d0fb98025c9768141971fa71cd15ad0a14b62b0d1f7bdf15d24b5a578060aff
if [ "${1:-}" = --pair ]; then
    umask 077; stage=$(pwd -P)
    case "$stage" in "$base"/wk-bundle-[a-zA-Z0-9]*) ;; *) exit 2 ;; esac
    [ "$(stat -c '%a:%u' .)" = '700:2000' ] && [ "$(id -u)" = 2000 ] && [ "$2" != "$(readlink /proc/self/ns/net)" ] || exit 2
    sha256sum -c SHA256SUMS
    echo "$sha  WebKit-Info.plist" | sha256sum -c -
    export IOSWINE_DSC=$base/dsc/dyld_shared_cache_arm64e IOSWINE_LSK=$stage/kernel IOSWINE_TLS=$base/tls_sites.bin
    [ "$(od -An -tx1 -j88 -N16 "$IOSWINE_DSC" | tr -d ' \n')" = f216d3f470643359884041c1d1a2a72e ]
    unset IOSWINE_WEBKIT_CHILD_FD IOSWINE_WEBKIT_HELPER
    export IOSWINE_SYSROOT=$stage/root IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_FAKEBOARD=0
    export JSC_useJIT=0 JavaScriptCoreUseJIT=0 GIGACAGE_ENABLED=0
    # Keep Frameworks and WebKit.framework real directories in the private
    # stage. Never follow a base-sysroot symlink to install the test plist.
    bundle=$stage/root/System/Library/Frameworks/WebKit.framework
    mkdir root; mkdir -p "$bundle"
    for dir in '' /System /System/Library /System/Library/Frameworks; do
        for path in "$base/root$dir"/*; do
            [ -e "$path" ] || [ -L "$path" ] || continue
            dst=$stage/root$dir/${path##*/}; [ -d "$dst" ] || ln -s "$path" "$dst"
        done
    done
    rc=0
    for mode in absent authentic; do
        [ "$mode" = absent ] || cp WebKit-Info.plist "$bundle/Info.plist"
        for role in WebContent Networking; do
            export HOME=$stage/home-$mode-$role CFFIXED_USER_HOME=$stage/home-$mode-$role TMPDIR=$stage/home-$mode-$role/tmp/
            mkdir -p "$TMPDIR" "$HOME/Documents" "$HOME/Library/Preferences" "$HOME/Library/Caches"
            log=$mode-$role.log; status=0
            timeout -k 2 15 ./loader "$stage/WebKitHelper" --check-bundle "$role" >"$log" 2>&1 || status=$?
            echo "$mode $role exit=$status"
            grep -aE '^\[webkit\]|^\[lsk CRASH\]' "$log" || :
            if [ "$mode" = authentic ]; then
                if [ "$status" != 0 ] || ! grep -aq "^\[webkit\] $role bundle=com.apple.WebKit plist_readable=1 .*registered=1 .*cf_function=1$" "$log"; then rc=1; fi
            else
                # Either outcome is informative, but a crash/timeout is not a
                # valid missing-resource control. Always try the authentic arm.
                case "$status" in 0) expected=1;; 1) expected=0;; *) rc=1; continue;; esac
                if ! grep -aq "^\[webkit\] $role bundle=com.apple.WebKit plist_readable=0 .*cf_function=$expected$" "$log"; then rc=1; fi
            fi
        done
    done
    exit "$rc"
fi

src=$(cd "$(dirname "$0")" && pwd -P); tree=$(cd "$src/../../.." && pwd -P)
repo=$(dirname "$(git -C "$tree" rev-parse --path-format=absolute --git-common-dir)")
plist=$(realpath "${1:?path to the genuine 23G90 WebKit.framework/Info.plist}")
echo "$sha  $plist" | sha256sum -c -
cd "$repo"; tools/dev.sh verify-device
umask 077; out=$(mktemp -d "$tree/build/wk-bundle-XXXXXXXX"); name=${out##*/}; dir=$base/$name
echo "Private WebKit bundle receipts: $out"
cp "${IOSWINE_VISUAL_LOADER:-$repo/build/ioswine-loader}" "$out/loader"
cp "${IOSWINE_PROBE_LSK:-$repo/build/libsystem_kernel.dylib}" "$out/kernel"
cp "$tree/build/tools/WebKitHelper" "$out/WebKitHelper"; cp "$src/check-bundle-zeus.sh" "$out/check.sh"
(cd "$out" && sha256sum loader kernel WebKitHelper check.sh >SHA256SUMS)
remote() {
    reply=$(tools/dev.sh root "$1") || return 1
    echo "$reply"
    [ "$(echo "$reply" | tr -d '\r' | tail -1)" = '[exit 0]' ]
}
remote "su 2000 mkdir -m 700 $dir"
for f in loader kernel WebKitHelper check.sh SHA256SUMS; do tools/dev.sh push "$out/$f" "$name/$f"; done
tools/dev.sh push "$plist" "$name/WebKit-Info.plist"
rc=0
# The stage, including check.sh, is shell-owned. Only the trusted command
# below runs as root; enter the stage and read the script after dropping UID.
remote "sh -s -- $dir" >"$out/result.log" <<'ISOLATE' || rc=1
set -eu
parent_net=$(readlink /proc/self/ns/net)
exec timeout -k 3 80 /system/bin/unshare -n /data/adb/ksu/bin/busybox setuidgid 2000:2000 \
    /system/bin/sh -c 'cd "$1" && exec /system/bin/sh ./check.sh --pair "$2"' _ "$1" "$parent_net"
ISOLATE
for mode in absent authentic; do
    for role in WebContent Networking; do
        f=$mode-$role.log; tools/dev.sh pull "$dir/$f" "$out/$f" || rc=1
    done
done
cat "$out/result.log"; exit "$rc"
