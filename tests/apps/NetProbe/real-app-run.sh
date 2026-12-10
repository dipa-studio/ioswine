#!/usr/bin/env bash
# Host entry point. Stage a private HTTP listener, presenter and fresh app home.
set -euo pipefail
cd "$(dirname "$0")/../../.."
app=${1:?usage: real-app-run.sh yattee-feed|yattee-form|feather STAGED_LIB_BASENAME [probe-071 actions...]}
lib=${2:?pass the filename of the staged guest library that passed NetProbe}
shift 2
stage=${STAGE:-067-calloc-20261205}
loader=${LOADER:-loader-072}
for name in "$stage" "$lib" "$loader"; do
    [[ $name =~ ^[a-zA-Z0-9][a-zA-Z0-9_.-]*$ ]] || { echo 'expected a stage basename' >&2; exit 2; }
done
case "$app" in
    yattee-feed|yattee-form) bundle=Yattee ;;
    feather) bundle=Feather ;;
    *) echo 'choose yattee-feed, yattee-form or feather' >&2; exit 2 ;;
esac
mode=run
if [[ ${YATTEE_SAME_NET:-0} == 1 ]]; then
    [[ $app == yattee-feed ]] || { echo 'same-network comparison is only for yattee-feed' >&2; exit 2; }
    mode=run-yattee-loopback
fi
for action in "$@"; do
    case "$action" in
        tap:*) [[ $action =~ ^tap:[0-9]+,[0-9]+$ ]] || exit 2 ;;
        wait:*) [[ $action =~ ^wait:[0-9]+$ ]] || exit 2 ;;
        shot:check) ;;
        *) echo 'expected tap:X,Y, wait:SECONDS or shot:check' >&2; exit 2 ;;
    esac
done
umask 077
mkdir -p build
out=$(mktemp -d "build/net076-$app-XXXXXXXX")
label=${out##*/}
root=/data/local/tmp/ioswine/$stage
dir=$root/$label
echo "Private run: $out (receipt: $dir/receipts; optional frame: $root/070-$label/check.png)"
src=tests/apps/NetProbe
python3 "$src/server.py" --app "${bundle,,}" --port 18776 --stage "$out/http"

cp "$src/stage-app.sh" "$out/http/probe.sh"

run_checked() {
    local output last
    output=$(tools/dev.sh root "$1") || return 1
    last=$(printf '%s\n' "$output" | tr -d '\r' | tail -n 1)
    if [[ $last != '[exit 0]' ]]; then
        printf '%s\n' "$output" >&2
        return 1
    fi
}
run_checked "cd $root && test -x $loader && test -x hostpresent-071 && test -r $lib && test -r $bundle.app/Info.plist && su 2000 mkdir -m 700 $dir"
for file in "$out/http/"*; do
    tools/dev.sh push "$file" "$stage/$label/${file##*/}" >/dev/null
done

# One same-process replay. An optional synthetic-frame shot remains private;
# only the fixture receipts return.
defaults=()
if [[ ${AUTO_FOCUS:-1} != 0 ]]; then
    case "$app" in
        yattee-feed) defaults=(wait:5 tap:720,3104 wait:10) ;;
        yattee-form) defaults=(tap:164,124 wait:4 tap:1228,1480 wait:4 tap:520,1352 wait:4 tap:320,716 wait:3) ;;
        feather) defaults=(tap:1328,120 wait:4 tap:400,584 wait:3) ;;
    esac
fi
actions=("${defaults[@]}" "$@")
fixture="sh $dir/stage-http.sh $mode"
guest="timeout -k 5 180 env PTHREAD_MUTEX_USE_ULOCK=1 IOSWINE_KEYBOARD=0 IOSWINE_KEYBOARD_LOCAL_TOUCH=1"
rc=0
run_checked "cd $root && $fixture $guest sh $dir/probe.sh $label $app $bundle $lib $loader ${actions[*]}" || rc=1
tools/dev.sh pull "$dir/receipts" "$out/receipts" >/dev/null || exit 1
# Never print listener diagnostics or free-form data from the device.
grep -E '^(GET|OTHER) (/([a-zA-Z0-9./-]*)|other|method) status=(200|404|405) bytes=[0-9]+ host=(loopback|other) ua=(Yattee|Feather|other) cfnetwork=[01]$' \
    "$out/receipts" || :
(( rc == 0 )) || exit "$rc"
case "$app" in
    yattee-feed) required=(/locations.json /api/v1/trending) ;;
    yattee-form) required=(/api/v1/videos/dQw4w9WgXcQ) ;;
    feather) required=(/) ;;
esac
for path in "${required[@]}"; do
    bytes=$(awk -v p="$path" '$1 == p && $2 == 200 {print $3}' "$out/http/routes")
    if ! grep -Fq "GET $path status=200 bytes=$bytes host=loopback " "$out/receipts"; then
        echo "missing response: GET $path ($bytes bytes)" >&2
        exit 1
    fi
done
echo 'Required HTTP receipts present. Check the private presenter for the UI result.'
