#!/system/bin/sh
# Overnight bug-hunt runner (adapted from build/092-rc0/zeus-run.sh). Runs ONE app on zeus with
# hostpresent + metal-helper + ppm relay + trust-broker, replays actions, copies logs and
# screenshots to $base/out and always removes its stage dir.
#
# usage: sh run.sh @<jobfile>
#   jobfile (sourced) sets DIGEST LSK LABEL EXE HOME_SRC WAITRE [PHOME MH EXTRA_ENV] and
#   `set -- <actions...>`.
# legacy: sh run.sh <digest> <lsk|-> <label> <exe> <home|-> <waitre|-> <actions...>
# actions: tap:X:Y  swipe:X1:Y1:X2:Y2:MS  sleep:S  shot:NAME   (1440x3200 presenter space)
# PHOME=<name>: use persistent home $base/phome/<name> (seeded from HOME_SRC on first use,
#               moved back after the run) for relaunch/persistence scenarios.
set -eu
base=/data/local/tmp/ioswine/.ovn
job=
if [ "${1#@}" != "$1" ]; then
  job=${1#@}; shift
  PHOME=; MH=; EXTRA_ENV=
  . "$job"
else
  DIGEST=$1; LSK=$2; LABEL=$3; EXE=$4; HOME_SRC=$5; WAITRE=$6; shift 6
  PHOME=${PHOME:-}; MH=${MH:-}; EXTRA_ENV=${EXTRA_ENV:-}
fi
case "$LABEL" in *[!A-Za-z0-9_-]*|'') echo "bad label"; exit 2 ;; esac
cand=/data/local/tmp/ioswine/classic-gpu/$DIGEST; lsk=$LSK; label=$LABEL; exe=$EXE; home=$HOME_SRC; waitre=$WAITRE
[ "$lsk" = - ] && lsk="$cand/libsystem_kernel.dylib"
[ -n "$MH" ] || MH="$cand/android/metal-helper"
export EXTRA_ENV
stage=$base/$label
bb=/data/adb/ksu/bin/busybox
tdir=/data/local/tmp/ioswine/trust-081
r="$stage/r"
gpid=; bpid=; rlp=; mhp=; hpp=; done_=0; gf=0; mhf=0
mark() {
  up=$(cut -d' ' -f1 /proc/uptime)
  acc=$(grep -ac 'ca-layers\] accepted' "$r/guest.log" 2>/dev/null || true)
  ln=$(wc -l < "$r/guest.log" 2>/dev/null || echo 0)
  al=0; [ -n "$gpid" ] && kill -0 "$gpid" 2>/dev/null && al=1
  # frame counters: the guest logs "accepted frame=N" only sparsely, metal-helper logs
  # "IWM2 layer frame=N" / "[iwm-prof] frame=N" per frame; keep the highest N seen so far
  f=$(grep -ao 'ca-layers\] accepted frame=[0-9]*' "$r/guest.log" 2>/dev/null | tail -n 1); f=${f##*=}
  [ -n "$f" ] && gf=$f
  f=$(tail -n 60 "$r/mh.log" 2>/dev/null | grep -aoE '^(IWM2 layer|\[iwm-prof\]) frame=[0-9]+' | tail -n 1); f=${f##*=}
  [ -n "$f" ] && mhf=$f
  echo "$up $1 acc=${acc:-0} lines=$ln alive=$al gf=$gf mhf=$mhf" >> "$r/timeline.txt"
  # app image mappings (for symbolicating crashes in images without TLVs); keep the last live snapshot
  if [ "$al" = 1 ] && grep -a '\.app/' "/proc/$gpid/maps" > "$r/maps.tmp" 2>/dev/null && [ -s "$r/maps.tmp" ]; then
    mv -f "$r/maps.tmp" "$r/maps.txt"
  fi
}
finish() {
  [ "$done_" = 1 ] && return 0; done_=1
  set +e
  [ -d "$r" ] || { rm -rf "$stage"; [ -n "$job" ] && rm -f "$job"; return 0; }
  [ -n "$gpid" ] && ss -tnp 2>/dev/null | grep "pid=$gpid," > "$r/sockets.txt"
  alive=0; [ -n "$gpid" ] && kill -0 "$gpid" 2>/dev/null && alive=1
  mark end
  for p in $gpid $bpid $rlp $mhp $hpp; do kill -9 "$p" 2>/dev/null; done
  for p in $gpid $bpid $rlp $mhp $hpp; do wait "$p" 2>/dev/null; done
  if [ -n "$PHOME" ] && [ -d "$r/home" ]; then
    rm -rf "$base/phome/$PHOME"; mkdir -p "$base/phome"; mv "$r/home" "$base/phome/$PHOME"
  fi
  for f in guest.log mh.log trustd.log sockets.txt timeline.txt hp.log relay.log maps.txt; do
    cp "$r/$f" "$base/out/$label-$f" 2>/dev/null
  done
  echo "=== $label alive=$alive crash=$(grep -ac 'lsk CRASH' "$r/guest.log") acc=$(grep -ac 'ca-layers\] accepted' "$r/guest.log") dec=$(grep -ac 'ca-layers\] declined' "$r/guest.log") ==="
  rm -rf "$stage"
  [ -n "$job" ] && rm -f "$job"
  return 0
}
trap 'finish' EXIT
trap 'finish; exit 130' INT TERM HUP

rm -rf "$stage"; mkdir -p "$stage/root/System/Library/Extensions" "$base/out"
for p in /data/local/tmp/ioswine/root/*; do bn=${p##*/}; [ "$bn" = System ] || ln -s "$p" "$stage/root/$bn"; done
mkdir -p "$stage/root/System/Library"
for p in /data/local/tmp/ioswine/root/System/*; do bn=${p##*/}; [ "$bn" = Library ] || ln -s "$p" "$stage/root/System/$bn"; done
for p in /data/local/tmp/ioswine/root/System/Library/*; do bn=${p##*/}; [ "$bn" = Extensions ] || ln -s "$p" "$stage/root/System/Library/$bn"; done
cp -a "$cand/System/Library/Extensions/IOSwineMetal.bundle" "$stage/root/System/Library/Extensions/"
mkdir -p "$r/ctrl" "$r/tstate/run" "$r/tstate/tmp" "$r/tstate/protected/trustd" "$r/tstate/preferences" \
  "$r/tstate/db/home/Documents" "$r/tstate/db/home/Library/Preferences" "$r/tstate/db/home/Library/Caches" \
  "$r/tstate/db/home/Library/Application Support" "$r/tstate/db/home/Library/SharedResources"
