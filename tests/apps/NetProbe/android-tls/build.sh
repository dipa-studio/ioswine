#!/usr/bin/env bash
# Offline host + Android arm64 build. The output must be a new directory.
set -euo pipefail
umask 077
[ "$#" = 1 ] || { echo "usage: $0 NEW_OUTPUT_DIRECTORY" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
ndk=${ANDROID_NDK_HOME:-$HOME/Android/ndk/28.2.13676358}
bin=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin
export CC_aarch64_linux_android=$bin/aarch64-linux-android29-clang
export AR_aarch64_linux_android=$bin/llvm-ar
export CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER=$CC_aarch64_linux_android
[ -x "$CC_aarch64_linux_android" ] || { echo "missing $CC_aarch64_linux_android" >&2; exit 1; }
mkdir -p "$(dirname "$1")"
mkdir -m 700 "$1"
out=$(cd "$1" && pwd)
export CARGO_TARGET_DIR=$out/target TMPDIR=$out/tmp
mkdir "$TMPDIR" "$out/deploy"
cd "$here"
cargo build --frozen --release
cargo build --frozen --release --target aarch64-linux-android
install -m 500 "$CARGO_TARGET_DIR/release/netprobe-tls" "$out/netprobe-tls-host"
install -m 500 "$CARGO_TARGET_DIR/aarch64-linux-android/release/netprobe-tls" "$out/deploy/netprobe-tls"
install -m 500 "$here/run-stage.sh" "$out/deploy/run-stage.sh"

# Reuse the PC fixture's OpenSSL identity (IP SAN, no DNS or revocation URLs).
# Only the leaf key and public certificates leave the temporary directory.
python3 -B - "$out/deploy" <<'PY'
from pathlib import Path
import shutil
import sys
from tempfile import TemporaryDirectory

sys.path.insert(0, "..")
from https_fixture import make_contexts

deploy = Path(sys.argv[1])
with TemporaryDirectory(dir=deploy.parent) as tmp:
    make_contexts(Path(tmp))
    for name in ("ca.pem", "server.pem", "server.key"):
        shutil.copyfile(Path(tmp) / name, deploy / name)
        (deploy / name).chmod(0o400)
PY
python3 -B "$here/host-check.py" "$out" | tee "$out/host-check.log"
