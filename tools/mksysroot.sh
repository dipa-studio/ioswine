#!/usr/bin/env bash
# tools/mksysroot.sh - Extract non-binary iOS sysroot from user-supplied IPSW
#
# Context:
#   The app process loads code from dyld shared cache, but frameworks need their
#   bundle directories on disk (Info.plist, *.strings, *.car, *.plist, data files).
#   Task 031 remaps /System, /Library, /usr/share to /data/local/tmp/ioswine/root on device.
#   Task 020 lane 04: /System/Library/EventTimingProfiles is also extracted, so the
#   real D47.Default.plist (UIKit event timing calibration) ships in the sysroot
#   instead of needing the empty stand-in in sysroot-overlay/System/Library/EventTimingProfiles/.
#   Task 021 lane 11: /System/Library/FeatureFlags is also extracted, so the
#   Solarium (Liquid Glass) feature flag is readable in the sysroot (see
#   tools/extract-liquid-glass-sysroot.sh).
#
# The base resources come from the d47ap customer restore identity's Manifest.OS.
# On 23G90 WebCore resources and the dyld cache are in Cryptex1,SystemOS.
# The cache is a separate input: keep it in vendor-local/23G90__iPhone17,3/.
# First install, from the checkout with DEV_SERIAL set in tools/device.env:
#   image=vendor-local/iPhone17,3_26.6.2_23G90_Restore.ipsw
#   ipsw extract --dyld --dyld-arch arm64e -o vendor-local "$image"
#   tools/mksysroot.sh --plain-tar "$image"
#   sum=$(sha256sum build/sysroot-23G90.tar | cut -d' ' -f1)
#   tools/dev.sh push build/sysroot-23G90.tar sysroot-23G90.tar
#   tools/dev.sh root "cd /data/local/tmp/ioswine && test ! -e root && test ! -L root && \
#     mkdir -m 700 .sysroot-install && cd .sysroot-install && \
#     su 2000 cat /data/local/tmp/ioswine/sysroot-23G90.tar > archive && echo $sum archive > check && \
#     sha256sum -c check && rm ../sysroot-23G90.tar && tar -xf archive && \
#     test -d sysroot-23G90/System/Library && mv sysroot-23G90 ../root && \
#     rm archive check && cd .. && rmdir .sysroot-install"
# Expect [exit 0]. This keeps root/System/Library at the path launch.sh reads,
# with no phone-side zstd or --strip-components. See docs/do-it-yourself.md §6.1 for dsc/.
#
# Idempotent, rootless host tool.

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

usage() { echo 'Usage: tools/mksysroot.sh [--dry-run|-n] [--plain-tar] [IPSW]'; }
IPSW=""
dry_run=0
plain_tar=0
for arg in "$@"; do
    case "$arg" in
        -n|--dry-run) dry_run=1 ;;
        --plain-tar) plain_tar=1 ;;
        -h|--help) usage; exit 0 ;;
        -*) usage >&2; exit 2 ;;
        *) [ -z "$IPSW" ] || { usage >&2; exit 2; }; IPSW=$arg ;;
    esac
done
IPSW=${IPSW:-vendor-local/iPhone17,3_26.6.2_23G90_Restore.ipsw}
FORCE="${FORCE:-0}"

if [ ! -f "$IPSW" ]; then
    echo "ERROR: IPSW not found at $IPSW" >&2
    exit 1
fi

