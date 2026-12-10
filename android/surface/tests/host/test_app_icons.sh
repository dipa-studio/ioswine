#!/usr/bin/env bash
# ApplePng (Apple CgBI PNG un-frying) and AppIcons bundle names on the host
# JDK. Real bundle icons are also checked when APP_ICON_BUNDLES (default
# vendor-local/apps) holds unpacked .app trees; none are committed.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
jar=${ANDROID_JAR:-$(ls "${ANDROID_SDK_ROOT:-$HOME/Android}"/platforms/android-3[45]/android.jar | tail -n 1)}
mkdir -p build/tmp
out=$(mktemp -d "$PWD/build/tmp/app-icons.XXXXXXXX")
trap 'rm -rf -- "$out"' EXIT
src=android/surface/src/server
javac -Xlint:all -Werror -cp "$jar" -d "$out" "$src/ApplePng.java" "$src/AppIcons.java" "$src/IosKit.java" \
    android/surface/tests/host/AppIconsTest.java
java -Xmx256m -Djava.awt.headless=true -cp "$out:$jar" org.ioswine.surface.AppIconsTest \
    "${APP_ICON_BUNDLES:-vendor-local/apps}"
