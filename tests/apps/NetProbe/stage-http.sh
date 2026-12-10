#!/system/bin/sh
# From the private runtime stage: sh DIR/stage-http.sh run PRIVATE_RUNNER ARGS...
# With no arguments, serve directly in the foreground (for a host wire check).
set -eu
dir=$(dirname "$0")
case "${1-}" in
    run)
        shift
        [ "$#" -gt 0 ] || exit 2
        parent_ns=$(readlink /proc/self/ns/net)
        exec unshare -n sh "$0" isolated "$parent_ns" "$@" ;;
    run-yattee-loopback)
        # The Yattee shortcut is configured to use only the fixture instance.
        # This comparison preserves the network environment of the NetProbe run.
        shift
        exec su 2000 sh "$0" session current "$@" ;;
    isolated)
        # Only run after unshare -n; the guest, presenter and HTTP listener
        # must share this namespace (abstract Unix sockets are namespaced).
        shift
        net_ns=$(readlink /proc/self/ns/net)
        [ "$1" != "$net_ns" ] || exit 1
        shift
        ip link set lo up
        exec su 2000 sh "$0" session "$net_ns" "$@" ;;
    session)
        shift
        [ "$(id -u)" = 2000 ] || { echo 'fixture: guest must be UID 2000' >&2; exit 1; }
        if [ "$1" != current ] && [ "$1" != "$(readlink /proc/self/ns/net)" ]; then
            echo 'fixture: private net namespace lost' >&2
            exit 1
        fi
        shift
        umask 077
        (set -C; : > "$dir/receipts") || exit 1  # one run per stage
        sh "$0" 2>"$dir/receipts" &
        listener=$!
        trap 'kill "$listener" 2>/dev/null || :; wait "$listener" 2>/dev/null || :' EXIT
        trap 'exit 1' HUP INT TERM
        # A failed bind/exec should not be mistaken for a guest transport failure.
        sleep 1
        kill -0 "$listener"
        "$@"
        exit 0 ;;
    ''|worker) ;;
    *) exit 2 ;;
esac
cd "$dir"
IFS= read -r port < port
if [ "$#" -eq 0 ]; then
    exec nc -s 127.0.0.1 -p "$port" -L timeout 5 sh ./stage-http.sh worker
fi
cr=$(printf '\r')
IFS=' ' read -r method target version || exit 0
case "$version" in "HTTP/1.0$cr"|"HTTP/1.1$cr") ;; *) exit 1 ;; esac
host=other ua=other cfnetwork=0
while IFS= read -r header; do
    [ "$header" != "$cr" ] || break
    case "$header" in
        [Hh][Oo][Ss][Tt]": 127.0.0.1:$port$cr") host=loopback ;;
        [Uu][Ss][Ee][Rr]-[Aa][Gg][Ee][Nn][Tt]:*)
            case "$header" in *Yattee/*) ua=Yattee ;; *Feather/*) ua=Feather ;; esac
            case "$header" in *CFNetwork/*) cfnetwork=1 ;; esac ;;
    esac
done
# Select only generated routes. No incoming string becomes a filename or a log field.
case "$target" in /api/v1/trending\?*) target=/api/v1/trending ;; /*) ;; *) target=other ;; esac
if [ "$method" != GET ]; then method=OTHER; target=method; fi
while read -r route status bytes file; do
    # 'other' is always last in the generated index.
    if [ "$route" = "$target" ] || [ "$route" = other ]; then
        cat "$file" || exit 1
        printf '%s %s status=%s bytes=%s host=%s ua=%s cfnetwork=%s\n' \
            "$method" "$route" "$status" "$bytes" "$host" "$ua" "$cfnetwork" >&2
        exit 0
    fi
done < routes
exit 1
