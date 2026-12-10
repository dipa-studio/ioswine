#!/usr/bin/env bash
# Host entry point, from the integration checkout with the private Feather stage.
set -euo pipefail
cd "$(dirname "$0")/../../.."
lib=${1:?usage: bash tests/apps/FeatherSource/replay.sh STAGED_LIB_BASENAME [--sheet-tree|--post-focus-tree|--post-save-tree]}
trace_env=
if [[ $# == 2 && $2 == --sheet-tree ]]; then
    trace_env='IOSWINE_SNAPSHOT_TRACE_WINDOWS=sheet'
elif [[ $# == 2 && $2 == --post-focus-tree ]]; then
    trace_env='IOSWINE_SNAPSHOT_TRACE_WINDOWS=tree:200'
elif [[ $# == 2 && $2 == --post-save-tree ]]; then
    trace_env='IOSWINE_SNAPSHOT_TRACE_WINDOWS=dismiss'
elif [[ $# != 1 ]]; then
    exit 2
fi
recovery=${IOSWINE_SNAPSHOT_NAV_RECOVERY:-0}
case "$recovery" in 0|sheet) ;; *) echo 'Feather replay: expected IOSWINE_SNAPSHOT_NAV_RECOVERY=0 or sheet' >&2; exit 2 ;; esac
stage=${STAGE:-067-calloc-20261205}
loader=${LOADER:-loader-072}
for name in "$stage" "$loader" "$lib"; do
    [[ $name =~ ^[[:alnum:]][[:alnum:]_.-]*$ ]] || exit 2
done

umask 077
mkdir -p build
out=$(mktemp -d build/feather-source-XXXXXXXX)
label=${out##*/}
root=/data/local/tmp/ioswine/$stage
dir=$root/$label
src=tests/apps/FeatherSource
net=tests/apps/NetProbe
echo "Private Feather run: $out"
python3 "$net/server.py" --stage "$out/http" --app feather --port 18776
keys=$(python3 "$net/url-taps.py" "$src/url-keys.txt")
cp "$net/stage-app.sh" "$src/stage-replay.sh" "$out/http/"

# dev.sh returns the remote shell status as its final output line.
remote() {
    tools/dev.sh root "$1" | tr -d '\r' | tee "$out/$2" || return 1
    [[ $(tail -n 1 "$out/$2") == '[exit 0]' ]]
}
remote "cd $root && test -x $loader && test -x hostpresent-071 && test -r $lib && test -r Feather.app/Feather && su 2000 mkdir -m 700 $dir" prepare.log
for file in "$out/http/"*; do
    tools/dev.sh push "$file" "$stage/$label/${file##*/}" >/dev/null
done

rc=0
# Never use the Yattee same-network mode: presenting this sheet starts Featured fetches.
remote "cd $root && sh $dir/stage-http.sh run env $trace_env timeout -k 5 165 sh $dir/stage-replay.sh $label $lib $loader $recovery $keys" run.log || rc=1
while read -r tag name; do
    [[ $tag == frame ]] || continue
    case "$name" in check|sheet|focus|first-key|numeric|typed|stopped|result|detail) ;;
        *) exit 1;;
    esac
    tools/dev.sh pull "$root/070-$label/$name.png" "$out/$name.png" >/dev/null
done < "$out/run.log"
if grep -qx 'frame check' "$out/run.log"; then
    tools/dev.sh pull "$root/070-$label/guest.log" "$out/guest.log" >/dev/null
    tools/dev.sh pull "$dir/receipts" "$out/receipts" >/dev/null
    python3 "$src/inspect_trace.py" "$out/guest.log" --receipts "$out/receipts"
fi
exit "$rc"
