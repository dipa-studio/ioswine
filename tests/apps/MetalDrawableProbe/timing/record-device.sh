#!/system/bin/sh
# Runs only in a fresh ioswine stage. No input, Activity, display-mode, power,
# lockscreen, screenshot, system-log or global tracing reset commands.
set -eu
cd "${0%/*}"
umask 077
if [ "$1" = stage-smoke ]; then
    [ "$#" = 1 ]
    cat config.txt > stage-ok.txt
    exit 0
fi
scope=$1 pid=$2 seconds=$3 layer=$4
case "$scope" in physical|private-virtual) ;; *) exit 2;; esac
case "$seconds" in 60|600) ;; *) exit 2;; esac
case "$pid" in ''|*[!0-9]*) exit 2;; esac
echo "$layer" | grep -Eq '^ioswine-metal-[0-9a-f]{16}$' || exit 2
sf=$(pidof surfaceflinger)
case "$sf" in ''|*[!0-9]*) exit 2;; esac

guard() {
    test ! -e cancel || return 1
    test -d "/proc/$pid" && test -d "/proc/$sf" || return 1
    test "$scope" = physical || return 0
    # Fail closed on vendor layouts we do not recognize. Never save dumps of
    # other windows. A keyguard or new focused window invalidates this run.
    test "$(tr '\000' '\n' < "/proc/$pid/cmdline" | head -n 1)" = org.ioswine.surface || return 1
    dumpsys -t 2 SurfaceFlinger --list | grep -Eq "^$layer(#[0-9]+)?$" || return 1
    dumpsys -t 2 window displays | awk '
        /Display: mDisplayId=/ { primary = ($0 ~ /mDisplayId=0( |$)/) }
        primary && /mCurrentFocus=Window\{[^}]* org\.ioswine\.surface\/(android\.app\.NativeActivity|\.PresenterActivity|org\.ioswine\.surface\.PresenterActivity)\}/ { found++ }
        END { exit found != 1 }' || return 1
    dumpsys -t 2 window policy | awk '
        /KeyguardServiceDelegate *$/ { delegate=1; next }
        delegate && /showing=/ { if ($0 ~ /^ *showing=false *$/) unlocked++; delegate=0 }
        END { exit unlocked != 1 }' || return 1
    dumpsys -t 2 power | grep -Eq '^ *mWakefulness=Awake *$' || return 1
    # This is getVsyncPeriodFromHWC(), not the Activity's requested FPS.
    period=$(dumpsys -t 2 SurfaceFlinger --latency | head -n 1 | tr -d '\r')
    case "$period" in ''|*[!0-9]*) return 1;; esac
    read -r stamp unused < /proc/uptime
    echo "hwc $stamp $period" >> guard.txt
    test "$period" -ge 16400000 && test "$period" -le 16900000
}
guard || { echo 'test window, keyguard, process or 60 Hz mode not confirmed'; exit 2; }
echo "sf $sf" >> guard.txt
# Do not pass the run lock to Perfetto. Its own configured duration bounds
# tracing even after loss of the host or an uncatchable process termination.
perfetto --txt -c config.txt -o frames.pftrace >perfetto.log 2>&1 9>&- &
tracer=$!
stop_trace() {
    kill -TERM "$tracer" 2>/dev/null || return 0
    for n in 1 2 3; do
        kill -0 "$tracer" 2>/dev/null || break
        sleep 1
    done
    kill -KILL "$tracer" 2>/dev/null || :
    wait "$tracer" 2>/dev/null || :
}
trap stop_trace EXIT
trap 'exit 2' HUP INT TERM
sleep 2
if ! kill -0 "$tracer" 2>/dev/null; then
    tail -c 2048 perfetto.log >&2
    exit 2
fi
# /proc/uptime is CLOCK_BOOTTIME (centiseconds); this fixes the window before
# analysis and gives the trace and app several seconds of guard on both ends.
read -r uptime unused < /proc/uptime
echo "uptime $uptime" >> guard.txt
start=${uptime%.*}
while :; do
    guard || { echo 'test window, keyguard, process or 60 Hz mode changed'; exit 2; }
    read -r now unused < /proc/uptime
    [ "${now%.*}" -lt "$((start + seconds + 4))" ] || break
    kill -0 "$tracer"
    sleep 1
done
wait "$tracer"
trap - EXIT
test -s frames.pftrace
echo complete >> guard.txt
