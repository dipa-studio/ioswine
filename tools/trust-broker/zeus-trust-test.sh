#!/usr/bin/env bash
# Lead only: build, stage and run BOTH 7/7 native offline Apple trustd policy controls
# AND live public HTTPS 200 on zeus using normal libsystem_kernel.dylib (IOSWINE_TRUST_SOCK),
# ioswine-trust-broker-android, and isolated UID-282 Apple 23G90 trustd.
# Also supports `install-trustd` to stage /data/local/tmp/ioswine/trustd for `IOSWINE_TRUSTD=1 launch.sh`.
# Device access goes strictly through tools/dev.sh (no bare adb, no pipes/nested quotes in dev.sh root).
set -euo pipefail

ACTION=${1:-all}
case "$ACTION" in
    all|preflight|stage|offline|live|live-large|install-trustd) ;;
    *)
        echo "usage: $0 [all|preflight|stage|offline|live|live-large|install-trustd]" >&2
        exit 2
        ;;
esac

cd "$(dirname "$0")/../.."
REPO=$PWD
tools/dev.sh verify-device

D=/data/local/tmp/ioswine
STAGE_REMOTE="$D/trust-081"
TRUST_STAGE=${IOSWINE_TRUST_ASSETS:-vendor-local/trust-launch-23G90}
BUNDLE=System/Library/Security/Certificates.bundle
TRUSTD_SHA=f0cc0c2de81037a4a23cf4b85c99eb38b62089bcd23fcd64badc44614386cf37
ISRG_X1_SHA=96BCEC06264976F37460779ACF28C5A7CFE8A3C0AAE11A8FFCEE05C0BDDF08C6
OFFLINE_CASES=(
    trust-ca
    trust-wrong-name
    trust-default
    trust-public
    trust-public-wrong-name
    trust-public-expired
    trust-public-incomplete
)

