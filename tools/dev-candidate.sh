#!/bin/bash
# Swarm dev candidate: build a payload from the installed base plus replaced
# files, stage it on zeus and select it for real-launcher (Surface app) tests.
#
#   tools/dev-candidate.sh <label> [--lsk F] [--loader F] [--metal-helper F]
#        [--metal-plugin F] [--webkit-bridge F] [--webkit-helper F]
#        [--audio-helper F] [--vdec-helper F]
#        [--launch F] [--trustd F] [--trust-broker F] [--apk F]
#   tools/dev-candidate.sh --restore      # reselect the lead's base candidate
#
# Hold the phone lock for the whole session (selection + your test):
#   flock -x /tmp/opencode/zeus-phone.lock tools/dev-candidate.sh mylabel --lsk build/x.dylib
# Base: build/swarm/base-payload (lead-approved, = installed candidate; digest in
# build/swarm/base-digest). Each selection keeps a small rollback dir on zeus.
set -euo pipefail
cd "$(dirname "$0")/.."
export DEV_PREFER_TAILSCALE=1
# The base is always the lead's copy in the MAIN repository, even when this
# script runs from a worktree (stale per-worktree base copies restored old builds).
MAIN=$(cd "$(git rev-parse --git-common-dir)/.." && pwd)
base=$MAIN/build/swarm/base-payload
base_digest=$(cat "$MAIN/build/swarm/base-digest")
files=(ioswine-loader launch.sh libsystem_kernel.dylib tls_sites.bin
  System/Library/Extensions/IOSwineMetal.bundle/Info.plist System/Library/Extensions/IOSwineMetal.bundle/IOSwineMetal
  System/Library/Extensions/IOSwineGLEngine.bundle/Info.plist System/Library/Extensions/IOSwineGLEngine.bundle/IOSwineGLEngine
  usr/lib/ioswine/pasted.dylib android/metal-helper android/gles-helper android/audio-helper android/turnip.so android/trust-broker
  android/ioswine-surface.apk trustd/daemon.dylib WebKitHelper usr/lib/ioswine/webkit_bridge.dylib)

select_digest() {
    local serial out
    [[ $1 =~ ^[0-9a-f]{64}$ ]] || { echo 'Invalid candidate digest' >&2; return 2; }
    serial=$(tools/dev.sh configured-serial)
    tools/dev.sh verify-device
    # The lock holder owns the phone: stop any guest a previous holder left running
    # (same path as the Surface Stop button), then select. "deferred" is a failure.
    bash tools/dev.sh root 'apk=$(pm path org.ioswine.surface | head -n 1); apk=${apk#package:}; "${apk%/base.apk}/lib/arm64/libioswine-storage.so" --session-stop; input keyevent KEYCODE_WAKEUP; cmd statusbar collapse' >/dev/null 2>&1 || :
    bash tools/dev.sh push tools/dev-candidate-select.sh .dev-select.sh >/dev/null
    out=$(bash tools/dev.sh root "sh /data/local/tmp/ioswine/.dev-select.sh $1 $serial; rm -f /data/local/tmp/ioswine/.dev-select.sh" 2>&1)
    echo "$out"
    case "$out" in *deferred*) return 75;; *selected=*) return 0;; *) return 1;; esac
}

