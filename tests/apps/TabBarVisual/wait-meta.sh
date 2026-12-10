#!/system/bin/sh
set -eu
case "$1" in ''|*[!0-9]*) exit 2;; esac
n=0; until [ -s "capture-$1.meta" ]; do [ "$n" -lt 180 ] || exit 1; n=$((n+1)); sleep .1; done
