#!/system/bin/sh
# Rooted-device acceptance runner using normal libsystem_kernel.dylib (IOSWINE_TRUST_SOCK),
# ioswine-trust-broker-android, and isolated UID-282 Apple trustd in a private mount namespace.
set -eu
PATH=/system/bin:/system/xbin
export PATH
die() { echo "zeus-trust: $*" >&2; exit 1; }
[ "$(id -u)" = 0 ] || die 'root required'
STAGE_DIR=/data/local/tmp/ioswine/trust-081
BASE_DIR=/data/local/tmp/ioswine
if [ "${1:-}" != --private ]; then cd "$STAGE_DIR"; fi
[ "$(stat -c '%u:%g:%a' .)" = 0:0:700 ] || die 'invalid stage ownership/mode'
BB=/data/adb/ksu/bin/busybox
safe_tool() {
    [ ! -L "$1" ] && [ -f "$1" ] && [ -x "$1" ] || return 1
    case $(stat -c '%u:%g:%a' "$1") in 0:0:555|0:0:755|0:0:700|0:0:500) return 0;; *) return 1;; esac
}
safe_tool "$BB" || die 'expected protected KernelSU BusyBox'
bin=./ioswine-trust-broker-android
safe_tool "$bin" && safe_tool ./run-zeus-lsk.sh && safe_tool ./trust-broker-preflight-android || die 'unprotected preflight tools'
[ "$(getenforce)" = Enforcing ] || die 'SELinux must be Enforcing'
mount() { "$BB" mount -n "$@"; }
if [ "${1:-}" != --private ]; then
    original=$(readlink /proc/self/ns/mnt) || die 'supervisor mount namespace unreadable'
    exec "$BB" flock -n ./case.lock /system/bin/unshare -m /system/bin/sh ./run-zeus-lsk.sh --private "$original" "$@"
fi
current=$(readlink /proc/self/ns/mnt) || die 'private mount namespace unreadable'
[ -n "$2" ] && [ "$2" != "$current" ] || die 'mount namespace was not isolated'
shift 2
mount --make-rprivate /
[ "$#" = 1 ] || die 'one NetProbe case or --preflight[-live]'
mode=${1:?expected case or preflight mode}
uid=60001
preflight=0
profile=offline
case $mode in
    --preflight) rc=0; preflight=1;;
    --preflight-live) rc=0; preflight=1; profile=live;;
    trust-ca|trust-public) expected='1 domain=\(none\) code=0'; rc=0;;
    trust-wrong-name|trust-public-wrong-name) expected='0 domain=NSOSStatusErrorDomain code=-67602'; rc=25;;
    trust-default) expected='0 domain=NSOSStatusErrorDomain code=-(25318|67843)'; rc=25;;
    trust-public-incomplete) expected='0 domain=NSOSStatusErrorDomain code=-25318'; rc=25;;
    trust-public-expired) expected='0 domain=NSOSStatusErrorDomain code=-67818'; rc=25;;
    urlsession-public|urlsession-large) rc=0; profile=live;;
    *) die "unknown case $mode";;
esac

umask 077
receipt=preflight.$profile.passed
app_exec=exec-app-offline
if [ "$profile" = live ]; then
    app_exec=exec-app
    uid=2000
