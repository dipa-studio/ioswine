#!/system/bin/sh
# Device-side hygiene helper for tools/overnight/hunt.py. Only touches /data/local/tmp/ioswine/.ovn
# (plus the .ovn-* files hunt.py pushes next to it). Never touches home/* originals.
#
#   sh ovn.sh install              move pushed .ovn-* files into $base
#   sh ovn.sh status <digest>      battery/temp/free space/leftovers/apps/homes as key=value lines
#   sh ovn.sh kill                 kill leftover processes belonging to $base runs
#   sh ovn.sh clean                kill + remove stage dirs, packs and stale job files
#   sh ovn.sh pack <label>         tar $base/out/<label>-* into $base/pk-<label>.tgz
#   sh ovn.sh drop <label>         remove a label's outputs and pack
#   sh ovn.sh dropphome <name>     remove a persistent relaunch home
#   sh ovn.sh teardown             kill + remove $base entirely
set -u
top=/data/local/tmp/ioswine
base=$top/.ovn
safe() { case "$1" in *[!A-Za-z0-9_-]*|'') echo "bad name: $1"; exit 2 ;; esac; }

# PIDs of processes that belong to $base runs: cmdline/cwd/root/HOME pointing into $base, plus
# stale run.sh wrappers. A handful of bulk greps (no per-process forks: /proc has ~1500 entries and
# forking per entry took 12-17 s for status and 97 s for teardown). ovn.sh itself and its callers
# (su / sh -c wrappers whose cmdline mentions ovn.sh) are excluded.
ovn_pids() {
  excl=" $$ $(grep -la 'ovn\.sh' /proc/[0-9]*/cmdline 2>/dev/null | cut -d/ -f3 | tr '\n' ' ') "
  {
    grep -la -e "$base/" -e "$top/.ovn-job-" -e "cd $base " /proc/[0-9]*/cmdline 2>/dev/null | cut -d/ -f3
    grep -la "HOME=$base/" /proc/[0-9]*/environ 2>/dev/null | cut -d/ -f3
    ls -l /proc/[0-9]*/cwd /proc/[0-9]*/root 2>/dev/null | grep -e " -> $base/" -e " -> $base\$" |
      sed -n 's#.*/proc/\([0-9][0-9]*\)/[a-z]* -> .*#\1#p'
  } | sort -u | while read -r pid; do
    case "$excl" in *" $pid "*) continue ;; esac
    # exited/zombie (e.g. this function's own greps) have no cmdline any more
    c=$(tr '\0' ' ' 2>/dev/null < "/proc/$pid/cmdline")
    case "$c" in ''|*ovn.sh*) continue ;; esac  # this script's own subshells have its cmdline
    echo "$pid"
  done
}

killall_ovn() {
  for pid in $(ovn_pids); do
    echo "killed pid=$pid cmd=$(tr '\0' ' ' 2>/dev/null < "/proc/$pid/cmdline" | cut -c1-100)" 2>/dev/null
    kill -9 "$pid" 2>/dev/null
  done
}

cmd=${1:-}
case "$cmd" in
install)
  mkdir -p "$base/out" "$base/phome"
  for n in run.sh ovn.sh hostpresent relay lsk.dylib metal-helper; do
    [ -f "$top/.ovn-$n" ] && mv -f "$top/.ovn-$n" "$base/$n"
  done
  chmod 755 "$base" "$base/out" "$base/run.sh" "$base/ovn.sh" "$base/hostpresent" "$base/relay" 2>/dev/null
  [ -f "$base/lsk.dylib" ] && chmod 444 "$base/lsk.dylib"
  [ -f "$base/metal-helper" ] && chmod 555 "$base/metal-helper"
  ls "$base"
  ;;
status)
  dg=${2:-}
  ps=/sys/class/power_supply/battery
  echo "capacity=$(cat $ps/capacity 2>/dev/null)"
  echo "bstatus=$(cat $ps/status 2>/dev/null)"
  echo "temp=$(cat $ps/temp 2>/dev/null)"
  set -- $(df -k $top 2>/dev/null | tail -n 1) ; echo "free_kb=${4:-0}"
  echo "leftovers=$(ovn_pids | wc -l | tr -d ' ')"
  s=0; for d in "$base"/*/; do [ -d "$d" ] || continue; case "${d%/}" in */out|*/phome) ;; *) s=$((s+1)) ;; esac; done
  echo "stages=$s"
  if [ -n "$dg" ] && [ -x "$top/classic-gpu/$dg/ioswine-loader" ]; then echo "cand=1"; else echo "cand=0"; fi
  a=; for d in "$top"/*.app; do [ -d "$d" ] && a="$a ${d##*/}"; done; echo "apps=$a"
  h=; for d in "$top"/home/*; do [ -d "$d" ] && h="$h ${d##*/}"; done; echo "homes=$h"
  ;;
kill)
  killall_ovn
  ;;
clean)
  killall_ovn
  for d in "$base"/*/; do
    [ -d "$d" ] || continue
    case "${d%/}" in */out|*/phome) ;; *) echo "removed stage ${d%/}"; rm -rf "${d%/}" ;; esac
  done
  rm -f "$base"/pk-*.tgz "$top"/.ovn-job-*.sh
  ;;
pack)
  safe "${2:-}"
  cd "$base/out" || exit 1
  ls "$2"-* >/dev/null 2>&1 || : > "$2-empty.txt"
  tar -czf "$base/pk-$2.tgz" "$2"-* && chmod 644 "$base/pk-$2.tgz"
  ;;
drop)
  safe "${2:-}"
  rm -rf "$base/out/$2"-* "$base/pk-$2.tgz"
  ;;
dropphome)
  safe "${2:-}"
  rm -rf "$base/phome/$2"
  ;;
teardown)
  killall_ovn
  rm -rf "$base" "$top"/.ovn-job-*.sh "$top"/.ovn-run.sh "$top"/.ovn-ovn.sh "$top"/.ovn-hostpresent "$top"/.ovn-relay "$top"/.ovn-lsk.dylib "$top"/.ovn-metal-helper
  echo "teardown ok"
  ;;
*)
  sed -n '2,13p' "$0"; exit 2 ;;
esac
