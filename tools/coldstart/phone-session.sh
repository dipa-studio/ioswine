#!/bin/bash
# One phone hold (<= 280 s, swarm-phone-protocol §0): select dev candidate LABEL
# through the main checkout's tools/dev-candidate.sh (never a worktree copy),
# measure BUNDLES (Aidoku.app,RedditApp.app,...) with session.py, always restore the lead's base candidate.
#   timeout 2100 flock -x -w 1800 /tmp/opencode/zeus-phone.lock \
#     timeout -k 30 280 tools/coldstart/phone-session.sh LABEL OUT APPS [candidate args with absolute paths...]
# LABEL "base" measures the selected base without staging anything.
cd "$(dirname "$0")/../.."
export DEV_PREFER_TAILSCALE=1
main=${IOSWINE_MAIN:-$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")}
DC=$main/tools/dev-candidate.sh
[[ -x $DC ]] || { echo 'Set IOSWINE_MAIN to the checkout holding the base candidate.' >&2; exit 2; }
# Work ends by 200 s; the EXIT trap's restore and teardown need the rest of the 280 s hold.
deadline=$(( $(date +%s) + 200 ))
label=$1 out=$2 apps=$3; shift 3
cs() { timeout "$1" bash tools/dev.sh root "sh /data/local/tmp/ioswine/.cs.sh $2"; }
restore() {
    cs 40 stop >/dev/null 2>&1
    timeout 30 bash tools/dev.sh root 'rm -f /data/local/tmp/ioswine/debug-boot-timing' >/dev/null 2>&1
    for i in 1 2 3; do
        timeout 40 bash "$DC" --restore 2>&1 | grep -q 'deferred' || return 0
        sleep 3
    done
}
trap restore EXIT
# A guest left running by an earlier holder blocks selection: stop it the way
# the Stop button does (Surface session helper; no screen input, rule 00).
timeout 30 bash tools/dev.sh push tools/coldstart/cs.sh .cs.sh >/dev/null
cs 40 stop
# Read-only check of launch.sh's batched helpers under zeus's own mksh/toybox.
timeout 30 bash tools/dev.sh push tools/coldstart/launch-helpers-zeus.sh .lh.sh >/dev/null
timeout 60 bash tools/dev.sh root 'sh /data/local/tmp/ioswine/.lh.sh' | tee /dev/stderr | grep -q ALL-OK || exit 1
if [ "$label" != base ]; then
    sel=$(timeout 80 bash "$DC" "$label" "$@" 2>&1); rc=$?
    printf '%s\n' "$sel"
    [ "$rc" = 0 ] && ! printf '%s' "$sel" | grep -q deferred || exit 1
fi
timeout $(( deadline - $(date +%s) - 20 )) python3 tools/coldstart/session.py "$out" "$apps" \
    --secs 10 --shots 3000,8000 --deadline $((deadline - 20))