fi
if [ "$preflight" = 1 ]; then rm -f "$receipt"; fi
"$bin" check-guest-uids
[ ! -L ../trustd-state ] && [ "$(stat -c '%u:%g:%a' ../trustd-state)" = 282:282:700 ] || die 'invalid trustd-state'
bundle=System/Library/Security/Certificates.bundle
if [ "$preflight" = 0 ]; then
    [ ! -L "$receipt" ] && [ "$(stat -c %u:%g:%a "$receipt")" = 0:0:600 ] && \
        "$BB" sha256sum -c "$receipt" || die "missing or stale $profile preflight"
    [ ! -L manifest.sha256 ] && [ "$(stat -c '%u:%g:%a' manifest.sha256)" = 0:0:444 ] || die 'missing protected host digest manifest'
    for d in tests/apps/NetProbe.app usr/libexec "$bundle" "$bundle/Anchors" certs; do
        [ "$(readlink -f "$d")" = "$PWD/$d" ] && [ -d "$d" ] || die "unprotected stage path $d"
    done
    [ -d "$BASE_DIR/root/System/Library" ] && [ -f "$BASE_DIR/dsc/dyld_shared_cache_arm64e" ] || die 'missing installed sysroot or DSC'
    for f in ioswine-loader libsystem_kernel.dylib daemon.dylib dsc/tls_sites.bin usr/libexec/trustd tests/apps/NetProbe.app/NetProbe; do
        [ ! -L "$f" ] && [ -f "$f" ] && [ "$(stat -c %u:%g "$f")" = 0:0 ] && \
            "$BB" awk -v f="$f" 'NF==2 && $2==f && length($1)==64 {n++} END {exit n!=1}' manifest.sha256 || die "unverified $f"
    done
    "$BB" sha256sum -c manifest.sha256 || die 'host digest mismatch'
    case $(stat -c '%a' ioswine-loader) in 555|755|500|700) ;; *) die 'invalid loader mode';; esac
fi
mkdir -p runs
run=$(mktemp -d runs/case.XXXXXXXX)
state=$(mktemp -d ../trustd-state/case.XXXXXXXX)
echo "case=$mode profile=$profile uid=$uid directory=$PWD/$run state=$state"

robind() {
    mount -o bind "$1" "$2"
    mount -o remount,bind,ro,nosuid "$1" "$2"
}
file_mount() { : > "$2"; robind "$1" "$2"; }
layout() {
    mkdir -p "$1/run" "$1/tmp" "$1/protected/trustd" "$1/preferences" "$1/db/home/Documents" \
        "$1/db/home/Library/Preferences" "$1/db/home/Library/Caches" \
        "$1/db/home/Library/SharedResources" "$1/db/home/Library/Application Support"
    chown -R "$2:$2" "$1"
}

layout "$state" 282
mkdir "$run/app-state"
layout "$run/app-state" "$uid"
for role in app daemon; do
    root=$run/$role
    mkdir -p "$root/private/var" "$root/sysroot" "$root/dsc" "$root/proc/self/fd" "$root/dev"
    for name in maps smaps; do : > "$root/proc/self/$name"; done
    for dev in null zero random urandom; do file_mount "/dev/$dev" "$root/dev/$dev"; done
    ln -s private/var "$root/var"
    ln -s var/tmp "$root/tmp"
    if [ "$role" = daemon ]; then source_var=$state; else source_var=$run/app-state; fi
    mount -o bind "$source_var" "$root/private/var"
    mount -o remount,bind,rw,nosuid,nodev,noexec "$source_var" "$root/private/var"
    if [ "$preflight" = 1 ]; then
        file_mount trust-broker-preflight-android "$root/probe"
        echo readonly > "$run/input-$role"
        chmod 0444 "$run/input-$role"
        file_mount "$run/input-$role" "$root/probe-input"
        if [ "$role" = app ] && [ "$profile" = live ]; then
            mkdir -p "$root/dev/socket"
            file_mount /dev/socket/dnsproxyd "$root/dev/socket/dnsproxyd"
            chmod 0555 "$root/dev/socket"
        fi
        chmod 0555 "$root/private" "$root/dev" "$root/proc/self" "$root/proc" "$root"
        continue
    fi
    robind "$BASE_DIR/root" "$root/sysroot"
    robind "$BASE_DIR/dsc" "$root/dsc"
    file_mount ioswine-loader "$root/loader"
    file_mount dsc/tls_sites.bin "$root/tls"
    if [ "$role" = daemon ]; then
        mkdir -p "$root/$bundle" "$root/usr/libexec"
        robind "$bundle" "$root/$bundle"
        if [ -d "$root/sysroot/$bundle" ]; then robind "$bundle" "$root/sysroot/$bundle"; fi
        file_mount usr/libexec/trustd "$root/usr/libexec/trustd"
        file_mount daemon.dylib "$root/kernel"
        chmod 0555 "$root/System/Library/Security" "$root/System/Library" "$root/System" "$root/usr/libexec" "$root/usr"
    else
        mkdir "$root/NetProbe.app" "$root/certs"
        robind tests/apps/NetProbe.app "$root/NetProbe.app"
        robind certs "$root/certs"
        file_mount libsystem_kernel.dylib "$root/kernel"
        if [ "$profile" = live ]; then
            mkdir -p "$root/system/bin" "$root/system/etc" "$root/dev/socket"
            file_mount /system/bin/linker64 "$root/system/bin/linker64"
            file_mount /system/etc/hosts "$root/system/etc/hosts"
            file_mount /dev/socket/dnsproxyd "$root/dev/socket/dnsproxyd"
            chmod 0555 "$root/system/bin" "$root/system/etc" "$root/system" "$root/dev/socket"
        fi
    fi
    chmod 0555 "$root/private" "$root/dev" "$root/proc/self" "$root/proc" "$root"
