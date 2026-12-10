#!/system/bin/sh
# Runs under NetProbe/stage-http.sh's isolated namespace, in one fresh app home.
set -eu
label=$1; lib=$2; loader=$3; layout_mode=$4; shift 4
case "$layout_mode" in 0|sheet) export IOSWINE_SNAPSHOT_NAV_RECOVERY=$layout_mode ;; *) exit 2 ;; esac
dir=$(dirname "$0")
out=$(pwd -P)/070-$label
log=$out/guest.log
fifo=$out/hostpresent.ctl
export PTHREAD_MUTEX_USE_ULOCK=1 IOSWINE_KEYBOARD=0 IOSWINE_KEYBOARD_LOCAL_TOUCH=1 IOSWINE_KEYBOARD_OBSERVE=1

# Let the stock runner own both children and their cleanup. Short waits let its
# TERM trap run promptly after any checkpoint, including a failed focus.
hold_app() {
    set -- shot:check
    i=0; while [ "$i" -lt 80 ]; do set -- "$@" wait:1; i=$((i+1)); done
    exec sh "$dir/stage-app.sh" "$label" feather Feather "$lib" "$loader" "$@"
}
hold_app & runner=$!
trap 'kill "$runner" 2>/dev/null || :; wait "$runner" 2>/dev/null || :' EXIT
trap 'exit 1' HUP INT TERM

stop() { echo "STOP: $*"; exit 3; }
send() {
    kill -0 "$runner" && [ -p "$fifo" ] || exit 1
    timeout 2 sh -c 'echo "$1" > "$2"' _ "$1" "$fifo"
}
# The presenter logs this after closing the PNG. Existence alone can race the writer.
frame_written() { grep -Fq " -> $out/$1.png session=" "$out/present.log" 2>/dev/null; }
shot() {
    send "shot $out/$1.png"
    i=0; until frame_written "$1"; do
        i=$((i+1)); [ "$i" -lt 40 ] || { echo "no completed $1 frame"; exit 1; }; sleep 0.1
    done
    echo "frame $1"
}
changes() { grep -ac '^\[keyboard-observe\] editing-changed class=UITextField firstResponder=1$' "$log" || :; }
read -r path status bytes reply < "$dir/routes"
[ "$path" = / ] && [ "$status" = 200 ] || exit 1
root_receipts() { grep -ac "^GET / status=200 bytes=$bytes host=loopback " "$dir/receipts" || :; }

i=0; until frame_written check; do
    kill -0 "$runner" || { echo 'guest/presenter failed to start'; exit 1; }
    i=$((i+1)); [ "$i" -lt 160 ] || { echo 'no completed initial frame'; exit 1; }; sleep 0.5
done
echo 'frame check'
grep -Fq '[present] geometry screen=1440x3200 client=720x1600 scale=2.00 offset=0,0' "$log" || stop 'different geometry; fixed tap points are not applicable'
send 'tap 1328 120' # Sources toolbar +
sleep 4
shot sheet
if [ "${IOSWINE_SNAPSHOT_TRACE_WINDOWS-}" = sheet ]; then
    grep -Eq '^\[snapshot\] tree-nav .* outer=[^ ]*PresentationHostingController' "$log" ||
        stop 'no pre-focus presentation tree; check the staged diagnostic library and sheet transition'
fi
begins() { grep -ac '^\[keyboard-observe\] editing-began class=UITextField firstResponder=1$' "$log" || :; }
before=$(begins)
send 'tap 400 584'  # Enter Source URL
sleep 3
shot focus
if [ "${IOSWINE_SNAPSHOT_TRACE_WINDOWS-}" = sheet ]; then
    echo 'Presentation tree captured; inspect sheet/focus frames and field target. No keys or Save sent.'
    exit 0
fi
if [ "${IOSWINE_SNAPSHOT_TRACE_WINDOWS-}" = tree:200 ]; then
    i=0; until grep -aq '^\[snapshot\] frame 200 ' "$log"; do
        kill -0 "$runner" || stop 'runner stopped before post-focus sample'
        i=$((i+1)); [ "$i" -lt 100 ] || stop 'post-focus sample timed out'; sleep 0.2
    done
    awk '/^\[touch\] up x=100 y=146 id=0$/ { up=1 }
         /^\[snapshot\] tree-nav frame=200 .* outer=[^ ]*PresentationHostingController/ { late=up }
         END { exit !late }' "$log" || stop 'no sheet tree after field tap; timing inconclusive'
    echo 'Captured sheet navigation/layers after the field tap. No keys or Save sent.'
    exit 0
fi
grep -Fq '[keyboard-observe] ready' "$log" || stop 'editing observer unavailable; inspect sheet/focus frames'
[ "$(begins)" -gt "$before" ] || stop 'no native begin-editing; compare sheet/focus frames and the field tap target'

# NetProbe/url-taps.py emits h,t,t,p,123, then the numeric keyplane taps.
# A touch target or a keyboard window alone does not demonstrate a text edit.
pos=0
for action do
    pos=$((pos+1)); point=${action#tap:}
    before=$(changes)
    send "tap ${point%,*} ${point#*,}"
    if [ "$pos" -eq 5 ]; then sleep 0.5; shot numeric; continue; fi
    i=0; until [ "$(changes)" -gt "$before" ]; do
        i=$((i+1)); if [ "$i" -ge 20 ]; then
            shot stopped
            stop "tap $pos: no new native editing change (also check observer limit); Save not attempted"
        fi
        sleep 0.1
    done
    sleep 0.25
    if [ "$pos" -eq 1 ]; then shot first-key; fi
done
sleep 1
shot typed
before=$(root_receipts)
echo "root receipts before Save: $before"
[ "$before" -eq 0 ] || stop 'pre-Save traffic; cannot attribute the fixture receipt'
send 'tap 1300 192' # Save centre in the calibration frame
sleep 6
shot result
after=$(root_receipts)
echo "root receipts after Save: $after"
[ "$after" -gt 0 ] || stop 'no completed fixture GET; inspect typed URL, Save state/target and any visible error'
if [ "${IOSWINE_SNAPSHOT_TRACE_WINDOWS-}" = dismiss ]; then
    awk '/^\[touch\] down x=332 y=30 id=0$/ { plus=1 }
         /^\[touch\] up x=325 y=48 id=0$/ { save=1 }
         /^\[snapshot\] nav top=[^ ]*PresentationHostingController/ { presented=1; returned=0; after=0 }
         /^\[snapshot\] nav top=[^ ]* prev=[^ ]*PresentationHostingController/ { returned=presented && save }
         /^\[snapshot\] tree-nav .* tab=/ { if (!plus) before=1; if (returned) after=1 }
         END { exit !(before && after) }' "$log" || stop 'missing Sources baseline or post-Save dismissal tree; compare result frame and guest log'
    echo 'Captured root trees before + and after Save and dismissal; inspect selected tab and list.'
fi
echo 'Loopback GET / received and answered after Save tap. Check result.png for app outcome.'
if [ "${IOSWINE_SNAPSHOT_TRACE_WINDOWS-}" = dismiss ]; then
    # Measured center of Loopback Shelf in the 1440x3200 private Sources frame.
    send 'tap 720 1330'
    sleep 3
    shot detail
fi