if [ "${1:-}" = --restore ]; then select_digest "$base_digest"; exit $?; fi
label=${1:?label}; shift
case "$label" in *[!A-Za-z0-9_-]*|'') echo 'bad label' >&2; exit 2;; esac
out=build/swarm/cand-$label
rm -rf "$out"; mkdir -p "$out/payload"; cp -al "$base/." "$out/payload/"
replace() {
    [ -f "$2" ] || { echo "missing $2" >&2; exit 2; }
    rm -f "$out/payload/$1"; cp "$2" "$out/payload/$1"
    case "$1" in  # local harnesses (InteractiveUX) execute payload files directly
        ioswine-loader|launch.sh|android/metal-helper|android/trust-broker|android/*-helper|WebKitHelper|*/IOSwineMetal) chmod 755 "$out/payload/$1";;
        *) chmod 644 "$out/payload/$1";;
    esac
    changed+=("$1")
}
add_file() {
    replace "$1" "$2"
    local f
    for f in "${files[@]}"; do [ "$f" = "$1" ] && return 0; done
    files+=("$1")
}
changed=()
while [ $# -gt 0 ]; do
    case "$1" in
        --lsk) replace libsystem_kernel.dylib "$2";;
        --loader) replace ioswine-loader "$2";;
        --metal-helper) replace android/metal-helper "$2";;
        --metal-plugin) replace System/Library/Extensions/IOSwineMetal.bundle/IOSwineMetal "$2";;
        --webkit-bridge) replace usr/lib/ioswine/webkit_bridge.dylib "$2";;
        --webkit-helper) replace WebKitHelper "$2";;
        --audio-helper) replace android/audio-helper "$2";;
        --vdec-helper) add_file android/vdec-helper "$2";;
        --launch) replace launch.sh "$2";;
        --trustd) replace trustd/daemon.dylib "$2";;
        --trust-broker) replace android/trust-broker "$2";;
        --apk) replace android/ioswine-surface.apk "$2";;
        *) echo "unknown option $1" >&2; exit 2;;
    esac
    shift 2
done
rm -f "$out/payload/SHA256SUMS"
(cd "$out/payload" && sha256sum "${files[@]}" > SHA256SUMS)
digest=$(sha256sum "$out/payload/SHA256SUMS" | cut -d' ' -f1); echo "$digest" > "$out/digest"
echo "candidate $label = $digest (changed: ${changed[*]:-none})"
tar -C "$out/payload" -cf "/tmp/opencode/dc-$label.tar" SHA256SUMS "${changed[@]}"
tools/dev.sh verify-device
bash tools/dev.sh push "/tmp/opencode/dc-$label.tar" .dc.tar >/dev/null; rm -f "/tmp/opencode/dc-$label.tar"
bash tools/dev.sh root 'sh -s -- '"$base_digest $digest" <<'EOF'
set -eu; umask 077
store=/data/local/tmp/ioswine/classic-gpu; o=$store/$1; n=$store/$2
if [ ! -d "$n" ]; then rm -rf "$n.tmp"; cp -a "$o" "$n.tmp"; tar -C "$n.tmp" -xf /data/local/tmp/ioswine/.dc.tar
  chown -hR 0:0 "$n.tmp"
  for f in ioswine-loader launch.sh android/trust-broker usr/lib/ioswine/pasted.dylib WebKitHelper \
    System/Library/Extensions/IOSwineMetal.bundle/IOSwineMetal System/Library/Extensions/IOSwineGLEngine.bundle/IOSwineGLEngine; do chmod 500 "$n.tmp/$f"; done
  chmod 555 "$n.tmp/android/metal-helper" "$n.tmp/android/gles-helper" "$n.tmp/android/audio-helper"; chmod 444 "$n.tmp/android/turnip.so"
  if [ -f "$n.tmp/android/vdec-helper" ]; then chmod 555 "$n.tmp/android/vdec-helper"; fi
  for f in libsystem_kernel.dylib tls_sites.bin android/ioswine-surface.apk trustd/daemon.dylib usr/lib/ioswine/webkit_bridge.dylib SHA256SUMS \
    System/Library/Extensions/IOSwineMetal.bundle/Info.plist System/Library/Extensions/IOSwineGLEngine.bundle/Info.plist; do chmod 400 "$n.tmp/$f"; done
  (cd "$n.tmp"; test "$(sha256sum SHA256SUMS | cut -d' ' -f1)" = "$2"; sha256sum -c SHA256SUMS >/dev/null)
  mv "$n.tmp" "$n"
fi
rm -f /data/local/tmp/ioswine/.dc.tar; echo STAGED_OK
EOF
select_digest "$digest"
exit $?