done

ap= bp=
finish() {
    if [ -n "$ap" ]; then kill -KILL "$ap" 2>/dev/null || :; wait "$ap" 2>/dev/null || :; fi
    if [ -n "$bp" ]; then kill -TERM "$bp" 2>/dev/null || :; wait "$bp" || :; fi
}
trap finish EXIT
trap 'exit 1' HUP INT TERM
guest_env() {
    exec /system/bin/env -i HOME=/var/db/home CFFIXED_USER_HOME=/var/db/home TMPDIR=/var/tmp/ \
        IOSWINE_DSC=/dsc/dyld_shared_cache_arm64e IOSWINE_LSK=/kernel IOSWINE_TLS=/tls \
        IOSWINE_SYSROOT=/sysroot "$@"
}
(
    while [ ! -f "$run/start" ]; do sleep .05; done
    if [ "$preflight" = 1 ]; then
        guest_env "$bin" "$app_exec" "$uid" "$run/app" /probe "$profile" "$(cat "$run/start")"
    fi
    set --
    if [ "$profile" = offline ]; then set -- IOSWINE_NO_DNSSD=1; fi
    guest_env "$@" IOSWINE_NET_FIXTURE_PROBE="$mode" IOSWINE_NET_FIXTURE_CERTS=/certs \
        IOSWINE_TRUST_SOCK=/client.sock "$bin" "$app_exec" "$uid" "$run/app" /loader /NetProbe.app/NetProbe
) </dev/null >"$run/app.log" 2>&1 &
ap=$!
(
    set -- /loader /usr/libexec/trustd
    if [ "$preflight" = 1 ]; then set -- /probe daemon "$ap"; fi
    guest_env IOSWINE_IOKIT=1 IOSWINE_TRUST_LAUNCH=declare IOSWINE_TRUST_BRIDGE_SOCK=/var/run/bridge.sock \
        "$bin" --app-uid "$uid" --app-pid "$ap" --app-sock "$run/app/client.sock" \
        --ready-file "$run/ready" --daemon-sock "$run/daemon/var/run/bridge.sock" \
        --daemon-root "$run/daemon" --spawn-daemon "$@"
) </dev/null >"$run/trustd.log" 2>&1 &
bp=$!
i=0
until [ -f "$run/ready" ] && [ -S "$run/daemon/var/run/bridge.sock" ]; do
    kill -0 "$bp" && [ "$i" -lt 600 ] || die "daemon not ready; see $run/trustd.log"
    sleep .1; i=$((i+1))
