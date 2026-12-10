#!/system/bin/sh
# Headless trustd start repro (root, under the phone lock). Starts the selected
# candidate's trust broker + jailed Apple trustd N times exactly like
# launch.sh's start_trustd_broker, flags starts with no listener after
# STALL_MS, SIGQUITs the stuck daemon (lsk dumps every thread) and keeps the log.
#   sh csrepro.sh N STALL_MS LOAD(0|1)
set -u
DIR=/data/local/tmp/ioswine
BB=/data/adb/ksu/bin/busybox
TRUST_DIR=$DIR/trustd
TRUST_BUNDLE=System/Library/Security/Certificates.bundle
n=${1:-20} stall_ms=${2:-4000} load=${3:-0}
digest=$(cat $DIR/classic-gpu/selected)
cand=$DIR/classic-gpu/$digest
out=$DIR/.csrepro
mkdir -p $out; chmod 700 $out
state=$DIR/trustd-state/cs-repro
loadpids=
if [ "$load" = 1 ]; then
    for i in 1 2 3 4 5 6; do ( while :; do :; done ) & loadpids="$loadpids $!"; done
fi
# mksh arithmetic is 32-bit: use /proc/uptime (10 ms resolution).
now_ms() { read -r up _ < /proc/uptime; echo "${up%.*}${up#*.}0"; }
stalls=0
i=0
while [ $i -lt $n ]; do
    i=$((i + 1))
    run=$(mktemp -d $DIR/.csr.XXXXXXXX); chmod 700 $run
    cp $cand/ioswine-loader $run/daemon-loader && chmod 0555 $run/daemon-loader
    cp $cand/tls_sites.bin $run/daemon-tls && chmod 0444 $run/daemon-tls
    cp $cand/trustd/daemon.dylib $run/daemon-kernel && chmod 0444 $run/daemon-kernel
    mkdir -p "$state/run" "$state/tmp" "$state/protected/trustd" "$state/preferences" "$state/db/home/Documents" \
        "$state/db/home/Library/Preferences" "$state/db/home/Library/Caches" "$state/db/home/Library/SharedResources" \
        "$state/db/home/Library/Application Support"
    chmod 0700 $state; chown -R 282:282 $state; rm -f $state/run/bridge.sock
    d=$run/daemon
    mkdir -p "$d/private/var" "$d/sysroot" "$d/dsc" "$d/proc/self/fd" "$d/dev" "$d/usr/libexec" "$d/$TRUST_BUNDLE"
    : > "$d/proc/self/maps"; : > "$d/proc/self/smaps"
    for dev in null zero random urandom; do : > "$d/dev/$dev"; done
    : > "$d/loader"; : > "$d/kernel"; : > "$d/tls"; : > "$d/usr/libexec/trustd"
    ln -s private/var "$d/var"; ln -s var/tmp "$d/tmp"
    chmod 0555 "$d/private" "$d/dev" "$d/proc/self" "$d/proc" "$d/usr/libexec" "$d/usr" \
        "$d/System/Library/Security" "$d/System/Library" "$d/System" "$d"
    sleep 1000 & app=$!
    t0=$(now_ms)
    /system/bin/unshare -m /system/bin/sh -c '
        set -eu
        bb=$1; run=$2; state=$3; sysroot=$4; dsc=$5; tdir=$6; tbundle=$7; app_pid=$8; broker=$9
        "$bb" mount -n --make-rprivate /
        robind() { "$bb" mount -n -o bind "$1" "$2" && "$bb" mount -n -o remount,bind,ro,nosuid "$1" "$2"; }
        d="$run/daemon"
        "$bb" mount -n -o bind "$state" "$d/private/var"
        "$bb" mount -n -o remount,bind,rw,nosuid,nodev,noexec "$state" "$d/private/var"
        for dev in null zero random urandom; do robind "/dev/$dev" "$d/dev/$dev"; done
        robind "$sysroot" "$d/sysroot"; robind "$dsc" "$d/dsc"
        robind "$run/daemon-loader" "$d/loader"; robind "$run/daemon-tls" "$d/tls"; robind "$run/daemon-kernel" "$d/kernel"
        robind "$tdir/usr/libexec/trustd" "$d/usr/libexec/trustd"
        robind "$tdir/$tbundle" "$d/$tbundle"
        if [ -d "$d/sysroot/$tbundle" ]; then robind "$tdir/$tbundle" "$d/sysroot/$tbundle"; fi
        cd "$run"
        exec env -i HOME=/var/db/home CFFIXED_USER_HOME=/var/db/home TMPDIR=/var/tmp/ \
            IOSWINE_DSC=/dsc/dyld_shared_cache_arm64e IOSWINE_LSK=/kernel IOSWINE_TLS=/tls \
            IOSWINE_SYSROOT=/sysroot IOSWINE_IOKIT=1 IOSWINE_TRUST_LAUNCH=declare \
            IOSWINE_TRUST_BRIDGE_SOCK=/var/run/bridge.sock \
            "$broker" --app-uid 0 --app-pid "$app_pid" --app-sock app.sock \
            --daemon-uid 282 --daemon-sock daemon/var/run/bridge.sock \
            --daemon-root daemon --ready-file ready --daemon-start-ms 60000 \
            --spawn-daemon /loader /usr/libexec/trustd
    ' _ "$BB" "$run" "$state" "$DIR/root" "$DIR/dsc" "$TRUST_DIR" "$TRUST_BUNDLE" "$app" "$cand/android/trust-broker" \
        </dev/null >$run/trustd.log 2>&1 & broker=$!
    ok=0
    while :; do
        if grep -q 'listening after' $run/trustd.log 2>/dev/null; then ok=1; break; fi
        [ $(( $(now_ms) - t0 )) -ge "$stall_ms" ] && break
        kill -0 $broker 2>/dev/null || break
        sleep 0.05
    done
    dp=$(grep -o 'daemon pid=[0-9]*' $run/trustd.log | head -1 | cut -d= -f2)
    if [ "$ok" = 1 ]; then
        echo "iter $i ok $(grep -o 'listening after [0-9]* ms' $run/trustd.log)"
    else
        stalls=$((stalls + 1))
        echo "iter $i STALL daemon=$dp"
        if [ -n "$dp" ]; then
            for t in /proc/$dp/task/*; do echo "task ${t##*/} $(cat $t/comm) $(cat $t/wchan) $(cut -d' ' -f3 $t/stat)"; done >> $run/trustd.log
            kill -QUIT $dp; sleep 1.5
        fi
        cp $run/trustd.log $out/stall-$i.log
    fi
    kill -TERM $broker 2>/dev/null; sleep 0.3; kill -KILL $broker 2>/dev/null
    kill $app 2>/dev/null
    wait $broker 2>/dev/null
    [ "$ok" = 1 ] || cp $run/trustd.log $out/stall-$i.log
    [ $i -le 2 ] && cp $run/trustd.log $out/ok-$i.log
    find $run -type d -exec chmod u+w {} + 2>/dev/null; rm -rf $run
done
[ -z "$loadpids" ] || kill $loadpids
echo "done n=$n stalls=$stalls"
