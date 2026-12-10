#!/usr/bin/env bash
# Robolectric (optional, like PresenterPickerTest): MediaExportBridge and
# ShareFileProvider against real framework intents and providers, with the
# native ticket table and copy helper faked. Set ROBOLECTRIC_CP as for
# test_presenter_ui.sh. Heap is capped for small hosts.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
if [[ -z ${ROBOLECTRIC_CP:-} ]]; then
    echo 'media export bridge UI: ROBOLECTRIC_CP unset; skipped'
    exit 0
fi
mkdir -p build/tmp
out=$(mktemp -d "$PWD/build/tmp/media-bridge.XXXXXXXX")
trap 'rm -rf -- "$out"' EXIT
javac -J-Xmx384m -proc:none -nowarn -cp "$ROBOLECTRIC_CP" -d "$out" android/surface/src/server/*.java \
    android/surface/tests/host/PresenterPickerTest.java android/surface/tests/host/MediaExportBridgeTest.java
java -Xmx384m --add-opens java.base/java.io=ALL-UNNAMED -Djava.io.tmpdir="$out" -cp "$out:$ROBOLECTRIC_CP" org.junit.runner.JUnitCore \
    org.ioswine.surface.MediaExportBridgeTest
