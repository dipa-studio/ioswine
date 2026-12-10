#!/usr/bin/env bash
# Lead-only. No Activity, default display, Android input or installed app data.
set -euo pipefail
src=$(cd "$(dirname "$0")" && pwd -P)
tree=$(cd "$src/../../.." && pwd -P)
common=$(git -C "$tree" rev-parse --path-format=absolute --git-common-dir)
repo=${IOSWINE_VISUAL_REPO:-$(dirname "$common")}
cd "$repo"
tools/dev.sh verify-device
mode=${1:-sequence}; case "$mode" in home|sequence|timing) ;; *) exit 2;; esac
scale=${IOSWINE_PROBE_RENDER_SCALE:-3}; case "$scale" in 3|4) ;; *) exit 2;; esac
lsk=${IOSWINE_PROBE_LSK:-$repo/build/libsystem_kernel.dylib}; helper=${IOSWINE_VISUAL_HELPER:-$repo/build/metal-helper-android}
loader=${IOSWINE_VISUAL_LOADER:-$repo/build/ioswine-loader}; evidence=${IOSWINE_VISUAL_EVIDENCE:-$repo/build}
run=$(python3 -c 'import secrets; print(secrets.token_hex(8))'); name=yattee-$run
duration=120; args=()
if [[ $mode == timing ]]; then
    seconds=${2:-60}; case "$seconds" in 60|600) ;; *) exit 2;; esac
    command -v "${TRACE_PROCESSOR:-trace_processor_shell}" >/dev/null
    name=scroll-$run; duration=$((seconds+220)); args=("$seconds")
    lsk=${IOSWINE_PROBE_LSK:-$repo/build/classic-scroll/scroll.dylib}; helper=${IOSWINE_VISUAL_HELPER:-$repo/build/metal-helper-android-scroll}
fi
for f in "$lsk" "$helper" "$loader"; do [[ -r $f ]] || { echo "Missing $f" >&2; exit 1; }; done
out=$repo/build/$name; dir=/data/local/tmp/ioswine/$name
mkdir -m 700 "$out"
echo "Evidence: $out"
python3 -B -c 'import sys; from pathlib import Path; sys.path.insert(0,sys.argv[1]); from gpu_visual import references; references(Path(sys.argv[2]))' "$src" "$evidence"
bash "$src/build-display.sh" "$out" "$name" "$mode"
make -j1 -s -C "$tree" -f Makefile -f tests/apps/ClassicScroll/scroll.mk build/classic-scroll/private-host-android
remote() {
    local reply
    reply=$(tools/dev.sh root "$1" | tr -d '\r') || return 1
    [[ ${reply##*$'\n'} == '[exit 0]' ]]
}
if [[ $mode == timing ]]; then
    remote "su 2000 sh -s -- create $run private $seconds" < "$src/stage.sh"
    tools/dev.sh push "$src/stage.sh" "$name/stage.sh"
else
    remote "su 2000 mkdir -m 700 $dir"
fi
for filename in gpu-device.sh wait-meta.sh; do tools/dev.sh push "$src/$filename" "$name/$filename"; done
for filename in yattee.jar libscanout-test.so; do tools/dev.sh push "$out/$filename" "$name/$filename"; done
tools/dev.sh push "$lsk" "$name/kernel.dylib"
tools/dev.sh push "$helper" "$name/helper"
tools/dev.sh push "$loader" "$name/loader"
tools/dev.sh push "$tree/build/classic-scroll/private-host-android" "$name/private-host"
sha256sum "$lsk" "$helper" "$loader" > "$out/staged-host.sha256"
tools/dev.sh root "cd $dir && su 2000 timeout -k 3 $duration sh gpu-device.sh $run run $scale ${args[*]}" > "$out/device.log" 2>&1 & session=$!
finish() {
    local rc=$?
    trap - EXIT HUP INT TERM
    remote "su 2000 mkdir $dir/stop" || :
    wait "$session" || :
    for f in guest.log helper.log display.log control.log guest.pid artifacts.sha256; do
        if [[ $mode == timing && $rc == 0 && -s $out/$f ]]; then continue; fi
        tools/dev.sh pull "$dir/$f" "$out/$f" > /dev/null 2>&1 || :
    done
    if (( rc != 0 )); then
        echo "Stopped. Confirmed images, captured candidates and original logs: $out" >&2
        if [[ -s $out/guest.log ]]; then grep -aE 'declin|FATAL|STOP' "$out/guest.log" | tail -5 || :; fi
        if [[ -s $out/display.log ]]; then tail -4 "$out/display.log"; fi
    fi
    exit "$rc"
}
trap finish EXIT; trap 'exit 1' HUP INT TERM
for ((i=0; i<18; ++i)); do
    remote "su 2000 test -f $dir/receiver.ready" && break
    kill -0 "$session" || exit 1; sleep .3
done
remote "su 2000 test -f $dir/receiver.ready" || { echo 'Receiver is not ready' >&2; exit 1; }
if [[ $mode == timing ]]; then
    python3 -B "$src/private_timing.py" record "$out" --seconds "$seconds" --scale "$scale" --repo "$repo" --references "$evidence"
    exit
fi
opts=(); [[ $mode == sequence ]] || opts+=(--home-only)
python3 -B "$src/gpu_visual.py" "$run" "$out" "$repo" "$evidence" "$scale" "${opts[@]}" 2>&1 | tee "$out/visual.log"
echo "PRIVATE OWN-CONTENT ONLY: $mode verified; physical fps unmeasured. $out"
