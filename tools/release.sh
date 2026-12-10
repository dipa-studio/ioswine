#!/usr/bin/env bash
# Build ioswine + presenter APK and deploy to /data/local/tmp/ioswine on the device.
# All device interaction goes through tools/dev.sh (never bare adb).
set -euo pipefail
cd "$(dirname "$0")/.."

if [[ -z ${HOST_CLANG:-} && -x /usr/bin/clang ]]; then
    export HOST_CLANG=/usr/bin/clang
fi
if [[ -z ${HOST_CC:-} && -n ${HOST_CLANG:-} ]]; then
    export HOST_CC=$HOST_CLANG
fi

mkdir -p build/tmp

validate_bool() {
    case "$2" in
        0|1) ;;
        *) echo "error: invalid $1 (expected 0 or 1, got '$2')" >&2; exit 2 ;;
    esac
}

validate_jobs() {
    [[ $1 =~ ^[1-9][0-9]*$ ]] || { echo "error: invalid job count (expected positive integer, got '$1')" >&2; exit 2; }
}

check_nonempty() {
    local f
    for f in "$@"; do
        [[ -f $f && -s $f ]] || { echo "error: expected build artifact missing or empty: $f" >&2; exit 1; }
    done
}

verify_local_manifest() {
    local dir=$1 listed actual
    (cd "$dir" && sha256sum -c SHA256SUMS >/dev/null) || { echo "error: local SHA256SUMS verification failed in $dir" >&2; exit 1; }
    listed=$(awk '{ print substr($0, 67) }' "$dir/SHA256SUMS" | LC_ALL=C sort)
    actual=$(cd "$dir" && find . -type f ! -name SHA256SUMS | sed 's|^\./||' | LC_ALL=C sort)
    [[ $listed == "$actual" ]] || { echo "error: SHA256SUMS does not match staged file set in $dir" >&2; exit 1; }
}

verify_local_tar() {
    local tarfile=$1 expected_sums=$2 work=$3
    rm -rf "$work"
    mkdir -p "$work"
    tar -xf "$tarfile" -C "$work"
    cmp -s "$work/SHA256SUMS" "$expected_sums" || { echo "error: tar SHA256SUMS mismatch" >&2; exit 1; }
    verify_local_manifest "$work"
    chmod -R u+w "$work" 2>/dev/null || :
    rm -rf "$work"
}

remote() {
    local receipt
    receipt=$(tools/dev.sh root "$1") || return 1
    receipt=${receipt//$'\r'/}
    printf '%s\n' "$receipt"
    [[ ${receipt##*$'\n'} == '[exit 0]' ]]
}

run_lsk_check() {
    if [[ ${IOSWINE_SKIP_LSK_CHECK:-0} != 1 && -f tools/check_lsk.sh ]]; then
        bash tools/check_lsk.sh "$1"
    fi
}

mode=classic
dry_run=0
delta=0
usage() { echo 'usage: release.sh [--stage-classic-gpu [--dry-run|--delta] | --stage-trustd [--dry-run]]' >&2; exit 2; }
case $# in
    0) ;;
    1|2)
        case $1 in
            --stage-classic-gpu) mode=classic-gpu ;;
            --stage-trustd) mode=trustd ;;
            *) usage ;;
        esac
        if [[ $# == 2 ]]; then
            case "$mode:$2" in
                *:--dry-run) dry_run=1 ;;
                classic-gpu:--delta) delta=1 ;;
                *) usage ;;
            esac
        fi
        ;;
    *) usage ;;
esac

