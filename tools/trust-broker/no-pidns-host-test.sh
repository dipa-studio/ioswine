#!/bin/bash
# Real chroots/UIDs/netns in a subordinate-ID user namespace. No PID namespace,
# Android assets, QEMU or phone. Keep the supervisor outside both chroots.
set -euo pipefail
cd "$(dirname "$0")/../.."
broker=$PWD/build/ioswine-trust-broker
if [[ ${1:-} != inner ]]; then
    work=$(mktemp -d "$PWD/build/trust-broker-tests/no-pidns.XXXXXXXX")
    clang -std=c11 -O2 -Wall -Wextra -Werror -static tools/trust-broker/preflight.c -o "$work/probe"
    exec unshare --map-auto --map-root-user --mount --net bash "$0" inner "$work" "$(readlink /proc/self/ns/pid)"
fi
cd "$2"
[[ $(readlink /proc/self/ns/pid) == "$3" ]]
mount --make-rprivate /
ap= bp= occupied=
cleanup() {
    if [[ -n $ap ]]; then kill "$ap" 2>/dev/null || :; wait "$ap" 2>/dev/null || :; fi
    if [[ -n $bp ]]; then kill "$bp" 2>/dev/null || :; wait "$bp" || :; fi
    if [[ -n $occupied ]]; then kill "$occupied" 2>/dev/null || :; wait "$occupied" 2>/dev/null || :; fi
}
trap cleanup EXIT
"$broker" check-guest-uids
for u in 282 60001; do
    setpriv --reuid "$u" --regid "$u" --clear-groups sleep 10 & occupied=$!
    for ((i=0;i<100;++i)); do grep -q "^Uid:[[:space:]]*$u[[:space:]]" /proc/$occupied/status && break; sleep .01; done
    if "$broker" check-guest-uids; then echo "accepted occupied UID $u"; exit 1; fi
    kill "$occupied"; wait "$occupied" || :; occupied=
done
echo 'PASS occupied app and daemon UIDs rejected'
mkdir -m 700 stage-test
(
    cd stage-test
    mkdir -p tests/apps/NetProbe.app trust-bridge dsc certs sysroot-23G90 '23G90__iPhone17,3' System usr
    "$broker" check-guest-stage
    chmod 0777 trust-bridge
    if "$broker" check-guest-stage; then echo 'accepted writable LSK tree'; exit 1; fi
    chmod 0755 trust-bridge
    touch certs/data; chown 60001:60001 certs/data
    if "$broker" check-guest-stage; then echo 'accepted app-owned stage file'; exit 1; fi
)
echo 'PASS writable or foreign-owned assets rejected'
if "$broker" exec-app-offline 2000 app /probe; then exit 1; fi
if "$broker" exec-app-offline 501 app /probe; then exit 1; fi
if "$broker" exec-app 60001 app /probe; then exit 1; fi
if "$broker" exec-app 501 app /probe; then exit 1; fi
run_profile() (
profile=$1
mkdir "$profile"; cd "$profile"
app_uid=60001
launcher=exec-app-offline; expected=0
if [[ $profile == live ]]; then app_uid=2000; launcher=exec-app; expected=1; fi
for role in app daemon; do
    uid=$app_uid; [[ $role == app ]] || uid=282
    mkdir -p "$role"/{private/var/{tmp,run},proc/self/fd}
    chmod 0555 "$role" "$role/private" "$role/proc" "$role/proc/self"
    chmod 0700 "$role/private/var"
    chown -R "$uid:$uid" "$role/private/var"
    ln -s private/var "$role/var"
    touch "$role"/proc/self/{maps,smaps} "$role/probe-input"
    chmod 0444 "$role/probe-input"
    cp ../probe "$role/probe"; chmod 0555 "$role/probe"
done
ap= bp=; trap cleanup EXIT
(
    while [[ ! -s start ]]; do sleep .02; done
    exec "$broker" "$launcher" "$app_uid" app /probe "$profile" "$(cat start)"
) >app.log 2>&1 & ap=$!
"$broker" --app-uid "$app_uid" --app-pid "$ap" --app-sock app/client.sock --daemon-sock daemon/var/run/bridge.sock \
    --daemon-root daemon --ready-file ready --spawn-daemon /probe daemon "$ap" >daemon.log 2>&1 & bp=$!
for ((i=0;i<200;++i)); do [[ -S daemon/var/run/bridge.sock ]] && break; kill -0 "$bp" || { cat daemon.log; exit 1; }; sleep .01; done
[[ -f ready && -S daemon/var/run/bridge.sock ]] || { cat daemon.log; exit 1; }
dp=$(sed -n 's/^trust-broker: .* daemon pid=\([0-9]*\) uid=282$/\1/p' daemon.log)
[[ -n $dp ]]
echo "$dp" >start
actual=0; wait "$ap" || actual=$?; ap=
[[ $actual == "$expected" ]] || { cat app.log daemon.log; exit 1; }
grep -F 'PASS private guest views' app.log
if [[ $profile == offline ]]; then
    grep -F 'PASS offline app: no inet group, no DNS endpoint, IPv4/IPv6 socket creation denied' app.log
else
    # This chroot deliberately has no dnsproxyd: INET works on Linux, but
    # the separate resolver failure must keep the live preflight closed.
    grep -F 'live app uid=2000 supplementary-gid=3003 AF_INET errno=0 (Success); dnsproxyd connect errno=2' app.log
fi
kill -TERM "$bp"; wait "$bp"; bp=
[[ ! -e ready && ! -e app/client.sock ]]
echo 'PASS host PID round trip through fork/exec/drop and guest-only proc binds'
)
run_profile offline
run_profile live
