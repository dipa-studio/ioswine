#!/usr/bin/env bash
# Lead-only: capture wire evidence from real, data-free UIKit fixtures. The
# witness deliberately returns a submit error; it must never masquerade as a GPU.
set -euo pipefail
cd "$(dirname "$0")/../../.."
app=${1:-TapLamp}
case $app in
    TapLamp) target=taplamp-app; options=();;
    ClassicToolbarProbe) target=classic-toolbar-probe; options=(--expect-backdrop);;
    *) echo 'usage: run-wire-pc.sh [TapLamp|ClassicToolbarProbe]' >&2; exit 2;;
esac
make -s "$target" lsk hostpresent
run=$(mktemp -d "$PWD/build/081-ca-wire-XXXXXXXX")
echo "Evidence: $run"
qid=${run##*/}
# Keep well below sockaddr_un's path bound even in nested working copies.
short=$(mktemp -d "/data/local/tmp/ioswine/$qid-sock-XXXXXX")
sock=$short/m.sock
python3 -u tests/host/ca_layers/wire_audit.py "$sock" "${options[@]}" >"$run/wire.log" 2>&1 & observer=$!
finish() {
    kill "$observer" 2>/dev/null || :
    wait "$observer" 2>/dev/null || :
    rm -f "$sock"
    rmdir "$short"
}
trap finish EXIT
for ((i=0; i<60; ++i)); do [[ ! -S $sock ]] || break; sleep .05; done
[[ -S $sock ]] || { echo 'FAIL: observer startup' >&2; exit 1; }
rc=0
QID="$qid" QPRESENT=1 QENV="IOSWINE_LSK=$PWD/build/libsystem_kernel.dylib IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=readback IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_METAL_HELPER_SOCK=$sock IOSWINE_BOOT_TIMING=1 IOSWINE_TIMING_RUN=$qid IOSWINE_LIQUID_GLASS=0 FEATUREFLAGS_DISABLED=SwiftUI/Solarium" \
    tools/qrun "${QSECONDS:-90}" "$PWD/build/tests/apps/$app.app/$app" >"$run/run.log" 2>&1 || rc=$?
cp "/data/local/tmp/ioswine/q-q$qid.log" "$run/guest.log"
cat "$run/wire.log"
grep -aE '\[ca-layers\]|TapLamp:|^IWCLASSIC/' "$run/guest.log" || :
[[ $rc == 0 || $rc == 124 ]] || { echo "FAIL: guest exit $rc"; exit 1; }
grep -q 'nonuniform_textures=[1-9].*gpu=not-run' "$run/wire.log" || { echo 'FAIL: no textured scene'; exit 1; }
if [[ $app == ClassicToolbarProbe ]]; then
    grep -q 'backdrop=[1-9].*foreground_textures=[1-9]' "$run/wire.log" || { echo 'FAIL: no UIKit blur and foreground texture'; exit 1; }
fi
if grep -aEq '\[(snapshot|carender)\] frame [0-9]|\[ca-layers\] accepted' "$run/guest.log"; then
    echo 'FAIL: producer/capture witness mismatch' >&2; exit 1
fi
echo 'PASS: captured guest scene; GPU and display not run by this witness'
