#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../../.."
[[ $(id -u) != 0 ]] || { echo 'Run this mirror test as an unprivileged user.' >&2; exit 1; }
mkdir -p build/tmp
out=$(mktemp -d "$PWD/build/tmp/document-copy.XXXXXXXX")
trap 'rm -rf -- "$out"' EXIT
src=android/surface/src/server
flags=(-std=c11 -O2 -Wall -Wextra -Werror)
if [[ ${1:-} == --sanitize ]]; then
    flags+=(-g -fsanitize=address,undefined -fno-sanitize-recover=all)
fi
"${CC:-cc}" "${flags[@]}" -DPHOTOS_STAGING_ONLY=1 -iquote libsystem_kernel/src "$src/document_copy.c" \
    libsystem_kernel/src/photos_bridge.c -o "$out/helper"
javac -d "$out" "$src/DocumentTransfer.java" android/surface/tests/host/DocumentCopyTest.java \
    android/surface/tests/host/MediaHelperTest.java
java -cp "$out" org.ioswine.surface.DocumentCopyTest "$out/helper" "$out/mirror"
java -cp "$out" org.ioswine.surface.MediaHelperTest "$out/helper" "$out/media-mirror"
# Optional Android framework checks; the ordinary transfer mirror needs only a JDK.
if [[ -n ${ROBOLECTRIC_CP:-} ]]; then
    javac -proc:none -cp "$out:$ROBOLECTRIC_CP" -d "$out" "$src"/*.java \
        android/surface/tests/host/PresenterPickerTest.java
    java --add-opens java.base/java.io=ALL-UNNAMED -Djava.io.tmpdir="$out" -Dioswine.test.documentHelper="$out/helper" \
        -cp "$out:$ROBOLECTRIC_CP" org.junit.runner.JUnitCore org.ioswine.surface.PresenterPickerTest
fi
if command -v setpriv >/dev/null && command -v unshare >/dev/null &&
   unshare --user --map-auto --map-root-user -- setpriv --reuid=2000 --regid=2000 --clear-groups true 2>/dev/null; then
    chmod 755 "$out"
    mkdir "$out/owner-mirror"
    cp "$out/helper" android/surface/tests/host/test_series_owner.py "$out/owner-mirror/"
    (cd "$out/owner-mirror" && unshare --user --map-auto --map-root-user -- python3 test_series_owner.py)
else
    echo 'document copy: subordinate UID namespace unavailable; owner retry test skipped'
fi