# The same board has recovery and research identities. Even RestoreBehavior=Erase
# alone also matches recovery. Both normal customer identities must agree.
selection=$(python3 - "$IPSW" <<'PY'
import plistlib, re, sys, zipfile

with zipfile.ZipFile(sys.argv[1]) as archive:
    manifest = plistlib.loads(archive.read('BuildManifest.plist'))
    build = manifest['ProductBuildVersion']
    if not re.fullmatch(r'[0-9]+[A-Z][0-9]+[a-z]?', build) or 'iPhone17,3' not in manifest['SupportedProductTypes']:
        sys.exit('Expected an iPhone17,3 restore BuildManifest with a valid build number')
    images = set()
    for identity in manifest['BuildIdentities']:
        info = identity['Info']
        if info.get('DeviceClass') != 'd47ap' or info.get('Variant') not in (
            'Customer Erase Install (IPSW)', 'Customer Upgrade Install (IPSW)'
        ):
            continue
        parts = identity['Manifest']
        os_image = parts.get('OS', {}).get('Info', {}).get('Path')
        if not os_image:
            sys.exit('Missing Manifest.OS.Info.Path in the d47ap customer install identity')
        system_image = parts.get('Cryptex1,SystemOS', {}).get('Info', {}).get('Path', '')
        images.add((os_image, system_image))
    if len(images) != 1:
        sys.exit('Expected one unambiguous OS image set for the iPhone17,3 d47ap customer install')
    os_image, system_image = images.pop()
    for name in filter(None, (os_image, system_image)):
        # unzip takes patterns; accept only literal relative DMG members.
        if not re.fullmatch(r'[A-Za-z0-9_][A-Za-z0-9._/ -]*\.dmg(?:\.aea)?', name) or '..' in name.split('/'):
            sys.exit(f'Invalid DMG member in BuildManifest: {name!r}')
        if archive.namelist().count(name) != 1:
            sys.exit(f'Manifest image is missing or duplicated in IPSW: {name}')
    print(build, os_image, system_image, sep='\t')
PY
)
IFS=$'\t' read -r BUILD_TAG OS_IMAGE SYSTEM_IMAGE <<< "$selection"

SYSROOT_DIR="build/sysroot-${BUILD_TAG}"
TAR_ZST="build/sysroot-${BUILD_TAG}.tar.zst"
TAR_PLAIN="build/sysroot-${BUILD_TAG}.tar"
archive_target=$TAR_PLAIN
compressor=()
if (( ! plain_tar )) && command -v zstd >/dev/null 2>&1; then
    archive_target=$TAR_ZST
    compressor=(-I 'zstd -3')
fi

echo "=== iOS Sysroot Extractor ==="
echo "IPSW:        $IPSW"
echo "Build Tag:   $BUILD_TAG"
echo "Manifest.OS: $OS_IMAGE (base filesystem)"
echo "Cryptex1,SystemOS: ${SYSTEM_IMAGE:-not present} (WebCore resources; dyld cache extracted separately)"
echo "Sysroot Dir: $SYSROOT_DIR"
echo "Archive:     $archive_target (top directory: sysroot-$BUILD_TAG)"
if (( dry_run )); then
    echo 'Plan only: unzip each selected member; decrypt .aea with ipsw fw aea, or use a plain DMG directly.'
    echo 'Extract base resources and WebCore metadata with 7z, remove Mach-O files, then create the archive.'
    exit 0
fi

# Check required host utilities
required_tools=(7z unzip flock)
if [[ $OS_IMAGE == *.aea || $SYSTEM_IMAGE == *.aea ]]; then required_tools+=(ipsw); fi
for tool in "${required_tools[@]}"; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "ERROR: Required tool '$tool' not found in PATH" >&2
        exit 1
    fi
done

mkdir -p build/tmp
exec 9>"build/tmp/mksysroot-$BUILD_TAG.lock"
flock -n 9 || { echo "Another extraction of $BUILD_TAG is running" >&2; exit 1; }
TMP_DIR=$(mktemp -d "build/tmp/mksysroot-$BUILD_TAG.XXXXXXXX")
trap 'rm -rf -- "$TMP_DIR"' EXIT

# ipsw fw aea writes the input basename without .aea in the output directory.
# Private scratch prevents a retry from consuming a partial or unrelated DMG.
unpack_image() {
    local member=$1 input="$TMP_DIR/${1##*/}"
    unzip -p "$IPSW" "$member" > "$input" || return 1
    if [[ $member == *.aea ]]; then
        echo "Decrypting $member via ipsw fw aea..." >&2
        ipsw fw aea "$input" -o "$TMP_DIR" >&2 || return 1
        rm -f -- "$input"
    fi
    [ -s "${input%.aea}" ] || { echo "Missing or empty DMG for $member" >&2; return 1; }
    printf '%s\n' "${input%.aea}"
}

