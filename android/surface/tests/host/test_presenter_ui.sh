#!/usr/bin/env bash
# Robolectric (optional, like PresenterPickerTest): the real PresenterActivity and
# SurfaceUi against a scripted native core. Set ROBOLECTRIC_CP to JUnit 4,
# Robolectric 4.17 with dependencies (incl. androidx.test monitor/core) and an
# Android SDK jar. SURFACE_SCREENS=<dir> also renders every screen to PNG.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
if [[ -z ${ROBOLECTRIC_CP:-} ]]; then
    echo 'presenter UI: ROBOLECTRIC_CP unset; skipped'
    exit 0
fi
mkdir -p build/tmp
out=$(mktemp -d "$PWD/build/tmp/presenter-ui.XXXXXXXX")
trap 'rm -rf -- "$out"' EXIT
javac -proc:none -nowarn -cp "$ROBOLECTRIC_CP" -d "$out" android/surface/src/server/*.java \
    android/surface/tests/host/PresenterUiTest.java
java --add-opens java.base/java.io=ALL-UNNAMED -Djava.io.tmpdir="$out" -Drobolectric.graphicsMode=NATIVE \
    -cp "$out:$ROBOLECTRIC_CP" org.junit.runner.JUnitCore org.ioswine.surface.PresenterUiTest
