#!/usr/bin/env bash
# Lead-only; no Activity, Android input, wake, system settings or physical display.
set -euo pipefail
mode=video
if [[ $# == 1 && $1 == --av ]]; then mode=av; elif [[ $# != 0 ]]; then echo "usage: $0 [--av]" >&2; exit 2; fi
src=$(cd "$(dirname "$0")" && pwd -P)
repo=$(dirname "$(git -C "$src" rev-parse --path-format=absolute --git-common-dir)")
cd "$repo"
tools/dev.sh verify-device
umask 077
ref=${IOSWINE_VIDEO_REFERENCE:-$repo/build/081-yattee-mpv-profile-Q4jmgwWl/feed/clock-a.png}
python3 -B -c 'import sys; from pathlib import Path; sys.path.insert(0,sys.argv[1]); from verify_native import reference_chrome; reference_chrome(Path(sys.argv[2]))' "$src" "$ref"
run=$(python3 -c 'import secrets; print(secrets.token_hex(8))')
name=tabbar-yattee-$run; dir=/data/local/tmp/ioswine/$name
out=$repo/build/video-$run; mkdir "$out"
echo "Native $mode evidence: $out"
bash "$src/build-native.sh" "$out" "$run" "$mode"
remote() {
    local reply
    reply=$(tools/dev.sh root "$1" | tr -d '\r') || return 1
    echo "$reply"
    [[ ${reply##*$'\n'} == '[exit 0]' ]]
}
remote "su 2000 mkdir -m 700 $dir"
tools/dev.sh push "$out/inputs.tgz" "$name/inputs.tgz"
remote "cd $dir && su 2000 tar xzf inputs.tgz && su 2000 sha256sum -c SHA256SUMS" > "$out/stage.log"
rc=0
remote "/system/bin/timeout -k 4 160 /system/bin/sh -s -- $run $mode" < "$src/video-bootstrap.sh" > "$out/device.log" || rc=1
if remote "su 2000 /system/bin/sh $dir/video-device.sh collect $run" && tools/dev.sh pull "$dir/results.tgz" "$out/results.tgz"; then
    # Extract only private run receipts. The fresh output directory also holds
    # host inputs; a malformed device archive must not replace any of them.
    python3 - "$out" <<'PY'
from pathlib import Path
import re, shutil, sys, tarfile
out = Path(sys.argv[1])
permitted = r'(?:binding|artifacts\.sha256|(?:guest|gles|helper|http|display|control|audio)\.log|audio-[1-4]\.pcm|timeline|capture-(?:[1-9]|1\d|2[0-4])\.(?:meta|png))'
with tarfile.open(out/'results.tgz', 'r:gz') as archive:
    for member in archive:
        limit = 12 if member.name.endswith('.pcm') else 64
        if not member.isfile() or not re.fullmatch(permitted, member.name) or member.size > limit*1024*1024:
            sys.exit('unexpected result member')
        with (out/member.name).open('xb') as target:
            shutil.copyfileobj(archive.extractfile(member), target)
PY
else
    rc=1
fi
if (( rc )); then
    tail -10 "$out/device.log" >&2
    echo "Incomplete device run; private logs/candidates: $out" >&2
    exit 1
fi
# Preserve raw captures on rejection. Only publish a pass receipt after the
# independent pixel, source and ownership checks all finish successfully.
receipt=displayed.json; verifier=verify_native.py
if [[ $mode == av ]]; then receipt=av.json; verifier=verify_native_av.py; fi
python3 -B "$src/$verifier" "$out" "$run" "$ref" > "$out/result.pending"
mv "$out/result.pending" "$out/$receipt"; cat "$out/$receipt"
