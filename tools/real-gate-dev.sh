#!/system/bin/sh
# Passive device-side reads for tools/real-gate.py. Pushed to /data/local/tmp/ioswine/.rgate/rg.sh.
# No input events of any kind (swarm-phone-protocol rule 00): launch/stop go through tools/surface-ui.py.
#
#   sh rg.sh probe [log [pid]]  "probe t=<uptime> alive=<0|1> pid= lines= frames= mono=<CLOCK_MONOTONIC ns>"
#                            (frames = out=new lines in runs/<log>; mono aligns IWC1 latch_ns with the uptime axis)
#   sh rg.sh kg              focus, keyguard and wakefulness lines
#   sh rg.sh top             Surface view hierarchy (dumpsys activity top) for the SurfaceView rect
#   sh rg.sh who             guest pids with elapsed time and command line
#   sh rg.sh runs            newest run log names
#   sh rg.sh selected        classic-gpu/selected digest
set -u
top=/data/local/tmp/ioswine
num() { case "$1" in *[!0-9]*|'') echo "bad number: $1"; exit 2 ;; esac; }
safe() { case "$1" in *[!A-Za-z0-9_.-]*|''|.*) echo "bad name: $1"; exit 2 ;; esac; }

guest_pids() {
  for p in $(pidof ioswine-loader 2>/dev/null); do
    c=$(tr '\0' ' ' < "/proc/$p/cmdline" 2>/dev/null)
    case "$c" in ''|*WebKitHelper*|*/usr/libexec/trustd*) ;; *) echo "$p" ;; esac
  done
}

case "${1:-}" in
probe)
  t=$(cut -d' ' -f1 /proc/uptime)
  p=$(guest_pids | head -n 1)
  # a guest that renamed its process is invisible to pidof: the launcher's STATUS pid is passed as $3
  if [ -z "$p" ] && [ -n "${3:-}" ] && [ "$3" != 0 ] && [ -d "/proc/$3" ]; then num "$3"; p=$3; fi
  a=0; [ -n "$p" ] && a=1
  l=0; f=0
  if [ -n "${2:-}" ] && [ "$2" != - ]; then
    safe "$2"
    if [ -f "$top/runs/$2" ]; then
      l=$(wc -l < "$top/runs/$2" | tr -d ' ')
      f=$(grep -ac 'out=new' "$top/runs/$2")
    fi
  fi
  m=$(sed -n 's/^now at \([0-9]*\) nsecs$/\1/p;4q' /proc/timer_list 2>/dev/null)
  echo "probe t=$t alive=$a pid=${p:-0} lines=$l frames=$f mono=${m:-0}" ;;
kg)
  echo "focus: $(dumpsys window 2>/dev/null | grep -m 1 mCurrentFocus)"
  dumpsys window 2>/dev/null | grep -E -m 6 'mDreamingLockscreen|mShowingLockscreen|isKeyguardShowing|mKeyguardShowing|KeyguardShowing'
  dumpsys activity activities 2>/dev/null | grep -E -m 2 'mKeyguardShowing|keyguardShowing'
  dumpsys power 2>/dev/null | grep -E -m 2 'mWakefulness='
  echo "uptime: $(cut -d' ' -f1 /proc/uptime)" ;;
top) dumpsys activity top 2>/dev/null | sed -n '/ACTIVITY org.ioswine.surface/,$p' | sed -n '/View Hierarchy:/,$p' | head -n 400 ;;
who)
  for p in $(guest_pids); do
    echo "pid=$p etime=$(ps -o etime= -p "$p" 2>/dev/null | tr -d ' ') cmd=$(tr '\0' ' ' < "/proc/$p/cmdline" | cut -c1-200)"
  done ;;
runs) ls -t "$top/runs" 2>/dev/null | head -n 12 ;;
selected) cat "$top/classic-gpu/selected" 2>/dev/null || echo none ;;
*) sed -n '2,12p' "$0"; exit 2 ;;
esac
