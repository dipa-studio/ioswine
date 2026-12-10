#!/bin/bash
# Run the existing native Mach/XPC stand-ins across the C broker (no QEMU).
set -euo pipefail
cd "$(dirname "$0")/../.."
broker=$PWD/build/ioswine-trust-broker
fixtures=$(realpath "${1:-build/trust-bridge/host/plain}")
mkdir -p build/trust-broker-tests
cd "$(mktemp -d "$PWD/build/trust-broker-tests/native.XXXXXXXX")"
mkdir app daemon
mkfifo gate
ap= dp= bp=
cleanup() {
    if [[ -n $bp ]]; then kill -TERM "$bp" 2>/dev/null || :; wait "$bp" || :; fi
    for p in "$ap" "$dp"; do
        if [[ -n $p ]]; then kill -KILL "$p" 2>/dev/null || :; wait "$p" 2>/dev/null || :; fi
    done
}
trap cleanup EXIT
trap 'exit 1' INT TERM
guest() {
    local role=$1 uid=$2 exe=$fixtures/$1
    shift 2
    local -a libs=()
    while read -r lib; do libs+=(--ro-bind "$lib" "$lib"); done < <(ldd "$exe" | awk '{for (i=1;i<=NF;i++) if ($i ~ /^\//) print $i}')
    exec bwrap --info-fd 3 --unshare-all --unshare-user --as-pid-1 --uid "$uid" --gid "$uid" \
        --cap-drop ALL --disable-userns --die-with-parent --new-session --clearenv --proc /proc --remount-ro /proc \
        --dev /dev --ro-bind "$exe" /guest "${libs[@]}" --setenv IOSWINE_TRUST_BRIDGE_SOCK /run/bridge.sock \
        "$@" --remount-ro / /guest 3>"$role.info"
}
guest daemon 282 --setenv IOSWINE_TRUST_LAUNCH declare --bind "$PWD/daemon" /run >daemon.log 2>&1 & dp=$!
exec 8<>gate
guest client 501 --setenv IOSWINE_NO_DNSSD 1 --block-fd 8 --ro-bind "$PWD/app" /run >app.log 2>&1 & ap=$!
for ((i=0; i<500; ++i)); do
    [[ -S daemon/bridge.sock && -s client.info ]] && break
    kill -0 "$ap" "$dp"; sleep .01
done
pid() { sed -n 's/.*"child-pid": \([0-9]*\),.*/\1/p' "$1"; }
client=$(pid client.info); daemon=$(pid daemon.info)
"$broker" --app-uid "$(id -u)" --app-pid "$client" --app-sock app/bridge.sock \
    --daemon-uid "$(id -u)" --daemon-pid "$daemon" --daemon-sock daemon/bridge.sock --ready-file ready & bp=$!
for ((i=0; i<500; ++i)); do [[ -f ready ]] && break; kill -0 "$bp"; sleep .01; done
[[ -f ready ]]; echo x >&8
wait "$ap"; ap=
grep -F 'client: four matching replies, send-once rights consumed' app.log
grep -Fq "audit uid=282 pid=$daemon" app.log
grep -Fq "audit uid=501 pid=$client" daemon.log
echo "PASS native transport.c: audit PIDs match on both Mach receivers; logs: $PWD"
