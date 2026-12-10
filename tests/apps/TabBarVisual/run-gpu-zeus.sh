#!/usr/bin/env bash
# Lead-only. No Activity, default display, Android input or installed app data.
set -euo pipefail
src=$(cd "$(dirname "$0")" && pwd -P)
tree=$(cd "$src/../../.." && pwd -P)
common=$(git -C "$tree" rev-parse --path-format=absolute --git-common-dir)
repo=${IOSWINE_VISUAL_REPO:-$(dirname "$common")}

app=${1:-both}
mode=${2:-}
if [[ $app == both ]]; then
    [[ -z $mode || $mode == repeat ]] || { echo "Usage: $0 both [repeat]" >&2; exit 2; }
    if [[ $mode == repeat ]]; then
        trap 'exit 1' HUP INT TERM
        rc=0
        for target in aidoku feather; do bash "$src/run-gpu-zeus.sh" "$target" repeat || rc=1; done
        exit "$rc"
    fi
    bash "$src/run-gpu-zeus.sh" aidoku
    bash "$src/run-gpu-zeus.sh" feather sequence
    exit 0
fi
case "$app" in
    aidoku)
        mode=${mode:-library}
        [[ $mode == library || $mode == repeat ]] || { echo "Usage: $0 aidoku [library|repeat]" >&2; exit 2; }
        ;;
    feather)
        mode=${mode:-sequence}
        case "$mode" in sources|sequence|repeat) ;; *) echo "Usage: $0 feather [sources|sequence|repeat]" >&2; exit 2;; esac
        ;;
    *)
        echo "Usage: $0 {aidoku [library|repeat]|feather [sources|sequence|repeat]|both [repeat]}" >&2
        exit 2
        ;;
esac

cd "$repo"
tools/dev.sh verify-device
scale=${IOSWINE_PROBE_RENDER_SCALE:-3}
case "$scale" in 3|4) ;; *) echo "IOSWINE_PROBE_RENDER_SCALE must be 3 or 4" >&2; exit 2;; esac
lsk=${IOSWINE_PROBE_LSK:-$repo/build/libsystem_kernel.dylib}
helper=${IOSWINE_VISUAL_HELPER:-$repo/build/metal-helper-android}
loader=${IOSWINE_VISUAL_LOADER:-$repo/build/ioswine-loader}
evidence=${IOSWINE_VISUAL_EVIDENCE:-$repo/build}
for f in "$lsk" "$helper" "$loader"; do [[ -r $f ]] || { echo "Missing readable artifact: $f" >&2; exit 2; }; done

run=$(python3 -c 'import secrets; print(secrets.token_hex(8))')
name=tabbar-$app-$run
out=$repo/build/$name
dir=/data/local/tmp/ioswine/$name
mkdir -m 700 "$out"
echo "Evidence: $out"

python3 -B -c 'import sys; from pathlib import Path; sys.path.insert(0,sys.argv[1]); from tabbar_visual import references; references(Path(sys.argv[2]), sys.argv[3], repeat=sys.argv[4]=="repeat")' \
    "$src" "$evidence" "$app" "$mode"
bash "$src/build-display.sh" "$out" "$name"

remote() {
    local reply
    reply=$(tools/dev.sh root "$1" | tr -d '\r') || return 1
    [[ ${reply##*$'\n'} == '[exit 0]' ]]
}
remote "su 2000 mkdir -m 700 $dir"
for filename in gpu-device.sh wait-meta.sh; do tools/dev.sh push "$src/$filename" "$name/$filename"; done
for filename in tabbar.jar libscanout-test.so private-host; do tools/dev.sh push "$out/$filename" "$name/$filename"; done
tools/dev.sh push "$lsk" "$name/kernel.dylib"
tools/dev.sh push "$helper" "$name/helper"
tools/dev.sh push "$loader" "$name/loader"
sha256sum "$lsk" "$helper" "$loader" "$out/private-host" "$out/libscanout-test.so" "$out/tabbar.jar" > "$out/staged-host.sha256"

grant=once; [[ $mode != repeat ]] || grant=repeat
tools/dev.sh root "cd $dir && su 2000 timeout -k 3 120 sh gpu-device.sh $app $run run $scale $grant" > "$out/device.log" 2>&1 & session=$!
finish() {
    local rc=$?
    trap - EXIT HUP INT TERM
    remote "su 2000 mkdir $dir/stop" || :
    wait "$session" || :
    for f in guest.log helper.log display.log control.log guest.pid artifacts.sha256; do
        tools/dev.sh pull "$dir/$f" "$out/$f" > /dev/null 2>&1 || :
    done
    if (( rc != 0 )); then
        echo "Stopped ($app/$mode). Confirmed images, retained capture-*.png, diagnostics and logs: $out" >&2
        if [[ -s $out/guest.log ]]; then grep -aE 'declin|vibrant|FATAL|STOP' "$out/guest.log" | tail -8 || :; fi
        if [[ -s $out/helper.log ]]; then tail -6 "$out/helper.log"; fi
        if [[ -s $out/display.log ]]; then tail -4 "$out/display.log"; fi
    fi
    exit "$rc"
}
trap finish EXIT; trap 'exit 1' HUP INT TERM

for ((i=0; i<18; ++i)); do
    remote "su 2000 test -f $dir/receiver.ready" && break
    kill -0 "$session" || exit 1
    sleep .3
done
remote "su 2000 test -f $dir/receiver.ready" || { echo 'Receiver is not ready' >&2; exit 1; }

opts=()
[[ $mode == sources ]] && opts+=(--sources-only)
[[ $mode == repeat ]] && opts+=(--repeat)
python3 -B "$src/tabbar_visual.py" "$app" "$run" "$out" "$repo" "$evidence" "$scale" "${opts[@]}" 2>&1 | tee "$out/visual.log"
echo "PRIVATE OWN-CONTENT ONLY: $app ($mode) verified with vibrant tab-bar oracle; physical fps unmeasured. $out"