: > "$r/timeline.txt"
if [ -n "$PHOME" ] && [ -d "$base/phome/$PHOME" ]; then
  mv "$base/phome/$PHOME" "$r/home"
elif [ "$home" != - ] && [ -d "$home" ]; then
  cp -a "$home" "$r/home"
fi
mkdir -p "$r/home/tmp" "$r/home/Documents" "$r/home/Library/Preferences" "$r/home/Library/Caches" "$r/home/Library/SharedResources"
chown -R 282:282 "$r/tstate"; chmod 755 "$base" "$stage" "$r"; chmod 700 "$r/tstate"
d="$r/daemon"
mkdir -p "$d/private/var" "$d/sysroot" "$d/dsc" "$d/proc/self/fd" "$d/dev" "$d/usr/libexec" "$d/System/Library/Security/Certificates.bundle"
chmod 755 "$d" "$d/private" "$d/dev" "$d/proc" "$d/proc/self" "$d/usr" "$d/usr/libexec" "$d/System" "$d/System/Library" "$d/System/Library/Security"
for n in maps smaps; do : > "$d/proc/self/$n"; done
for dev in null zero random urandom; do : > "$d/dev/$dev"; done
ln -s private/var "$d/var"; ln -s var/tmp "$d/tmp"
: > "$d/loader"; : > "$d/tls"; : > "$d/kernel"; : > "$d/usr/libexec/trustd"
chmod 555 "$d/loader" "$d/usr/libexec/trustd"; chmod 444 "$d/tls" "$d/kernel"
cp "$cand/ioswine-loader" "$r/dl"; chmod 555 "$r/dl"; cp "$cand/tls_sites.bin" "$r/dt"; cp "$cand/trustd/daemon.dylib" "$r/dk"; chmod 444 "$r/dt" "$r/dk"
hp=$base/hostpresent; relay=$base/relay
"$hp" --dir "$r/ctrl" --socket "ovn-$label-$$" >"$r/hp.log" 2>&1 & hpp=$!
IOSWINE_VULKAN_HAL="$cand/android/turnip.so" IOSWINE_METAL_PROFILE=1 "$MH" "$r/real-iwm.sock" >"$r/mh.log" 2>&1 & mhp=$!
i=0; while [ ! -S "$r/real-iwm.sock" ] && [ $i -lt 60 ]; do i=$((i+1)); sleep 0.05; done
"$relay" "$r/iwm.sock" "$r/real-iwm.sock" "$r/latest.ppm" >"$r/relay.log" 2>&1 & rlp=$!
i=0; while { [ ! -S "$r/iwm.sock" ] || [ ! -p "$r/ctrl/hostpresent.ctl" ]; } && [ $i -lt 60 ]; do i=$((i+1)); sleep 0.05; done
/system/bin/sh -c '
  r=$1; cand=$2; stage=$3; label=$4; exe=$5; ppid=$6; lsk=$7
  while [ ! -f "$r/go" ]; do sleep 0.05; done
  exec env HOME="$r/home" CFFIXED_USER_HOME="$r/home" TMPDIR="$r/home/tmp/" \
    IPHONE_SHARED_RESOURCES_DIRECTORY="$r/home/Library/SharedResources" \
    IOSWINE_SYSROOT="$stage/root" IOSWINE_DSC=/data/local/tmp/ioswine/dsc/dyld_shared_cache_arm64e \
    IOSWINE_TLS="$cand/tls_sites.bin" IOSWINE_LSK="$lsk" IOSWINE_TRUST_SOCK="$r/app.sock" \
    IOSWINE_FAKEBOARD=1 IOSWINE_IOKIT=1 IOSWINE_RENDERS_LOCALLY=1 IOSWINE_SWIFT_CACHE=1 \
    IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=readback IOSWINE_METAL_PLUGIN=1 IOSWINE_METAL_SCANOUT=0 \
    IOSWINE_METAL_HELPER_SOCK="$r/iwm.sock" IOSWINE_SURFACE_SOCKET="ovn-$label-$ppid" \
    IOSWINE_TOUCH=1 IOSWINE_TOUCH_DIRECT=1 IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_NO_ANIM=0 \
    IOSWINE_SCREEN=1080x2400@3 IOSWINE_SNAPSHOT_SCALE=3 $EXTRA_ENV \
    FEATUREFLAGS_DISABLED=SwiftUI/Solarium:UIKit/keyboard_oop FEATUREFLAGS_ENABLED=UIKit/UIPreferences \
    PTHREAD_MUTEX_USE_ULOCK=1 \
    "$cand/ioswine-loader" "$exe" -_UIRemoteKeyboardsEnabled NO
