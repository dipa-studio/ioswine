#!/bin/bash
# Host QEMU, CA layer mode with readback through metal-helper-host: every
# accepted frame is written as a 3x downsampled PPM, so a present/dismiss
# animation can be checked frame by frame without the phone.
#
#   tests/apps/ModalProbe/qemu-layers.sh OUT [action...]
#   actions: 'wait S' | 'tap X Y' (hostpresent surface pixels, 1440x3200) | other ctl lines
#   APP=<bundle or executable> (default: build/tests/apps/ModalProbe.app/ModalProbe)
#   HELPER=<metal-helper-host> (default: build/metal-helper-host, else the main checkout's)
#   ANIMTRACE=0 disables the IOSWINE_ANIM_TRACE=1 [anim-trace] lines; XENV adds guest env.
#
# Output: OUT/rb/f*.ppm (frames), OUT/q.log (guest log), OUT/contact.png.
# Example (ModalProbe: sheet open, dismiss, full screen open, dismiss):
#   tests/apps/ModalProbe/qemu-layers.sh build/modal-run 'wait 30' 'tap 720 800' 'wait 10' \
#     'tap 720 1600' 'wait 10' 'tap 720 2400' 'wait 10' 'tap 720 1600' 'wait 8'
set -u
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
cd "$REPO"
OUT=${1:?outdir}; shift
mkdir -p "$OUT/rb"; OUT=$(cd "$OUT" && pwd)
D=/data/local/tmp/ioswine
QID=${QID:-mla}
helper_bin=${HELPER:-$REPO/build/metal-helper-host}
if [ ! -x "$helper_bin" ]; then
    common=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")
    helper_bin=$common/build/metal-helper-host
fi
mkdir -p /tmp/opencode
sockdir=$(mktemp -d /tmp/opencode/mla-XXXXXX)
sock=$sockdir/m.sock
"$helper_bin" "$sock" > "$OUT/helper.log" 2>&1 & helper=$!
for _ in $(seq 1 100); do [ -S "$sock" ] && break; sleep .05; done
CTL=$D/hostpresent-q$QID.ctl
QLOG=$D/q-q$QID.log
rm -f "$QLOG"
QID=$QID QPRESENT=1 QENV="IOSWINE_LSK=$REPO/build/libsystem_kernel.dylib IOSWINE_NO_ANIM=0 IOSWINE_ANIM_TRACE=${ANIMTRACE:-1} IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=readback IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_METAL_HELPER_SOCK=$sock IOSWINE_CA_PROFILE=1 IOSWINE_LIQUID_GLASS=0 FEATUREFLAGS_DISABLED=SwiftUI/Solarium IOSWINE_CA_READBACK_DIR=$OUT/rb ${XENV:-}" \
    tools/qrun "${QSECS:-250}" "${APP:-$REPO/build/tests/apps/ModalProbe.app/ModalProbe}" > "$OUT/qrun.txt" 2>&1 & qr=$!
for a in "$@"; do
    case "$a" in
        wait\ *) sleep "${a#wait }" ;;
        *) timeout 2 sh -c 'printf "%s\n" "$1" > "$2"' _ "$a" "$CTL"; echo "$a" ;;
    esac
done
sleep 1
kill "$qr" 2>/dev/null; wait "$qr" 2>/dev/null
kill "$helper" 2>/dev/null; wait "$helper" 2>/dev/null
cp "$QLOG" "$OUT/q.log" 2>/dev/null
rm -rf "$sockdir"
n=$(ls "$OUT/rb" | wc -l)
echo "frames=$n"
[ "$n" -gt 0 ] && magick montage "$OUT"/rb/f*.ppm -tile 16x -geometry 131x284+2+2 "$OUT/contact.png"