if [[ $mode == classic-gpu ]]; then
    # A candidate is inert: no APK installation, live launcher replacement or
    # selection change. Never mix the classic and scanout APK build directories.
    two_credits=${SURFACE_SCANOUT_TWO_CREDITS:-1}
    timing=${SURFACE_SCANOUT_TIMING:-1}
    validate_bool SURFACE_SCANOUT_TWO_CREDITS "$two_credits"
    validate_bool SURFACE_SCANOUT_TIMING "$timing"
    key=${SURFACE_KEYSTORE:-$PWD/build/surface/debug.keystore}
    [[ -f $key && -s $key ]] || { echo 'Supply the existing presenter signing key in SURFACE_KEYSTORE' >&2; exit 1; }
    key=$(realpath "$key")
    hal=${IOSWINE_TURNIP_HAL:-build/080-turnip/turnip-ad07xx-080.so}
    [[ -s $hal ]] || { echo 'Build the private zeus HAL with gpu/m2v-probe/build-turnip.sh first' >&2; exit 1; }
    jobs=${RELEASE_JOBS:-${JOBS:-2}}
    validate_jobs "$jobs"
    make -j"$jobs" loader lsk tls-sites metal-plugin gles-plugin audio-helper vdec-helper clipboard-runtime build/ioswine-trust-broker-android
    make -j"$jobs" -f guest/webkit/webkit.mk webkit-helper build/guest/webkit/webkit_bridge.dylib
    make -j"$jobs" -f Makefile -f tests/apps/NetProbe/trust-bridge/bridge.mk build/trust-bridge/daemon.dylib
    run_lsk_check build/libsystem_kernel.dylib
    run_lsk_check build/trust-bridge/daemon.dylib
    JOBS="${JOBS:-$jobs}" bash gpu/metal-helper/build.sh --android
    JOBS="${JOBS:-$jobs}" bash gpu/gles-helper/build.sh --android
    run=$(mktemp -d "$PWD/build/classic-gpu-XXXXXXXX")
    JOBS="${JOBS:-$jobs}" SURFACE_SCANOUT=1 SURFACE_SCANOUT_TWO_CREDITS="$two_credits" SURFACE_SCANOUT_TIMING="$timing" \
        SURFACE_OUT_DIR="$run/apk" SURFACE_KEYSTORE="$key" android/surface/src/server/package.sh apk

    check_nonempty \
        build/ioswine-loader tools/launch.sh build/libsystem_kernel.dylib build/dsc/tls_sites.bin \
        build/metal-plugin/IOSwineMetal.bundle/Info.plist build/metal-plugin/IOSwineMetal.bundle/IOSwineMetal \
        build/gles-plugin/IOSwineGLEngine.bundle/Info.plist build/gles-plugin/IOSwineGLEngine.bundle/IOSwineGLEngine \
        build/guest-pasteboard/pasted.dylib \
        build/tools/WebKitHelper build/guest/webkit/webkit_bridge.dylib \
        build/metal-helper-android build/gles-helper/gles-helper-android build/android/audio_helper \
        build/android/vdec_helper \
        build/ioswine-trust-broker-android build/trust-bridge/daemon.dylib \
        "$hal" "$run/apk/ioswine-surface.apk"

    payload="$run/payload"
    bundle=System/Library/Extensions/IOSwineMetal.bundle
    gles=System/Library/Extensions/IOSwineGLEngine.bundle
    pasted=usr/lib/ioswine/pasted.dylib
    webkit_bridge=usr/lib/ioswine/webkit_bridge.dylib
    (
        umask 077
        mkdir -p "$payload/$bundle" "$payload/$gles" "$payload/android" "$payload/trustd" "$payload/${pasted%/*}"
        install -m500 build/guest-pasteboard/pasted.dylib "$payload/$pasted"
        # Candidate inventory only; launch.sh does not expose these to guests.
        install -m500 build/tools/WebKitHelper "$payload/WebKitHelper"
        install -m400 build/guest/webkit/webkit_bridge.dylib "$payload/$webkit_bridge"
        install -m500 build/ioswine-loader tools/launch.sh "$payload/"
        install -m400 build/libsystem_kernel.dylib build/dsc/tls_sites.bin "$payload/"
        install -m400 build/metal-plugin/IOSwineMetal.bundle/Info.plist "$payload/$bundle/"
        install -m500 build/metal-plugin/IOSwineMetal.bundle/IOSwineMetal "$payload/$bundle/"
        install -m400 build/gles-plugin/IOSwineGLEngine.bundle/Info.plist "$payload/$gles/"
        install -m500 build/gles-plugin/IOSwineGLEngine.bundle/IOSwineGLEngine "$payload/$gles/"
        install -m555 build/metal-helper-android "$payload/android/metal-helper"
        install -m555 build/gles-helper/gles-helper-android "$payload/android/gles-helper"
        install -m555 build/android/audio_helper "$payload/android/audio-helper"
        install -m555 build/android/vdec_helper "$payload/android/vdec-helper"
        install -m444 "$hal" "$payload/android/turnip.so"
        install -m500 build/ioswine-trust-broker-android "$payload/android/trust-broker"
        install -m400 build/trust-bridge/daemon.dylib "$payload/trustd/daemon.dylib"
        install -m400 "$run/apk/ioswine-surface.apk" "$payload/android/"
        (cd "$payload" && sha256sum ioswine-loader launch.sh libsystem_kernel.dylib tls_sites.bin \
            "$bundle/Info.plist" "$bundle/IOSwineMetal" "$gles/Info.plist" "$gles/IOSwineGLEngine" "$pasted" \
            android/{metal-helper,gles-helper,audio-helper,vdec-helper,turnip.so,trust-broker,ioswine-surface.apk} \
            trustd/daemon.dylib WebKitHelper "$webkit_bridge" > SHA256SUMS)
        chmod 400 "$payload/SHA256SUMS"
    )
    verify_local_manifest "$payload"
    digest=$(sha256sum "$payload/SHA256SUMS" | cut -d' ' -f1)
    tar --owner=0 --group=0 -C "$payload" -cf "$run/candidate.tar" .
    sum=$(sha256sum "$run/candidate.tar" | cut -d' ' -f1)
    max_bytes=$(( $(stat -c %s "$run/candidate.tar") + 1 ))
    if [[ $dry_run == 1 ]]; then
        verify_local_tar "$run/candidate.tar" "$payload/SHA256SUMS" "$run/verify"
        echo "Dry-run classic GPU candidate $digest; manifest: $payload/SHA256SUMS; archive: $run/candidate.tar (sha256=$sum); local APK: $run/apk/ioswine-surface.apk"
        exit 0
    fi
    base=/data/local/tmp/ioswine
    store=$base/classic-gpu
    name=${run##*/}
    temp=$store/.incoming-$name
    # Never unpack or execute a shell-writable upload. Verify the archive **after**
    # copying into the freshly created, root-private directory, then publish by rename.
    remote "cd $base && umask 077 && test ! -L classic-gpu && { test -d classic-gpu || mkdir classic-gpu; } && \
cd classic-gpu && stat -c %u:%a . | grep -Fxq 0:700 && mkdir $temp"
    trap 'remote "rm -rf $temp" >/dev/null || :' EXIT
    remote "su 2000 mkdir -m 700 $base/$name"
    trap 'remote "rm -rf $temp; su 2000 rm -f $base/$name/candidate.tar $base/$name/blob-*; su 2000 rmdir $base/$name" >/dev/null || :' EXIT
    if [[ $delta == 1 ]]; then
        # Content-addressed blobs (.blobs/<sha256>.<mode>) are hard-linked into the
        # candidate, so only changed files cross the link. The candidate is still
        # verified with sha256sum -c and keeps the exact staged modes.
        mapfile -t entries < <(cd "$payload" && find . -type f | sed 's|^\./||' | LC_ALL=C sort)
        plan=$run/delta-plan
        : > "$plan"
        for f in "${entries[@]}"; do
            printf '%s %s %s\n' "$(sha256sum "$payload/$f" | cut -d' ' -f1)" "$(stat -c %a "$payload/$f")" "$f" >> "$plan"
        done
        blobs=$store/.blobs
        have=$(remote "umask 077 && { test -d $blobs || mkdir $blobs; } && test ! -L $blobs && cd $blobs && ls" | sed '$d')
        pushed=0
        while read -r h m f; do
            if ! grep -Fxq "$h.$m" <<<"$have"; then
                tools/dev.sh push "$payload/$f" "$name/blob-$h" >/dev/null
                remote "cd $blobs && timeout 60 su 2000 cat $base/$name/blob-$h > .in-$h && \
echo '$h  .in-$h' | sha256sum -c - >/dev/null && chmod $m .in-$h && mv -f .in-$h $h.$m && su 2000 rm -f $base/$name/blob-$h" >/dev/null
                have+=$'\n'"$h.$m"; pushed=$((pushed + 1))
            fi
        done < "$plan"
        script="cd $temp && umask 077 && mkdir payload && cd payload"
        while read -r h m f; do
            script+=" && mkdir -p \$(dirname '$f') && ln $blobs/$h.$m '$f'"
        done < "$plan"
        script+=" && find . -type d -exec chmod 700 {} + && sha256sum -c SHA256SUMS >/dev/null"
        remote "$script"
        modes=$(remote "cd $temp/payload && find . -type f -exec stat -c '%a %n' {} +" | sed '$d' | sed 's| \./| |' | LC_ALL=C sort -k2)
        [[ $modes == "$(awk '{ print $2, $3 }' "$plan" | LC_ALL=C sort -k2)" ]] ||
            { echo "error: delta candidate modes or file set differ from the staged payload" >&2; exit 1; }
        echo "delta: pushed $pushed of ${#entries[@]} files"
    else
        tools/dev.sh push "$run/candidate.tar" "$name/candidate.tar"
        remote "cd $temp && umask 077 && test -f $base/$name/candidate.tar && \
    timeout 60 su 2000 head -c $max_bytes $base/$name/candidate.tar > archive && \
    echo $sum archive > check && sha256sum -c check && mkdir payload && cd payload && \
    tar -xpf ../archive && chmod 700 . && sha256sum -c SHA256SUMS"
    fi
    remote "cd $store && { test ! -e $digest && mv -T $temp/payload $digest || \
{ test ! -L $digest && cd $digest && cmp SHA256SUMS $temp/payload/SHA256SUMS && sha256sum -c SHA256SUMS; }; }"
    echo "Staged classic GPU candidate $digest; local APK: $run/apk/ioswine-surface.apk"
    echo 'Selection and installation are separate. See docs/do-it-yourself.md.'
    exit 0
fi

if [[ $mode == trustd ]]; then
    trust_assets=${IOSWINE_TRUST_ASSETS:-vendor-local/trust-launch-23G90}
    trust_bundle=System/Library/Security/Certificates.bundle
    trustd_sha=${IOSWINE_TRUSTD_SHA256:-f0cc0c2de81037a4a23cf4b85c99eb38b62089bcd23fcd64badc44614386cf37}
    [[ $trustd_sha =~ ^[0-9a-f]{64}$ ]] || { echo "error: invalid IOSWINE_TRUSTD_SHA256" >&2; exit 2; }
    [[ -f "$trust_assets/usr/libexec/trustd" ]] || { echo "error: missing $trust_assets/usr/libexec/trustd" >&2; exit 1; }
    echo "$trustd_sha  $trust_assets/usr/libexec/trustd" | sha256sum -c - >/dev/null || {
        echo "error: pinned 23G90 trustd SHA-256 mismatch: $trust_assets/usr/libexec/trustd" >&2
        exit 1
    }
    [[ -d "$trust_assets/$trust_bundle/Anchors" ]] || { echo "error: missing $trust_assets/$trust_bundle/Anchors" >&2; exit 1; }
    n_anchors=$(find "$trust_assets/$trust_bundle/Anchors" -maxdepth 1 -type f -name '*.cer' | wc -l)
    [[ $n_anchors -eq 290 ]] || { echo "error: expected 290 anchor .cer files, found $n_anchors" >&2; exit 1; }
    n_total=$(find "$trust_assets/$trust_bundle" -type f | wc -l)
    [[ $n_total -eq 309 ]] || { echo "error: expected 309 files in Certificates.bundle, found $n_total" >&2; exit 1; }
    for bf in Info.plist Anchors.plist certsIndex.data certsTable.data valid.sqlite3 CertificatePinning.plist TrustedCTLogs.plist; do
        check_nonempty "$trust_assets/$trust_bundle/$bf"
    done

    jobs=${RELEASE_JOBS:-${JOBS:-2}}
    validate_jobs "$jobs"
    make -j"$jobs" build/ioswine-trust-broker-android
    make -j"$jobs" -f Makefile -f tests/apps/NetProbe/trust-bridge/bridge.mk build/trust-bridge/daemon.dylib
    run_lsk_check build/trust-bridge/daemon.dylib
    check_nonempty build/ioswine-trust-broker-android build/trust-bridge/daemon.dylib

    run=$(mktemp -d "$PWD/build/trustd-stage-XXXXXXXX")
    payload="$run/payload"
    (
        umask 022
        mkdir -p "$payload/usr/libexec" "$payload/${trust_bundle%/*}"
        install -m555 build/ioswine-trust-broker-android "$payload/ioswine-trust-broker-android"
        install -m444 build/trust-bridge/daemon.dylib "$payload/daemon.dylib"
        install -m555 "$trust_assets/usr/libexec/trustd" "$payload/usr/libexec/trustd"
        cp -R "$trust_assets/$trust_bundle" "$payload/$trust_bundle"
        find "$payload/$trust_bundle" -type d -exec chmod 0755 {} +
        find "$payload/$trust_bundle" -type f -exec chmod 0444 {} +
        (
            cd "$payload"
            find . -type f ! -name SHA256SUMS | sed 's|^\./||' | LC_ALL=C sort | tr '\n' '\0' | xargs -0 sha256sum > SHA256SUMS
        )
        chmod 444 "$payload/SHA256SUMS"
    )
    verify_local_manifest "$payload"
    digest=$(sha256sum "$payload/SHA256SUMS" | cut -d' ' -f1)
    tar --owner=0 --group=0 -C "$payload" -cf "$run/trustd.tar" .
    sum=$(sha256sum "$run/trustd.tar" | cut -d' ' -f1)
    max_bytes=$(( $(stat -c %s "$run/trustd.tar") + 1 ))
    if [[ $dry_run == 1 ]]; then
        verify_local_tar "$run/trustd.tar" "$payload/SHA256SUMS" "$run/verify"
        echo "Dry-run trustd stage $digest; manifest: $payload/SHA256SUMS; archive: $run/trustd.tar (sha256=$sum)"
        exit 0
    fi
    base=/data/local/tmp/ioswine
    name=${run##*/}
    temp=$base/.incoming-$name
    prev=$base/.trustd-prev-$name
    remote "cd $base && umask 077 && test ! -L trustd && test ! -L trustd-state && \
{ test -d trustd-state || { mkdir -m 700 trustd-state && chown -h 282:282 trustd-state; }; } && \
stat -c %u:%g:%a trustd-state | grep -Fxq 282:282:700 && mkdir -m 700 $temp"
    trap 'remote "chmod -R u+w $temp $prev 2>/dev/null || :; rm -rf $temp $prev" >/dev/null || :' EXIT
    remote "su 2000 mkdir -m 700 $base/$name"
    trap 'remote "chmod -R u+w $temp $prev 2>/dev/null || :; rm -rf $temp $prev; su 2000 rm -f $base/$name/trustd.tar; su 2000 rmdir $base/$name" >/dev/null || :' EXIT
    tools/dev.sh push "$run/trustd.tar" "$name/trustd.tar"
    remote "cd $temp && umask 077 && test -f $base/$name/trustd.tar && \
timeout 60 su 2000 head -c $max_bytes $base/$name/trustd.tar > archive && \
echo $sum archive > check && sha256sum -c check && mkdir -m 700 payload && cd payload && \
tar -xpf ../archive && sha256sum -c SHA256SUMS && \
find System usr -type d -exec chmod 0555 {} + && find System usr -type f -exec chmod 0444 {} + && \
chmod 0444 daemon.dylib SHA256SUMS && chmod 0555 ioswine-trust-broker-android usr/libexec/trustd && chmod 0700 ."
    remote "cd $base && { if test -e trustd; then mv -T trustd $prev; fi; } && \
{ mv -T $temp/payload trustd || { if test -e $prev; then mv -T $prev trustd; fi; exit 1; }; } && \
chmod -R u+w $prev 2>/dev/null || :; rm -rf $prev"
    echo "Staged trustd jail $digest at $base/trustd (trustd-state and app homes untouched)"
    exit 0
fi

echo "== building loader, dylib, tls-sites, surface-apk =="
jobs=${RELEASE_JOBS:-${JOBS:-2}}
validate_jobs "$jobs"
make -j"$jobs"
make -j"$jobs" tls-sites
JOBS="${JOBS:-$jobs}" make surface-apk

check_nonempty build/ioswine-loader build/libsystem_kernel.dylib build/dsc/tls_sites.bin build/surface/ioswine-surface.apk tools/launch.sh
run_lsk_check build/libsystem_kernel.dylib

GIT_DESC=$(git describe --always --dirty --tags 2>/dev/null || git rev-parse --short HEAD 2>/dev/null || echo unknown)
BUILD_DATE=$(date -Is)
SHA_LOADER=$(sha256sum build/ioswine-loader | cut -d' ' -f1)
SHA_DYLIB=$(sha256sum build/libsystem_kernel.dylib | cut -d' ' -f1)
SHA_TLS=$(sha256sum build/dsc/tls_sites.bin | cut -d' ' -f1)
SHA_APK=$(sha256sum build/surface/ioswine-surface.apk | cut -d' ' -f1)
SHA_LAUNCH=$(sha256sum tools/launch.sh | cut -d' ' -f1)

cat > build/tmp/release.txt <<EOF
version: $GIT_DESC
date: $BUILD_DATE
ioswine-loader: $SHA_LOADER
libsystem_kernel.dylib: $SHA_DYLIB
tls_sites.bin: $SHA_TLS
ioswine-surface.apk: $SHA_APK
launch.sh: $SHA_LAUNCH
EOF

echo "== pushing binaries, release.txt, launch.sh, and APK via tools/dev.sh =="
tools/dev.sh push build/ioswine-loader ioswine-loader
tools/dev.sh push build/libsystem_kernel.dylib libsystem_kernel.dylib
tools/dev.sh push build/dsc/tls_sites.bin tls_sites.bin
tools/dev.sh push build/tmp/release.txt release.txt
tools/dev.sh push tools/launch.sh launch.sh
tools/dev.sh push build/surface/ioswine-surface.apk ioswine-surface.apk

echo "== installing APK via pm install -r --user 0 -S =="
INSTALL_OUT=$(tools/dev.sh root 'apk=/data/local/tmp/ioswine/ioswine-surface.apk; pm install -r --user 0 -S "$(stat -c %s "$apk")" < "$apk"')
INSTALL_OUT=${INSTALL_OUT//$'\r'/}
printf '%s\n' "$INSTALL_OUT"
[[ ${INSTALL_OUT##*$'\n'} == '[exit 0]' && $INSTALL_OUT == *Success* ]] || {
    echo "error: pm install failed" >&2
    exit 1
}

echo "== release complete ($GIT_DESC) =="
