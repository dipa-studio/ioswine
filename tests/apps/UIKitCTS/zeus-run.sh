#!/system/bin/sh
# UIKitCTS device runner (headless, readback compositing). Pushed by run-zeus.sh.
# usage: sh zeus-run.sh <candidate-digest> <lsk-path|-> <app-dir> <screen|-> <only|-> <dwell>
# The guest prints "UIKITCTS ..." lines; this loop turns touch/text/haptics/shot
# requests into hostpresent control commands and frame captures.
set -eu
cand=/data/local/tmp/ioswine/classic-gpu/$1; lsk=$2; app=$3; screen=$4; only=$5; dwell=$6
[ "$lsk" = - ] && lsk="$cand/libsystem_kernel.dylib"
[ "$screen" = - ] && screen=
[ "$only" = - ] && only=
base=/data/local/tmp/ioswine/.uikitcts
stage=$base/stage
r=$base/r
out=$base/out
rm -rf "$stage" "$r"; mkdir -p "$stage/root/System/Library/Extensions" "$out" "$r/ctrl"
for p in /data/local/tmp/ioswine/root/*; do bn=${p##*/}; [ "$bn" = System ] || ln -s "$p" "$stage/root/$bn"; done
mkdir -p "$stage/root/System/Library"
for p in /data/local/tmp/ioswine/root/System/*; do bn=${p##*/}; [ "$bn" = Library ] || ln -s "$p" "$stage/root/System/$bn"; done
for p in /data/local/tmp/ioswine/root/System/Library/*; do bn=${p##*/}; [ "$bn" = Extensions ] || ln -s "$p" "$stage/root/System/Library/$bn"; done
cp -a "$cand/System/Library/Extensions/IOSwineMetal.bundle" "$stage/root/System/Library/Extensions/"
mkdir -p "$r/home/tmp" "$r/home/Documents" "$r/home/Library/Preferences" "$r/home/Library/Caches" "$r/home/Library/SharedResources"
exe=$app/$(sed -n 's:.*<key>CFBundleExecutable</key><string>\([^<]*\)</string>.*:\1:p' "$app/Info.plist")
hp=$base/hostpresent; relay=$base/relay
HOSTPRESENT_TEXT=1 "$hp" --dir "$r/ctrl" --socket "uikitcts-$$" --haptic-log "$r/haptics.txt" >"$r/hp.log" 2>&1 & hpp=$!
IOSWINE_VULKAN_HAL="$cand/android/turnip.so" IOSWINE_METAL_PROFILE=1 "$cand/android/metal-helper" "$r/real-iwm.sock" >"$r/mh.log" 2>&1 & mhp=$!
i=0; while [ ! -S "$r/real-iwm.sock" ] && [ $i -lt 60 ]; do i=$((i+1)); sleep 0.05; done
"$relay" "$r/iwm.sock" "$r/real-iwm.sock" "$r/latest.ppm" >"$r/relay.log" 2>&1 & rlp=$!
i=0; while { [ ! -S "$r/iwm.sock" ] || [ ! -p "$r/ctrl/hostpresent.ctl" ]; } && [ $i -lt 60 ]; do i=$((i+1)); sleep 0.05; done
scr=${screen:-1080x2400@3}
scale=${scr##*@}
env HOME="$r/home" CFFIXED_USER_HOME="$r/home" TMPDIR="$r/home/tmp/" \
    IPHONE_SHARED_RESOURCES_DIRECTORY="$r/home/Library/SharedResources" \
    IOSWINE_SYSROOT="$stage/root" IOSWINE_DSC=/data/local/tmp/ioswine/dsc/dyld_shared_cache_arm64e \
    IOSWINE_TLS="$cand/tls_sites.bin" IOSWINE_LSK="$lsk" \
    IOSWINE_FAKEBOARD=1 IOSWINE_IOKIT=1 IOSWINE_RENDERS_LOCALLY=1 IOSWINE_SWIFT_CACHE=1 \
    IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=readback IOSWINE_METAL_PLUGIN=1 IOSWINE_METAL_SCANOUT=0 \
    IOSWINE_METAL_HELPER_SOCK="$r/iwm.sock" IOSWINE_SURFACE_SOCKET="uikitcts-$$" \
    IOSWINE_TOUCH=1 IOSWINE_TOUCH_DIRECT=1 IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_NO_ANIM=0 \
    ${screen:+IOSWINE_SCREEN=$screen} IOSWINE_SNAPSHOT_SCALE="$scale" ${EXTRA_ENV:-} \
    UIKITCTS_DWELL="$dwell" ${only:+UIKITCTS_ONLY=$only} UIKITCTS_SELFSHOT=1 \
    FEATUREFLAGS_DISABLED=SwiftUI/Solarium:UIKit/keyboard_oop FEATUREFLAGS_ENABLED=UIKit/UIPreferences \
    PTHREAD_MUTEX_USE_ULOCK=1 \
    "$cand/ioswine-loader" "$exe" -_UIRemoteKeyboardsEnabled NO >"$r/guest.log" 2>&1 & gpid=$!
ctl="$r/ctrl/hostpresent.ctl"
done_n=0; shots=0; t0=$(cut -d' ' -f1 /proc/uptime); finished=0
while kill -0 "$gpid" 2>/dev/null; do
    now=$(cut -d' ' -f1 /proc/uptime)
    if awk -v a="$now" -v b="$t0" 'BEGIN{exit !(a-b>420)}'; then echo "timeout" >> "$r/timeline.txt"; break; fi
    grep -aE '^UIKITCTS (touch|text|shot|haptics|done)' "$r/guest.log" 2>/dev/null | tail -n +$((done_n+1)) > "$r/new.txt" || true
    while IFS= read -r line; do
        done_n=$((done_n+1))
        echo "$(cut -d' ' -f1 /proc/uptime) $line" >> "$r/timeline.txt"
        set -- $line
        case "$2" in
            touch)
                if [ "$3" = tap ]; then
                    awk -v s="$scale" -v x="$4" -v y="$5" 'BEGIN{printf "tap %.1f %.1f\n", x*s, y*s}' > "$ctl"
                else
                    awk -v s="$scale" -v a="$4" -v b="$5" -v c="$6" -v d="$7" -v m="$8" 'BEGIN{printf "swipe %.1f %.1f %.1f %.1f %d\n", a*s, b*s, c*s, d*s, m}' > "$ctl"
                fi ;;
            text) printf 'text commit %s\n' "$3" > "$ctl" ;;
            haptics) printf 'haptics %s\n' "$r/haptics.txt" > "$ctl" ;;
            shot)
                sleep 0.25
                shots=$((shots+1)); n=$(printf '%02d' "$shots")
                [ -s "$r/latest.ppm" ] && gzip -c "$r/latest.ppm" > "$out/$n-$3.ppm.gz" || echo "noframe $3" >> "$r/timeline.txt" ;;
            done) finished=1 ;;
        esac
    done < "$r/new.txt"
    [ $finished = 1 ] && { sleep 1; break; }
    sleep 0.15
done
alive=0; kill -0 "$gpid" 2>/dev/null && alive=1
kill -9 "$gpid" "$rlp" "$mhp" "$hpp" 2>/dev/null || true
wait "$gpid" "$rlp" "$mhp" "$hpp" 2>/dev/null || true
for f in guest.log mh.log hp.log relay.log timeline.txt haptics.txt; do cp "$r/$f" "$out/$f" 2>/dev/null || true; done
mkdir -p "$out/selfshot"; cp "$r/home/Documents/"*.png "$out/selfshot/" 2>/dev/null || true
echo "=== uikitcts alive=$alive finished=$finished crash=$(grep -ac 'lsk CRASH' "$r/guest.log") shots=$(ls "$out" | grep -c ppm.gz) dec=$(grep -ac 'ca-layers\] declined' "$r/guest.log") ==="
rm -rf "$stage" "$r"