# Python helper for Mach-O filtering
filter_macho() {
    local target_dir="$1"
    python3 - <<EOF
import os, sys

MACHO_MAGICS = {
    b"\xfe\xed\xfa\xce",  # MH_MAGIC
    b"\xce\xfa\xed\xfe",  # MH_CIGAM
    b"\xfe\xed\xfa\xcf",  # MH_MAGIC_64
    b"\xcf\xfa\xed\xfe",  # MH_CIGAM_64
    b"\xca\xfe\xba\xbe",  # FAT_MAGIC
    b"\xbe\xba\xfe\xca",  # FAT_CIGAM
    b"\xca\xfe\xba\xbf",  # FAT_MAGIC_64
    b"\xbf\xba\xfe\xca",  # FAT_CIGAM_64
}

target_dir = "$target_dir"
removed_count = 0
removed_bytes = 0

for root, dirs, files in os.walk(target_dir):
    for f in files:
        p = os.path.join(root, f)
        if os.path.islink(p):
            continue
        try:
            with open(p, "rb") as fp:
                hdr = fp.read(4)
                if hdr in MACHO_MAGICS:
                    sz = os.path.getsize(p)
                    os.unlink(p)
                    removed_count += 1
                    removed_bytes += sz
        except Exception as e:
            pass

print(f"Removed {removed_count} Mach-O binaries ({removed_bytes / (1024 * 1024):.2f} MB)")
EOF
}

# Helper to restore symlinks ignored by 7z due to '..' path traversal
restore_symlinks() {
    local log_file="$1"
    local target_dir="$2"
    python3 - <<EOF
import os, re, sys

log_file = "$log_file"
target_dir = "$target_dir"
count = 0

if os.path.exists(log_file):
    with open(log_file, "r", errors="ignore") as f:
        for line in f:
            m = re.search(r"Dangerous link path was ignored\s*:\s*(.*?)\s*:\s*(.*)", line)
            if m:
                rel_path = m.group(1).strip()
                link_target = m.group(2).strip()
                full_path = os.path.join(target_dir, rel_path)
                os.makedirs(os.path.dirname(full_path), exist_ok=True)
                if os.path.islink(full_path) or os.path.exists(full_path):
                    try:
                        os.unlink(full_path)
                    except OSError:
                        pass
                try:
                    os.symlink(link_target, full_path)
                    count += 1
                except OSError as e:
                    pass

# Ensure Library/Preferences symlink if missing
pref_path = os.path.join(target_dir, "Library/Preferences")
os.makedirs(os.path.dirname(pref_path), exist_ok=True)
if not os.path.exists(pref_path) and not os.path.islink(pref_path):
    try:
        os.symlink("../private/var/preferences", pref_path)
        count += 1
    except OSError:
        pass

print(f"Restored {count} symlinks")
EOF
}

# Helper to report size and file count
report_sysroot() {
    local target_dir="$1"
    local file_count
    file_count="$(find "$target_dir" -type f | wc -l)"
    local symlink_count
    symlink_count="$(find "$target_dir" -type l | wc -l)"
    local total_size
    total_size="$(du -sh "$target_dir" | cut -f1)"

    echo "--- Sysroot Summary ---"
    echo "Directory:     $target_dir"
    echo "Regular Files: $file_count"
    echo "Symlinks:      $symlink_count"
    echo "Disk Usage:    $total_size"

    # Verify 0 Mach-O
    local macho_count
    macho_count="$(find "$target_dir" -type f -exec file -b -- '{}' + | grep -c 'Mach-O' || true)"
    echo "Mach-O Files:  $macho_count"
    if [ "$macho_count" -ne 0 ]; then
        echo "ERROR: Found $macho_count Mach-O files in sysroot!" >&2
        exit 1
    fi
}

# Helper to create tarball
create_archive() {
    local target_dir="$1"
    if [ ! -f "$archive_target" ]; then
        echo "Creating archive: $archive_target..."
        ZSTD_NBTHREADS=${JOBS:-0} tar --owner=0 --group=0 "${compressor[@]}" \
            -cf "$TMP_DIR/archive" -C "$(dirname "$target_dir")" "$(basename "$target_dir")"
        mv "$TMP_DIR/archive" "$archive_target"
    fi
    echo "Archive size: $(ls -lh "$archive_target" | awk '{print $5}') ($archive_target)"
}

