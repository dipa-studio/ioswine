#!/usr/bin/env bash
# Build and run the libFuzzer harnesses in tests/fuzz (host, ASan+UBSan).
#   tools/fuzz_run.sh build                 build every harness + seeds
#   tools/fuzz_run.sh <target> [seconds]    run one (xpcwire|bplist), default 300 s
#   tools/fuzz_run.sh repro <target> <file> replay one input
# RAM-safe: one fuzzer at a time, -rss_limit_mb=1024, nice. Corpora live in
# build/fuzz/<target>/corpus, crashes in build/fuzz/<target>/ (copy real ones
# to tests/fuzz/crashes/).
set -euo pipefail
cd "$(dirname "$0")/.."
CC="${HOST_CLANG:-/usr/bin/clang}"
B=${FUZZ_DIR:-build/fuzz}
S=$B/src
SAN="-fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g -O1 ${FUZZ_SAN_EXTRA:-}"

prep() {
  mkdir -p "$B"
  rm -rf "$S"; cp -r libsystem_kernel/src "$S"; cp tests/host/host-shim/linux.h "$S/linux.h"
}

build() {
  prep
  local common=(-std=gnu11 -iquote "$S" -D_GNU_SOURCE)
  $CC $SAN "${common[@]}" tests/fuzz/xpcwire_fuzz.c "$S/xpcwire.c" "$S/bsxpc.c" "$S/nsxpc.c" \
      tests/fuzz/fuzz_stubs.c -o $B/xpcwire_fuzz -lpthread
  $CC $SAN "${common[@]}" tests/fuzz/bplist_fuzz.c "$S/bplist.c" "$S/xpcwire.c" -o $B/bplist_fuzz
  $CC $SAN "${common[@]}" tests/fuzz/svchost_fuzz.c "$S/svchost.c" "$S/xpcwire.c" "$S/bsxpc.c" "$S/fakeboard.c" \
      "$S/fakerb.c" "$S/lsd.c" "$S/csops.c" "$S/bplist.c" "$S/container.c" "$S/cfprefsd.c" \
      "$S/mg.c" "$S/nsxpc.c" -o $B/svchost_fuzz -lpthread || echo "svchost_fuzz: build failed" >&2
  $CC -fsanitize=address -g "${common[@]}" tests/fuzz/seedgen.c "$S/xpcwire.c" "$S/bplist.c" -o $B/seedgen
  for t in xpcwire bplist svchost; do mkdir -p "$B/$t/corpus"; cp tests/fuzz/seeds/$t/* "$B/$t/corpus/" 2>/dev/null || :; done
  $B/seedgen "$B/xpcwire/corpus" "$B/bplist/corpus"
  cp "$B/xpcwire/corpus/"* "$B/svchost/corpus/"  # same 2-byte prefix + XPC body layout
  # real binary plists from the staged apps (Info.plist etc.)
  find vendor-local/apps/ -maxdepth 8 -name '*.plist' -size -64k 2>/dev/null | head -200 |
    while read -r f; do head -c 8 "$f" | grep -q bplist00 && cp "$f" "$B/bplist/corpus/$(echo "$f" | md5sum | cut -c1-12)"; done || :
  echo "built: $(ls $B/*_fuzz)"
}

run() {
  local t=$1 secs=${2:-300}
  [ -x "$B/${t}_fuzz" ] || build
  mkdir -p "$B/$t/art"
  local j=${FUZZ_JOBS:-1} par=()
  # Default to one job. Increase FUZZ_JOBS only on a host with enough memory.
  [ "$j" -gt 1 ] && par=(-jobs="$j" -workers="$j")
  [ -f "tests/fuzz/$t.dict" ] && par+=(-dict="$PWD/tests/fuzz/$t.dict")
  (cd "$B/$t" && nice -n 10 "../${t}_fuzz" corpus -max_total_time="$secs" -rss_limit_mb=1024 -timeout=2 \
    -max_len=65536 -artifact_prefix=art/ -print_final_stats=1 "${par[@]}" 2>&1 | tail -40)
}

case "${1:-}" in
  build) build ;;
  repro) "$B/${2}_fuzz" "$3" ;;
  xpcwire|bplist|svchost) run "$1" "${2:-300}" ;;
  *) sed -n 2,8p "$0"; exit 2 ;;
esac