' _ "$r" "$cand" "$stage" "$label" "$exe" "$$" "$lsk" >"$r/guest.log" 2>&1 </dev/null & gpid=$!
/system/bin/unshare -m /system/bin/sh -c '
  set -eu
  bb=$1; r=$2; d=$3; cand=$4; tdir=$5; gpid=$6
  "$bb" mount -n --make-rprivate /
  robind() { "$bb" mount -n -o bind "$1" "$2" && "$bb" mount -n -o remount,bind,ro,nosuid "$1" "$2"; }
  "$bb" mount -n -o bind "$r/tstate" "$d/private/var"
  "$bb" mount -n -o remount,bind,rw,nosuid,nodev,noexec "$r/tstate" "$d/private/var"
  for dev in null zero random urandom; do robind "/dev/$dev" "$d/dev/$dev"; done
  robind /data/local/tmp/ioswine/root "$d/sysroot"; robind /data/local/tmp/ioswine/dsc "$d/dsc"
  robind "$r/dl" "$d/loader"; robind "$r/dt" "$d/tls"; robind "$r/dk" "$d/kernel"
  robind "$tdir/usr/libexec/trustd" "$d/usr/libexec/trustd"
  robind "$tdir/System/Library/Security/Certificates.bundle" "$d/System/Library/Security/Certificates.bundle"
  cd "$r"
  exec env -i HOME=/var/db/home CFFIXED_USER_HOME=/var/db/home TMPDIR=/var/tmp/ \
    IOSWINE_DSC=/dsc/dyld_shared_cache_arm64e IOSWINE_LSK=/kernel IOSWINE_TLS=/tls \
    IOSWINE_SYSROOT=/sysroot IOSWINE_IOKIT=1 IOSWINE_TRUST_LAUNCH=declare IOSWINE_TRUST_BRIDGE_SOCK=/var/run/bridge.sock \
    "$cand/android/trust-broker" --app-uid 0 --app-pid "$gpid" --app-sock app.sock \
    --daemon-uid 282 --daemon-sock daemon/var/run/bridge.sock --daemon-root daemon \
    --ready-file ready --spawn-daemon /loader /usr/libexec/trustd
' _ "$bb" "$r" "$d" "$cand" "$tdir" "$gpid" >"$r/trustd.log" 2>&1 </dev/null & bpid=$!
i=0; while [ ! -f "$r/ready" ] && [ $i -lt 80 ]; do sleep 0.1; i=$((i+1)); done
: > "$r/go"
mark go
if [ "$waitre" != - ]; then
  i=0; while [ $i -lt 40 ]; do grep -qE "$waitre" "$r/guest.log" 2>/dev/null && break; kill -0 "$gpid" 2>/dev/null || break; sleep 0.5; i=$((i+1)); done
  sleep 2
  mark waited
fi
ctl() { timeout 2 sh -c 'printf "%s\n" "$1" > "$2"' _ "$1" "$r/ctrl/hostpresent.ctl" || echo "ctl-timeout $1" >> "$r/timeline.txt"; }
for a in "$@"; do
  case "$a" in
    tap:*) IFS=: read -r _ x y <<A
$a
A
      ctl "tap $x $y" ;;
    swipe:*) IFS=: read -r _ x1 y1 x2 y2 ms <<A
$a
A
      ctl "swipe $x1 $y1 $x2 $y2 $ms" ;;
    sleep:*) sleep "${a#sleep:}" ;;
    shot:*) if [ -s "$r/latest.ppm" ]; then gzip -c "$r/latest.ppm" > "$base/out/$label-${a#shot:}.ppm.gz" || true; fi ;;
  esac
  mark "$a"
done
finish