# WebCore::copyLocalizedString() dereferences
# CFBundleGetBundleWithIdentifier("com.apple.WebCore") without a NULL check.
# 23G90 ships WebCore.framework only in the Cryptex1,SystemOS volume, so the
# filesystem DMG has no bundle. Copy its Info.plist and *.lproj string tables
# from the SystemOS DMG: with only a plist every WebKit UI string (form
# validation, context menus, media controls) reads "localized string not
# found". Without a SystemOS component, keep the old minimal-plist fallback.
ensure_webcore_plist() {
    local bundle=System/Library/PrivateFrameworks/WebCore.framework
    local dir dmg src root out="$TMP_DIR/webcore-res"
    # The base image's relative WebCore symlink points into System/Cryptexes/OS.
    # Create its as-yet absent target, keeping the original symlink in the tar.
    root=$(realpath "$1")
    dir=$(realpath -m "$1/$bundle")
    [[ $dir == "$root/"* ]] || { echo "WebCore target outside sysroot: $dir" >&2; return 1; }
    [[ -s $dir/Info.plist && -s $dir/en.lproj/Localizable.strings ]] && return 0
    if [[ -n $SYSTEM_IMAGE ]]; then
        dmg=$(unpack_image "$SYSTEM_IMAGE") || return 1
        7z x -y "-o$out" "$dmg" "$bundle/Info.plist" "$bundle/*.lproj/*" \
            "*/$bundle/Info.plist" "*/$bundle/*.lproj/*" >/dev/null
        rm -f -- "$dmg"
        src=$(find "$out" -type d -path "*/$bundle" -print -quit)
        [[ -n $src && -s $src/Info.plist && -s $src/en.lproj/Localizable.strings ]] || {
            echo "Missing WebCore Info.plist or English strings in $SYSTEM_IMAGE" >&2; return 1;
        }
        mkdir -p "$dir"
        (cd "$src" && tar -cf - Info.plist ./*.lproj) | tar -C "$dir" -xf -
        echo "Added $bundle Info.plist and localized strings from $SYSTEM_IMAGE"
        return 0
    fi
    [ -f "$dir/Info.plist" ] && return 0
    mkdir -p "$dir"
    cat >"$dir/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleDevelopmentRegion</key>
	<string>English</string>
	<key>CFBundleExecutable</key>
	<string>WebCore</string>
	<key>CFBundleIdentifier</key>
	<string>com.apple.WebCore</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleName</key>
	<string>WebCore</string>
	<key>CFBundlePackageType</key>
	<string>FMWK</string>
	<key>CFBundleSupportedPlatforms</key>
	<array>
		<string>iPhoneOS</string>
	</array>
</dict>
</plist>
PLIST
    echo "Added $bundle/Info.plist (com.apple.WebCore; no SystemOS component)"
}

has_base_resources() {
    [[ -s $1/System/Library/PrivateFrameworks/CoreEmoji.framework/Info.plist &&
       -s $1/System/Library/FeatureFlags/Domain/SwiftUI.plist ]]
}

# These files live in Manifest.OS. A tree from the old ZIP-order selection
# must not satisfy the fast path or be mixed with a fresh extraction.
if [[ $FORCE != 1 && -d $SYSROOT_DIR ]]; then
    has_base_resources "$SYSROOT_DIR" || {
        echo "Missing base OS resources in $SYSROOT_DIR. Use FORCE=1 to replace it." >&2; exit 1;
    }
    echo "Sysroot already exists at ${SYSROOT_DIR} (CoreEmoji Info.plist present)."
    echo "Verifying Mach-O filtering and archive..."
    if [[ ! -s $SYSROOT_DIR/System/Library/PrivateFrameworks/WebCore.framework/Info.plist ||
          ( -n $SYSTEM_IMAGE && ! -s $SYSROOT_DIR/System/Library/PrivateFrameworks/WebCore.framework/en.lproj/Localizable.strings ) ]]; then
        rm -f -- "$TAR_ZST" "$TAR_PLAIN"
    fi
    ensure_webcore_plist "$SYSROOT_DIR"
    filter_macho "$SYSROOT_DIR"
    report_sysroot "$SYSROOT_DIR"
    create_archive "$SYSROOT_DIR"
    echo "=== Sysroot ready ==="
    exit 0
elif [ "$FORCE" = "1" ]; then
    echo "FORCE=1 set: removing existing sysroot and archives to reclaim disk space..."
    rm -rf "$SYSROOT_DIR" "$TAR_ZST" "$TAR_PLAIN"
fi

echo "Step 1: Extracting base filesystem from $OS_IMAGE..."
DMG_PATH=$(unpack_image "$OS_IMAGE")

# Step 2: Survey sizes of candidate trees and report threshold checks
echo "Step 2: Checking tree sizes..."
EXTRA_TREES=()
python3 - <<EOF
import subprocess, sys

dmg_path = "$DMG_PATH"
proc = subprocess.Popen(["7z", "l", dmg_path], stdout=subprocess.PIPE, text=True)

# The whole LinguisticData tree exceeds the budget; the English required
# assets alone carry the keyboard lexicon (23G90 Lexicon: "Could not determine
# the location of the base unigrams file" in every app that shows a keyboard;
# LinguisticData resolves /System/Library/LinguisticData/RequiredAssets_<lang>.bundle).
targets = {
    "System/Library/Fonts": 0,
    "System/Library/LinguisticData": 0,
    "System/Library/LinguisticData/RequiredAssets_en.bundle": 0,
}

for line in proc.stdout:
    if len(line) < 54 or line[20:21] == "D":
        continue
    try:
        size = int(line[26:38].strip())
        name = line[53:].strip()
    except Exception:
        continue
    for t in targets:
        if name == t or name.startswith(t + "/"):
            targets[t] += size
proc.wait()

threshold = 500 * 1024 * 1024
with open("${TMP_DIR}/selected_trees.txt", "w") as out:
    whole = targets["System/Library/LinguisticData"] <= threshold
    for t, sz in targets.items():
        mb = sz / (1024 * 1024)
        if not sz or (t.startswith("System/Library/LinguisticData/") and whole):
            continue  # absent, or already inside an extracted parent tree
        if sz > threshold:
            print(f"  [SKIP] {t}: {mb:.2f} MB (> 500 MB threshold)")
        else:
            print(f"  [KEEP] {t}: {mb:.2f} MB (<= 500 MB threshold)")
            out.write(t + "\n")
EOF

# Collect trees to extract
TREES=(
    "System/Library/Frameworks"
    "System/Library/PrivateFrameworks"
    "System/Library/CoreServices"
    "System/Library/EventTimingProfiles"
    "System/Library/FeatureFlags"
    "usr/share"
)
if [ -f "${TMP_DIR}/selected_trees.txt" ]; then
    while IFS= read -r line; do
        [ -n "$line" ] && TREES+=("$line")
    done < "${TMP_DIR}/selected_trees.txt"
fi

echo "Trees to extract: ${TREES[*]}"

# Step 3: Extract directory trees into sysroot
echo "Step 3: Extracting sysroot trees with 7z..."
stage="$TMP_DIR/sysroot-$BUILD_TAG"
mkdir -p "$stage"
EXTRACT_LOG="${TMP_DIR}/7z_extract.log"
# 7z may return 2 when ignoring dangerous symlinks, which we handle afterwards
set +e
7z x -y -o"$stage" "${DMG_PATH}" "${TREES[@]}" >"${EXTRACT_LOG}.stdout" 2>"${EXTRACT_LOG}"
EXT_RET=$?
set -e
if [ $EXT_RET -ne 0 ] && [ $EXT_RET -ne 2 ]; then
    echo "ERROR: 7z extraction failed with code $EXT_RET" >&2
    cat "$EXTRACT_LOG" >&2
    exit 1
fi

# Step 4: Restore skipped symlinks & create Library/Preferences
echo "Step 4: Restoring symlinks..."
restore_symlinks "$EXTRACT_LOG" "$stage"
has_base_resources "$stage" || { echo "Missing base OS resources after extracting $OS_IMAGE" >&2; exit 1; }
rm -f -- "$DMG_PATH"  # Release the base DMG before opening the separate SystemOS component.

# Finish with the cryptex resources before filtering and publishing the sysroot.
ensure_webcore_plist "$stage"
filter_macho "$stage"
report_sysroot "$stage"
rm -f -- "$TAR_ZST" "$TAR_PLAIN"
mv -T "$stage" "$SYSROOT_DIR"

create_archive "$SYSROOT_DIR"

echo "=== Sysroot extraction completed successfully ==="
