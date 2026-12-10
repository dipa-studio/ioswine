#!/system/bin/sh
# Invoke from the lead's private runtime/network namespace as its normal UID.
# The caller's cwd and runner arguments are preserved. No readiness TCP probe.
set -eu
host=127.0.0.1
if [ "${1:-}" = --named ]; then host=localhost; shift; fi
[ "$#" -ge 1 ] || { echo "usage: $0 [--named] (--curl-control | COMMAND [ARG...])" >&2; exit 2; }
umask 077
dir=$(cd "$(dirname "$0")" && pwd)
run=$(mktemp -d "$dir/run.XXXXXX")
log=$run/listener.log
: >"$log"
"$dir/netprobe-tls" "$dir" 0 8 120 >"$log" 2>&1 &
pid=$!
finish() {
    kill "$pid" 2>/dev/null || :
    wait "$pid" 2>/dev/null || :
    cat "$log"
}
trap finish EXIT
trap 'exit 1' HUP INT TERM
tries=0
while ! IFS= read -r first < "$log"; do
    kill -0 "$pid" && [ "$tries" -lt 50 ] || exit 1
    tries=$((tries + 1))
    sleep 0.1
done
case "$first" in PORT=*) port=${first#PORT=} ;; *) exit 1 ;; esac
case "$port" in ''|*[!0-9]*) exit 1 ;; esac
export IOSWINE_NET_FIXTURE_URL="https://$host:$port/fixture.json"
echo "URL=$IOSWINE_NET_FIXTURE_URL LOG=$log"
if [ "$1" = --curl-control ]; then
    printf '{"fixture":"ioswine-loopback-v1"}\n' >"$run/expected"
    status=$(curl -q -4 --noproxy '*' --cacert "$dir/ca.pem" --max-time 8 -sS \
        -o "$run/body" -w '%{http_code}' "$IOSWINE_NET_FIXTURE_URL")
    [ "$status" = 200 ] && cmp "$run/body" "$run/expected" || exit 1
    echo 'curl control: trusted HTTP 200, exact fixture body'
else
    "$@"
fi
