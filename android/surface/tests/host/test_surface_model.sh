#!/usr/bin/env bash
# Presenter Settings/launch arguments/JSON on the host JDK, plus a JSON
# snapshot produced by the real presenter_state_json (test_server_resize).
set -euo pipefail
cd "$(dirname "$0")/../../../.."
mkdir -p build/tmp
out=$(mktemp -d "$PWD/build/tmp/surface-model.XXXXXXXX")
trap 'rm -rf -- "$out"' EXIT
src=android/surface/src/server
javac -Xlint:all -Werror -d "$out" "$src/SurfaceModel.java" android/surface/tests/host/SurfaceModelTest.java
sample="$out/state.json"
make -s build/surface/test_server_resize >/dev/null
ISWS_STATE_SAMPLE="$sample" build/surface/test_server_resize >/dev/null 2>&1
python3 -c 'import json, sys; json.load(open(sys.argv[1], encoding="ascii"))' "$sample"
java -cp "$out" org.ioswine.surface.SurfaceModelTest "$sample"