rootcmd() {
    local receipt
    receipt=$(tools/dev.sh root "$1") || return 1
    receipt=${receipt//$'\r'/}
    printf '%s\n' "$receipt"
    [[ ${receipt##*$'\n'} == '[exit 0]' ]]
}

check_trust_assets() {
    echo "$TRUSTD_SHA  $TRUST_STAGE/usr/libexec/trustd" | sha256sum -c -
    local n_anchors
    n_anchors=$(find "$TRUST_STAGE/$BUNDLE/Anchors" -maxdepth 1 -name '*.cer' | wc -l)
    [[ $n_anchors -eq 290 ]] || { echo "expected 290 anchor .cer files, found $n_anchors" >&2; exit 1; }
    local n_total
    n_total=$(find "$TRUST_STAGE/$BUNDLE" -type f | wc -l)
    [[ $n_total -eq 309 ]] || { echo "expected 309 files in Certificates.bundle, found $n_total" >&2; exit 1; }
    for f in Info.plist Anchors.plist certsIndex.data certsTable.data valid.sqlite3 CertificatePinning.plist TrustedCTLogs.plist; do
        [[ -f "$TRUST_STAGE/$BUNDLE/$f" ]] || { echo "missing $TRUST_STAGE/$BUNDLE/$f" >&2; exit 1; }
    done
}

build_preflight_tools() {
    make -j"${JOBS:-1}" build/ioswine-trust-broker-android build/trust-broker-preflight-android
}

build_runtime() {
    make -j"${JOBS:-1}" loader lsk tls-sites netprobe-app \
        build/ioswine-trust-broker-android build/trust-broker-preflight-android
    make -j"${JOBS:-1}" -f Makefile -f tests/apps/NetProbe/trust-bridge/bridge.mk build/trust-bridge/daemon.dylib
    bash tools/check_lsk.sh build/libsystem_kernel.dylib
    bash tools/check_lsk.sh build/trust-bridge/daemon.dylib
}

ensure_remote_dirs() {
    rootcmd "cd $D && umask 077 && test ! -L trust-081 && { test -d trust-081 || mkdir trust-081; } && test ! -L trustd-state && { test -d trustd-state || { mkdir trustd-state && chown -h 282:282 trustd-state; }; }"
    local st1 st2
    st1=$(rootcmd "stat -c %u:%g:%a $STAGE_REMOTE")
    [[ $(printf '%s\n' "$st1" | head -n1) == '0:0:700' ]] || { echo "invalid $STAGE_REMOTE mode: $st1" >&2; exit 1; }
    st2=$(rootcmd "stat -c %u:%g:%a $D/trustd-state")
    [[ $(printf '%s\n' "$st2" | head -n1) == '282:282:700' ]] || { echo "invalid $D/trustd-state mode: $st2" >&2; exit 1; }
}

install_preflight_tools() {
    build_preflight_tools
    ensure_remote_dirs
    local src name digest upload
    for src in build/ioswine-trust-broker-android build/trust-broker-preflight-android tools/trust-broker/run-zeus-lsk.sh; do
        name=${src##*/}
        digest=$(sha256sum "$src" | cut -d' ' -f1)
        upload="trust081-pf-$$-$name"
        tools/dev.sh push "$src" "$upload"
        rootcmd "cd $STAGE_REMOTE && umask 077 && mkdir -p install-$$ && cp ../$upload install-$$/$name && echo $digest install-$$/$name > install-$$/digest && sha256sum -c install-$$/digest && chmod 0555 install-$$/$name && mv -f install-$$/$name $name && rm -f install-$$/digest && rmdir install-$$ && rm -f ../$upload"
    done
}

run_preflights() {
    install_preflight_tools
    echo '=== zeus offline preflight (UID 60001 -> broker -> UID 282) ==='
    rootcmd "cd $STAGE_REMOTE && ./run-zeus-lsk.sh --preflight"
    echo '=== zeus live preflight (UID 2000 + GID 3003 -> broker -> UID 282) ==='
    rootcmd "cd $STAGE_REMOTE && ./run-zeus-lsk.sh --preflight-live"
}

find_or_build_public_chain() {
    local dst=$1
    if [[ -n ${PUBLIC_CHAIN_PLIST:-} && -f $PUBLIC_CHAIN_PLIST ]]; then
        cp "$PUBLIC_CHAIN_PLIST" "$dst/public-chain.plist"
        return 0
    fi
    local existing
    existing=$(ls -1t build/*public-chain*/public-chain.plist 2>/dev/null | head -n1 || true)
    if [[ -n $existing && -f $existing ]]; then
        cp "$existing" "$dst/public-chain.plist"
        return 0
    fi
    local root_cer
    root_cer=$(find "$TRUST_STAGE/$BUNDLE/Anchors" -iname "$ISRG_X1_SHA.cer" -print -quit)
    [[ -f $root_cer ]] || { echo 'ISRG Root X1 anchor not found in Certificates.bundle' >&2; exit 1; }
    python3 -B tests/apps/NetProbe/public_chain.py "$root_cer" "$dst/public-chain.plist"
}

stage_runtime() {
    check_trust_assets
    build_runtime
    ensure_remote_dirs
    rootcmd "test -d $D/root/System/Library && test -f $D/dsc/dyld_shared_cache_arm64e"

    local work
    work=$(mktemp -d "$REPO/build/zeus-trust081.XXXXXXXX")
    trap 'rm -rf "$work"' RETURN
    local replace_certs=certs
    if [[ $ACTION == live-large ]]; then
        # This GET needs only trustd's stock anchors. Keep existing offline
        # inputs in the private stage, without fetching a separate peer chain.
        replace_certs=
        mkdir "$work/certs"
    else
        python3 -B tests/apps/NetProbe/https_fixture.py --self-test --named --export-certs "$work/certs"
        find_or_build_public_chain "$work/certs"
    fi

    (
        cd build
        sha256sum ioswine-loader libsystem_kernel.dylib dsc/tls_sites.bin tests/apps/NetProbe.app/NetProbe
    ) > "$work/manifest.sha256"
    (
        cd build/trust-bridge
        sha256sum daemon.dylib
    ) >> "$work/manifest.sha256"
    (
        cd "$TRUST_STAGE"
        sha256sum usr/libexec/trustd
    ) >> "$work/manifest.sha256"

    tar -czf "$work/runtime.tar.gz" \
        -C "$REPO/build" ioswine-loader libsystem_kernel.dylib dsc/tls_sites.bin tests/apps/NetProbe.app \
        -C "$REPO/build/trust-bridge" daemon.dylib \
        -C "$REPO/$TRUST_STAGE" "$BUNDLE" usr/libexec/trustd \
        -C "$work" certs manifest.sha256

    local digest upload
    digest=$(sha256sum "$work/runtime.tar.gz" | cut -d' ' -f1)
    upload="trust081-rt-$$.tar.gz"
    tools/dev.sh push "$work/runtime.tar.gz" "$upload"
    rootcmd "cd $STAGE_REMOTE && umask 077 && test ! -L certs && rm -rf dsc tests usr System $replace_certs libsystem_kernel.dylib daemon.dylib ioswine-loader manifest.sha256 && cp ../$upload archive && echo $digest archive > expected && sha256sum -c expected && tar -xzf archive && rm -f archive expected ../$upload"
    rootcmd "cd $STAGE_REMOTE && chown -hR 0:0 dsc tests usr System certs ioswine-loader libsystem_kernel.dylib daemon.dylib manifest.sha256 && find dsc tests usr System certs -type d -exec chmod 0555 {} + && find dsc tests usr System certs -type f -exec chmod 0444 {} + && chmod 0444 libsystem_kernel.dylib daemon.dylib manifest.sha256 && chmod 0555 ioswine-loader usr/libexec/trustd tests/apps/NetProbe.app/NetProbe"
    echo "Staged normal-LSK trust runtime at $STAGE_REMOTE"
}

run_offline_cases() {
    local c
    for c in "${OFFLINE_CASES[@]}"; do
        echo "=== zeus offline case: $c ==="
        rootcmd "cd $STAGE_REMOTE && ./run-zeus-lsk.sh $c"
    done
    echo 'PASS 7/7 native offline Apple trustd policy controls on zeus (normal libsystem_kernel.dylib)'
}

run_live_case() {
    echo '=== zeus live public HTTPS 200: urlsession-public ==='
    rootcmd "cd $STAGE_REMOTE && ./run-zeus-lsk.sh urlsession-public"
    echo 'PASS live public HTTPS 200 on zeus (normal libsystem_kernel.dylib + IOSWINE_TRUST_SOCK)'
}

install_launch_trustd() {
    check_trust_assets
    make -j4 build/ioswine-trust-broker-android
    make -j4 -f Makefile -f tests/apps/NetProbe/trust-bridge/bridge.mk build/trust-bridge/daemon.dylib
    bash tools/check_lsk.sh build/trust-bridge/daemon.dylib

    local work digest upload
    work=$(mktemp -d "$REPO/build/zeus-trustd-install.XXXXXXXX")
    trap 'rm -rf "$work"' RETURN
    tar -czf "$work/trustd.tar.gz" \
        -C "$REPO/build" ioswine-trust-broker-android \
        -C "$REPO/build/trust-bridge" daemon.dylib \
        -C "$REPO/$TRUST_STAGE" "$BUNDLE" usr/libexec/trustd
    digest=$(sha256sum "$work/trustd.tar.gz" | cut -d' ' -f1)
    upload="trustd-stage-$$.tar.gz"
    tools/dev.sh push "$work/trustd.tar.gz" "$upload"
    rootcmd "cd $D && umask 077 && test ! -L trustd-state && { test -d trustd-state || { mkdir trustd-state && chown -h 282:282 trustd-state; }; } && test ! -L trustd && mkdir -p trustd-next-$$ && cd trustd-next-$$ && cp ../$upload archive && echo $digest archive > expected && sha256sum -c expected && tar -xzf archive && rm -f archive expected ../$upload && chown -hR 0:0 . && find System usr -type d -exec chmod 0555 {} + && find System usr -type f -exec chmod 0444 {} + && chmod 0444 daemon.dylib && chmod 0555 ioswine-trust-broker-android usr/libexec/trustd && chmod 0700 . && cd .. && rm -rf trustd && mv -T trustd-next-$$ trustd"
    echo "Installed $D/trustd (0:0:700) and $D/trustd-state (282:282:700) for IOSWINE_TRUSTD=1 launch.sh"
}

case "$ACTION" in
    preflight)
        run_preflights
        ;;
    stage)
        install_preflight_tools
        stage_runtime
        ;;
    offline)
        install_preflight_tools
        rootcmd "cd $STAGE_REMOTE && ./run-zeus-lsk.sh --preflight"
        stage_runtime
        run_offline_cases
        ;;
    live|live-large)
        install_preflight_tools
        rootcmd "cd $STAGE_REMOTE && ./run-zeus-lsk.sh --preflight-live"
        stage_runtime
        if [[ $ACTION == live-large ]]; then
            rootcmd "cd $STAGE_REMOTE && ./run-zeus-lsk.sh urlsession-large"
        else
            run_live_case
        fi
        ;;
    install-trustd)
        install_launch_trustd
        ;;
    all)
        run_preflights
        stage_runtime
        run_offline_cases
        run_live_case
        ;;
esac
