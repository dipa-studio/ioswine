#!/usr/bin/env bash
# Root-vs-non-root differential for libsystem_kernel file semantics on the host.
# Builds tests/host/nonroot_fs_test.c, runs its --probe table as the current
# (non-root) user and again under `unshare -r` (uid 0 with DAC override on the
# caller's own files, like the root guest on zeus), and prints every operation
# whose result depends on privilege next to the expected iOS result.
# Usage: tools/nonroot_fs_probe.sh [--all]
set -euo pipefail
cd "$(dirname "$0")/.."
CC="${HOST_CC:-cc}"
mkdir -p build/tmp
out=$(mktemp -d build/tmp/nrprobe.XXXXXXXX)
trap 'rm -rf -- "$out"' EXIT
"$CC" -O1 -flto -DPATHMAP_HOST_TEST -w tests/host/nonroot_fs_test.c libsystem_kernel/src/pathmap.c -o "$out/probe"
TMPDIR="$PWD/$out" "$out/probe" --probe > "$out/user.txt"
if ! TMPDIR="$PWD/$out" unshare -r "$out/probe" --probe > "$out/root.txt" 2>/dev/null; then
    echo "unshare -r unavailable: showing the non-root table only" >&2
    cat "$out/user.txt"
    exit 0
fi
python3 - "$out/user.txt" "$out/root.txt" "${1:-}" <<'EOF'
import sys
def load(p):
    rows = {}
    for line in open(p):
        parts = line.split()
        if parts[0] != "probe":
            continue
        name = parts[1]
        rc, err = parts[2], parts[3]
        ios = line.split("ios=", 1)[1].strip()
        rows[name] = (rc + " " + err, ios)
    return rows
user, root = load(sys.argv[1]), load(sys.argv[2])
show_all = sys.argv[3] == "--all"
print("%-36s %-22s %-22s %s" % ("operation", "non-root (uid 2990-like)", "root (uid 0)", "iOS (mobile)"))
diff = 0
for name in user:
    a, ios = user[name]
    b = root.get(name, ("?", ""))[0]
    if a != b or show_all:
        diff += a != b
        print("%-36s %-22s %-22s %s%s" % (name, a, b, ios, "" if a != b else "  (same)"))
print("%d operation(s) depend on privilege" % diff)
EOF