done
dp=$(sed -n "s/^trust-broker: app pid=$ap uid=$uid daemon pid=\([0-9][0-9]*\) uid=282$/\1/p" "$run/trustd.log")
case $dp in ''|*[!0-9]*) die 'cannot identify supervised trustd';; esac
grep -E '^(Uid|Gid|Groups|CapEff|NoNewPrivs):' "/proc/$dp/status"
"$BB" awk -v bp="$bp" '$1=="Uid:"||$1=="Gid:" { if ($2==282 && $3==282 && $4==282 && $5==282) ok++ }
           $1=="CapEff:" && $2 ~ /^0+$/ {ok++} $1=="Groups:" && NF==1 {ok++}
           $1=="NoNewPrivs:" && $2==1 {ok++} $1=="PPid:" && $2==bp {ok++}
           $1=="Seccomp:" && $2==2 {ok++} END {exit ok!=7}' "/proc/$dp/status" || die 'daemon not isolated'
daemon_net=$(readlink "/proc/$dp/ns/net") || die 'daemon netns unreadable'
parent_net=$(readlink /proc/self/ns/net) || die 'supervisor netns unreadable'
[ -n "$daemon_net" ] && [ "$daemon_net" != "$parent_net" ] || die 'shared daemon network'
echo "$dp" > "$run/go.tmp"
mv "$run/go.tmp" "$run/start"
i=0
while kill -0 "$ap" 2>/dev/null; do
    [ "$i" -lt 600 ] || die "app deadline; see $run/app.log"
    sleep .1; i=$((i+1))
done
actual=0; wait "$ap" || actual=$?; ap=
cat "$run/app.log"
echo "app rc=$actual expected=$rc"
[ "$actual" = "$rc" ] && kill -0 "$dp" && kill -0 "$bp" || die 'guest exit'
if [ "$preflight" = 1 ]; then
    grep -Fxq 'PASS private guest views, credentials, syscall controls and authenticated host PIDs' "$run/app.log"
    "$BB" sha256sum "$bin" ./trust-broker-preflight-android ./run-zeus-lsk.sh > "$run/$receipt"
    mv -f "$run/$receipt" "$receipt"
    echo "PASS zeus $profile trust preflight (normal-LSK stage, no Apple payload)"
    exit 0
fi
grep -Fq '[trust-bridge] Apple reply:' "$run/trustd.log"
grep -Fq '[trust-bridge] daemon reply delivered' "$run/app.log"
if [ "$profile" = live ]; then
    grep -Fq 'dns-start=1 connect-start=1 response-start=1 tls-start=1 tls-end=1' "$run/app.log"
    if [ "$mode" = urlsession-large ]; then
        grep -Fq 'http status=200 path=/crates/linux-raw-sys/linux-raw-sys-0.12.1.crate ' "$run/app.log"
        grep -Eq '^NetProbe: large HTTPS OK bytes=3006116 sha256=32a66949e030da00e8c7d4434b251670a91556f4144941d37452769c25d58a53 elapsed_s=[0-9]+\.[0-9]+ MiB/s=[0-9]+\.[0-9]+ scope=resume-to-completion$' "$run/app.log"
    else
        grep -Fq 'http status=200 path=/todos/1' "$run/app.log"
        grep -Fq 'public HTTPS body OK (83 exact bytes)' "$run/app.log"
    fi
else
    grep -Fxq 'NetProbe: SecTrustSetNetworkFetchAllowed(false) status=0' "$run/app.log"
    grep -Eq "^NetProbe: SecTrustEvaluateWithError accepted=$expected$" "$run/app.log"
    if [ "$mode" = trust-public ]; then grep -Fq 'evaluated terminal ISRG Root X1=1' "$run/app.log"; fi
fi
echo "PASS $mode (normal libsystem_kernel.dylib IOSWINE_TRUST_SOCK, app uid=$uid, daemon uid=282 pid=$dp)"
