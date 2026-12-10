#!/system/bin/sh
# Run locally on the PC or through tools/dev.sh on hardware. No Android input,
# Activity commands, process discovery or screen capture. Use the stage owner's UID.
set -eu
umask 077
action=${1:?create|grant|revoke|pictures} run=${2:?16 hex run ID} scope=${3:?private|physical} seconds=${4:?60|600}
case "$run" in ''|*[!0-9a-f]*) exit 2;; esac
[ "${#run}" -eq 16 ] || exit 2
case "$scope" in private|physical) ;; *) exit 2;; esac
case "$seconds" in 60|600) ;; *) exit 2;; esac
stage=/data/local/tmp/ioswine/scroll-$run

if [ "$action" = create ]; then
    # Fail on reuse, including a symlink or an old home belonging to this UID.
    mkdir -m 700 "$stage"
    mkdir -p "$stage/home/Documents" "$stage/home/tmp" "$stage/home/Library/Caches" \
        "$stage/home/Library/Application Support" "$stage/home/Library/Preferences" "$stage/home/Library/SharedResources"
    printf '%s\n' "$run $scope $seconds" > "$stage/owner"
    cat > "$stage/workload.env" <<EOF
export HOME=$stage/home CFFIXED_USER_HOME=$stage/home TMPDIR=$stage/home/tmp/
export IPHONE_SHARED_RESOURCES_DIRECTORY=$stage/home/Library/SharedResources
export IOSWINE_SCROLL_RUN=$run IOSWINE_TIMING_RUN=$run IOSWINE_SCROLL_SCOPE=$scope IOSWINE_SCROLL_SECONDS=$seconds
export IOSWINE_TOUCH=1 IOSWINE_TOUCH_DIRECT=1 IOSWINE_TOUCH_TRACE=0 IOSWINE_TOUCH_SELFTEST=0 IOSWINE_TOUCH_TAP_HACK=0
export IOSWINE_RENDERS_LOCALLY=1 IOSWINE_FAKEBOARD=1 IOSWINE_IOKIT=1 IOSWINE_LIQUID_GLASS=0 IOSWINE_CARENDER=0
export FEATUREFLAGS_DISABLED=SwiftUI/Solarium:UIKit/keyboard_oop FEATUREFLAGS_ENABLED=UIKit/UIPreferences
EOF
    if [ "$scope" = private ]; then
        printf '%s\n' "export IOSWINE_SURFACE_SOCKET=ioswine-scroll-$run IOSWINE_SNAPSHOT=1 IOSWINE_SNAPSHOT_SCALE=2 IOSWINE_SNAPSHOT_MS=80 IOSWINE_SNAPSHOT_PNG=$stage/snap.png" >> "$stage/workload.env"
    else
        printf '%s\n' 'export IOSWINE_SNAPSHOT=0' >> "$stage/workload.env"
    fi
    # Separate, explicitly sourced file for the two instrumented GPU peers.
    # The ordinary CPU/private replay keeps its existing workload.env.
    cat > "$stage/revisions.env" <<EOF
. "$stage/workload.env"
export IOSWINE_YATTEE_REVISIONS=1 IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=scanout
export IOSWINE_METAL_SCANOUT=1 IOSWINE_METAL_HELPER_SOCK=$stage/iwm.sock IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0
unset IOSWINE_SNAPSHOT_PNG
EOF
    echo "$stage/workload.env"
    exit 0
fi

pid=${5:?exact PID from this guest's ready receipt}
case "$pid" in ''|*[!0-9]*) exit 2;; esac
[ "$pid" -gt 1 ] && [ "$pid" -le 2147483647 ] || exit 2
[ "$(cd -P "$stage" && pwd -P)" = "$stage" ] && [ "$(stat -c '%a:%u' "$stage")" = "700:$(id -u)" ] || exit 2
[ "$(cat "$stage/owner")" = "$run $scope $seconds" ] || exit 2
[ -f "$stage/guest.log" ] && [ ! -L "$stage/guest.log" ] || exit 2
grep -Fxq "IWSCROLL/$run/ready/$pid/$scope/$seconds" "$stage/guest.log" || exit 2
permit=$stage/allow-$scope-$pid-$seconds
case "$action" in
revoke) rmdir "$permit"; exit 0;;
grant)
    kill -0 "$pid"
    # Separate directory remains consumed if the grant is revoked. A stale
    # process or another guest with the same numeric PID cannot be re-armed.
    mkdir "$stage/granted-once"
    mkdir "$permit"
    exit 0;;
pictures) [ "$scope" = private ] || exit 2;;
*) exit 2;;
esac

# Only the dedicated hostpresent's own BGRA frame copy, never a display. Capture
# a short visual control in parallel with the real gesture; PNG work stays out of
# physical timing. The production hostpresent writes each tagged PNG atomically.
ctl=$stage/hostpresent.ctl
private_presenter() {
    [ -p "$ctl" ] && [ ! -L "$ctl" ] && [ -f "$stage/present.log" ] && [ ! -L "$stage/present.log" ] &&
        grep -Fq "listening on @ioswine-scroll-$run ctl=$ctl " "$stage/present.log" &&
        grep -Fxq "[classic-scroll] accepted single guest pid=$pid" "$stage/present.log" &&
        [ "$(grep -c 'client HELLO ' "$stage/present.log")" -eq 1 ] && kill -0 "$pid"
}
private_presenter || exit 2
[ ! -e "$permit" ] || { echo 'start pictures at the top of Browsing before granting' >&2; exit 2; }
out=$stage/pictures
mkdir "$out"
shot() {
    private_presenter || exit 2
    timeout 2 sh -c 'printf "shot %s\n" "$1" > "$2"' _ "$out/$1.png" "$ctl"
    shot_wait=0
    while [ ! -s "$out/$1.png" ]; do
        shot_wait=$((shot_wait+1)); [ "$shot_wait" -le 50 ] || exit 2; sleep 0.1
    done
    private_presenter || exit 2
}
shot before
echo 'before.png saved; waiting up to 60 seconds for the separate grant'
n=0
until grep -Fxq "IWSCROLL/$run/hit/stream.yattee.app/174/Browsing/collection-cell" "$stage/guest.log"; do
    n=$((n+1)); [ "$n" -le 600 ] || exit 2; sleep 0.1
done
n=0
while [ "$n" -lt 20 ]; do
    n=$((n+1)); shot "motion-$n"; sleep 0.2
done
