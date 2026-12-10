#!/bin/bash
# Host side of the UIKitCTS headless zeus run. Hold the phone lock:
#   flock -x /tmp/opencode/zeus-phone.lock tests/apps/UIKitCTS/run-zeus.sh build/uikit-cts/run1 \
#       [--lsk F] [--legacy] [--only a,b] [--screen 1080x2400@3] [--dwell 1.0] [--digest D]
set -euo pipefail
cd "$(dirname "$0")/../../.."
export DEV_PREFER_TAILSCALE=1
out=${1:?outdir}; shift
lsk=-; variant=UIKitCTS; only=-; screen=-; dwell=1.0
main=${IOSWINE_MAIN:-$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")}
digest=
hostpresent=${IOSWINE_VISUAL_HOSTPRESENT:-$main/build/081-zeus-picker-bn8soDYU/hostpresent}
relay=${IOSWINE_UX_RELAY:-$main/build/zeus-smoke/iwm-ppm-relay-android}
while [ $# -gt 0 ]; do
    case "$1" in
        --lsk) lsk=$2; shift 2;;
        --legacy) variant=UIKitCTSLegacy; shift;;
        --only) only=$2; shift 2;;
        --screen) screen=$2; shift 2;;
        --dwell) dwell=$2; shift 2;;
        --digest) digest=$2; shift 2;;
        *) echo "unknown $1" >&2; exit 2;;
    esac
done
if [[ -z $digest ]]; then
    [[ -s $main/build/swarm/base-digest ]] || { echo 'Pass --digest or stage the base candidate first.' >&2; exit 2; }
    digest=$(cat "$main/build/swarm/base-digest")
fi
[[ $digest =~ ^[0-9a-f]{64}$ ]] || { echo 'Invalid candidate digest' >&2; exit 2; }
[[ -f $hostpresent && -f $relay ]] || { echo 'Set IOSWINE_VISUAL_HOSTPRESENT and IOSWINE_UX_RELAY to the Android binaries.' >&2; exit 2; }
app=build/tests/apps/$variant.app
[ -x "$app/UIKitCTS" ] || { echo "build $app first (make uikitcts-app)" >&2; exit 2; }
mkdir -p "$out"
D=/data/local/tmp/ioswine/.uikitcts
tar -C build/tests/apps -cf /tmp/opencode/uikitcts-app.tar "$variant.app"
bash tools/dev.sh push tests/apps/UIKitCTS/zeus-run.sh .uc-run.sh >/dev/null
bash tools/dev.sh push /tmp/opencode/uikitcts-app.tar .uc-app.tar >/dev/null
bash tools/dev.sh push "$hostpresent" .uc-hp >/dev/null
bash tools/dev.sh push "$relay" .uc-relay >/dev/null
dlsk=-
if [ "$lsk" != - ]; then bash tools/dev.sh push "$lsk" .uc-lsk >/dev/null; dlsk=$D/lsk.dylib; fi
bash tools/dev.sh root 'sh -s' >/dev/null <<EOS
set -e; b=$D; rm -rf \$b; mkdir -p \$b; cd /data/local/tmp/ioswine
mv .uc-run.sh \$b/run.sh; mv .uc-hp \$b/hostpresent; mv .uc-relay \$b/relay; chmod 755 \$b/hostpresent \$b/relay
tar -C \$b -xf .uc-app.tar; rm -f .uc-app.tar; chmod 755 \$b/$variant.app/UIKitCTS
if [ -f .uc-lsk ]; then mv .uc-lsk \$b/lsk.dylib; chmod 444 \$b/lsk.dylib; fi
EOS
bash tools/dev.sh root "cd $D && EXTRA_ENV='${EXTRA_ENV:-}' sh run.sh $digest $dlsk $D/$variant.app $screen $only $dwell" 2>&1 | grep -v '^\[exit' || true
bash tools/dev.sh root "cd $D/out && tar -czf ../out.tgz . && chmod 644 ../out.tgz" >/dev/null
bash tools/dev.sh pull $D/out.tgz "$out/out.tgz" >/dev/null
bash tools/dev.sh root "rm -rf $D" >/dev/null
tar -C "$out" -xzf "$out/out.tgz" && rm -f "$out/out.tgz" /tmp/opencode/uikitcts-app.tar
for f in "$out"/*.ppm.gz; do [ -f "$f" ] || continue; gunzip -f "$f"; magick "${f%.gz}" "${f%.ppm.gz}.png"; rm -f "${f%.gz}"; done
echo "evidence: $out"
