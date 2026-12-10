#!/system/bin/sh
# Read from trusted host stdin as root. No stage file is opened until after su.
set -eu
export PATH=/system/bin:/system/xbin
cd /
run=$1; mode=$2
case "$run" in ''|*[!0-9a-f]*) exit 2;; esac
[ "${#run}" = 16 ] && [ "$(id -u)" = 0 ] || exit 2
case "$mode" in video|av) ;; *) exit 2;; esac
exec unshare -n /system/bin/sh -c '
    set -eu
    ns=$(readlink /proc/self/ns/net)
    [ "$ns" != "$3" ] && [ -z "$(ip -o link show up)" ] && [ -z "$(ip route show)" ] || exit 1
    ip link set lo up
    exec su 2000 /system/bin/timeout -k 4 150 /system/bin/sh "/data/local/tmp/ioswine/tabbar-yattee-$1/video-device.sh" session "$1" "$3" "$ns" "$2"
' sh "$run" "$mode" "$(readlink /proc/self/ns/net)"
