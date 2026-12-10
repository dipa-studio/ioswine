#!/system/bin/sh
# Cold-start measurement helper, pushed by tools/coldstart/session.py and run as
# root on zeus under the phone lock. No screen input (protocol rule 00): launch,
# stop and status go through the Surface automation API / --session-stop only.
D=/data/local/tmp/ioswine
AUTO=org.ioswine.surface/.AutomationReceiver
cmd=$1; shift
# mksh arithmetic is 32-bit: elapsed times use /proc/uptime (10 ms resolution).
up_ms() { read -r up _ < /proc/uptime; echo "${up%.*}${up#*.}0"; }
session_stop() {
    apk=$(pm path org.ioswine.surface | head -n 1); apk=${apk#package:}
    "${apk%/base.apk}/lib/arm64/libioswine-storage.so" --session-stop
}
case "$cmd" in
timing-on) : > $D/debug-boot-timing && chown 0:0 $D/debug-boot-timing && chmod 600 $D/debug-boot-timing ;;
timing-off) rm -f $D/debug-boot-timing ;;
latest) ls -t $D/runs | head -1 ;;
guest) pidof ioswine-loader ;;
status) am broadcast -n "$AUTO" -a org.ioswine.surface.action.STATUS 2>&1 | grep -o 'data=.*' ;;
# Stop the running session (same path as the Stop button, restores SELinux).
stop)
    session_stop >/dev/null 2>&1
    i=0; while pidof ioswine-loader >/dev/null && [ $i -lt 30 ]; do sleep 0.5; i=$((i + 1)); done
    pidof ioswine-loader >/dev/null && echo still-running || echo stopped ;;
# launch BUNDLE OUTDIR SECS SHOT_MS...: LAUNCH broadcast, then sample screens and CPU.
launch)
    bundle=$1 out=$2 secs=$3; shift 3
    rm -rf "$out"; mkdir -p "$out"
    cmd statusbar collapse >/dev/null 2>&1
    am start -n org.ioswine.surface/android.app.NativeActivity >/dev/null 2>&1
    sleep 1.5
    # The receiver refuses a launch while the previous session is still winding down.
    i=0
    while [ $i -lt 20 ]; do
        st=$(am broadcast -n "$AUTO" -a org.ioswine.surface.action.STATUS 2>&1 | grep -o 'state=[a-z]*')
        case "$st" in state=running|state=launching|state=stopping|'') sleep 0.5; i=$((i + 1)) ;; *) break ;; esac
    done
    echo "pre $st" >> "$out/status.txt"
    a=$(date +%s%N); b_ms=$(up_ms)
    r=$(am broadcast --allow-background-activity-starts -n "$AUTO" -a org.ioswine.surface.action.LAUNCH --es bundle "$bundle" 2>&1 | grep -o 'result=.*')
    b=$(date +%s%N)
    printf 'tap_before_rt_ns=%s\ntap_after_rt_ns=%s\n' "$a" "$b" > "$out/tap.txt"
    echo "launch $r" >> "$out/status.txt"
    grep -m3 '^ *[.]offset:' /proc/timer_list > "$out/offsets.txt"
    for ms in "$@"; do
        while [ $(( $(up_ms) - b_ms )) -lt "$ms" ]; do sleep 0.05; done
        now=$(date +%s%N)
        screencap -p "$out/shot-$ms.png"
        echo "shot-$ms rt_ns=$now" >> "$out/tap.txt"
    done
    while [ $(( $(up_ms) - b_ms )) -lt $((secs * 1000)) ]; do sleep 0.2; done
    echo "end $(am broadcast -n "$AUTO" -a org.ioswine.surface.action.STATUS 2>&1 | grep -o 'data=.*')" >> "$out/status.txt"
    # Per-thread CPU (utime+stime ticks) of every guest/trustd loader and helper.
    {
        echo "cpu_sample rt_ns=$(date +%s%N) clk_tck=100"
        for p in $(pidof ioswine-loader) $(pidof helper); do
            echo "== pid=$p $(tr '\0' ' ' < /proc/$p/cmdline | cut -c1-160) uid=$(awk '/^Uid/{print $2}' /proc/$p/status) vmrss=$(awk '/^VmRSS/{print $2}' /proc/$p/status)"
            for t in /proc/$p/task/*; do
                st=$(cat $t/stat 2>/dev/null) || continue
                rest=${st#*) }
                set -- $rest
                echo "tid=${t##*/} comm=$(cat $t/comm) utime=${12} stime=${13} cpu=${37} minflt=${8} majflt=${10}"
            done
        done
    } > "$out/cpu.txt" 2>&1
    chmod 755 "$D/.cs" "$out"; chmod 644 "$out"/* ;;
*) echo usage; exit 2 ;;
esac
