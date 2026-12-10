#!/system/bin/sh
# The PC installer prefixes lib/layout.sh. Public assets are read from the
# checked base. Private operations run with the pinned classic-gpu as cwd.
set -eu
umask 077
file_hash() { sum=$(sha256sum "$1") || return 1; printf '%s\n' "${sum%% *}"; }
asset() { [ -f "$1" ] && [ -s "$1" ] && canonical "$1" || die "missing or symlinked $PWD/$1 (see docs/do-it-yourself.md)"; }
valid_state() { protected_dir trustd-state 282:700 && [ "$(stat -c %g trustd-state)" = 282 ]; }

check_store_binding() {
    [ ! -L "$root" ] && [ "$root" -ef "$basefd" ] &&
        [ ! -L "$basefd/classic-gpu" ] && [ "$basefd/classic-gpu" -ef . ] || die 'the candidate store changed; retry the operation'
}

check_busybox() {
    # The tested launcher executes this exact KernelSU binary. /data itself
    # may be system:system and group-writable on Android.
    [ -f "$bb" ] && [ -x "$bb" ] && [ "$(readlink -f "$bb")" = "$bb" ] || die "this release requires KernelSU BusyBox at $bb"
    case $(stat -c %u:%a "$bb") in 0:[57][0145][0145]) ;; *) die "unprotected KernelSU BusyBox: $bb";; esac
    parent=${bb%/*}
    while [ -n "$parent" ]; do
        case $(stat -c %u:%g:%a "$parent") in
            0:*:[0-7][0145][0145]|1000:*:[0-7][0145][0145]|0:0:[0-7][0-7][0145]|1000:1000:[0-7][0-7][0145]) ;;
            *) die "unprotected KernelSU BusyBox parent: $parent";;
        esac
        parent=${parent%/*}
    done
    applets=$("$bb" --list | tr '\n' ' ')
    for applet in awk flock mount setuidgid timeout; do
        case " $applets " in *" $applet "*) ;; *) die "KernelSU BusyBox lacks required applet: $applet";; esac
    done
}

resolve_guest_path() (
    # readlink -f is sufficient for installed resources. It may fail when an
    # optional cryptex target has missing ancestors. Resolve the existing
    # prefix and its links too, so a dangling link outside root/ is rejected.
    [ "$2" -lt 64 ] || exit 1
    if path=$(readlink -f "$1" 2>/dev/null); then printf '%s\n' "$path"; exit 0; fi
    case "$1" in */*) ;; *) exit 1;; esac
    if [ -L "$1" ]; then
        link=$(readlink "$1") || exit 1
        case "$link" in /*) ;; *) link=${1%/*}/$link;; esac
        resolve_guest_path "$link" "$(($2+1))"
    else
        parent=$(resolve_guest_path "${1%/*}" "$(($2+1))") || exit 1
        case ${1##*/} in ''|.) ;; ..) parent=${parent%/*};; *) parent=${parent%/}/${1##*/};; esac
        printf '%s\n' "${parent:-/}"
    fi
)

sysroot_target() {
    sys_target=$(resolve_guest_path "$1" 0) || die "cannot resolve guest sysroot path: $1"
    case "$sys_target" in "$root/root/"*) ;; *) die "$1 resolves outside the guest sysroot";; esac
}

check_sysroot() {
    [ -d root ] && canonical root || die 'root/ must be a real guest sysroot directory'
    for directory in Frameworks PrivateFrameworks CoreServices; do
        sysroot_target "root/System/Library/$directory"
        [ -d "$sys_target" ] || die "incomplete guest sysroot: missing root/System/Library/$directory"
    done
    webkit=root/System/Library/Frameworks/WebKit.framework
    webcore=root/System/Library/PrivateFrameworks/WebCore.framework
    missing=0
    for framework in "$webkit" "$webcore"; do
        # Also validate the bundle itself when the optional plist is absent.
        sysroot_target "$framework"
        sysroot_target "$framework/Info.plist"
        if [ ! -e "$sys_target" ]; then missing=1; continue; fi
        [ -f "$sys_target" ] && [ -s "$sys_target" ] || die "invalid guest resource: $framework/Info.plist"
        if [ "$framework" = "$webkit" ]; then
            [ "$(file_hash "$sys_target")" = "$1" ] || die 'wrong 23G90 WebKit.framework/Info.plist'
        fi
    done
    if [ "$missing" = 1 ]; then echo "WebKit apps also need the 23G90 $webkit/Info.plist and $webcore/Info.plist on this phone." >&2; fi
}

check_resources() {
    cache=dsc/dyld_shared_cache_arm64e
    asset "$cache"
    uuid=$(od -An -tx1 -j88 -N16 "$cache" | tr -d ' \n')
    [ "$uuid" = f216d3f470643359884041c1d1a2a72e ] || die 'wrong dyld cache: need iPhone17,3 build 23G90'
    # The 83 suffixes (including .dylddata/.dyldreadonly) are named in the
    # main cache header. A count of glob matches would also accept .symbols.
    set -- $(od -An -tu4 -j392 -N8 "$cache")
    [ "$#" = 2 ] && [ "$2" = 83 ] || die 'invalid 23G90 subcache table'
    suffixes=$(od -An -v -tu1 -j "$1" -N 4648 "$cache" | "$bb" awk '
        { for(i=1;i<=NF;i++) { j=n++%56; if(j>=24 && $i) s=s sprintf("%c",$i);
          if(j==55) { if(s !~ /^[.][A-Za-z0-9][A-Za-z0-9._-]*$/ || seen[s]++) bad=1; print s; s="" } } }
        END { exit bad || n!=4648 }') || die 'invalid 23G90 subcache names'
    for suffix in $suffixes; do asset "$cache$suffix"; done
    check_sysroot 1d0fb98025c9768141971fa71cd15ad0a14b62b0d1f7bdf15d24b5a578060aff
    protected_dir trustd 0:700 || die 'stage trustd/ as a root-owned directory, mode 0700 (see docs/do-it-yourself.md)'
    daemon=trustd/usr/libexec/trustd
    asset "$daemon"
    case $(stat -c %u:%a "$daemon") in 0:[57][0145]5) ;; *) die "$daemon must be root-owned and executable by the jailed daemon";; esac
    [ "$(file_hash "$daemon")" = f0cc0c2de81037a4a23cf4b85c99eb38b62089bcd23fcd64badc44614386cf37 ] || die 'wrong 23G90 trustd executable'
    bundle=trustd/System/Library/Security/Certificates.bundle
    case $(stat -c %u:%a "$bundle" 2>/dev/null) in 0:[57][0145]5) ;; *) die "missing or inaccessible $bundle";; esac
    for name in Info.plist Anchors.plist certsIndex.data certsTable.data valid.sqlite3 CertificatePinning.plist TrustedCTLogs.plist; do
        asset "$bundle/$name"
        case $(stat -c %u:%a "$bundle/$name") in 0:[4567][045][45]) ;; *) die "invalid permissions: $bundle/$name";; esac
    done
    [ "$(find "$bundle/Anchors" -maxdepth 1 -type f -name '*.cer' | wc -l)" -eq 290 ] &&
        [ "$(find "$bundle" -type f | wc -l)" -eq 309 ] || die 'incomplete 23G90 Certificates.bundle (290 anchors, 309 files required)'
    if exists trustd-state; then valid_state || die 'trustd-state must be 282:282 mode 0700'; fi
    for app in *.app; do [ ! -L "$app" ] && [ -s "$app/Info.plist" ] && return 0; done
    echo "No staged .app found. Add your own runnable bundle under $root before launching an app."
}

# Only query the exact package; filters in Android's list command are substring
# matches. Failure to query the package manager must never be treated as absence.
installed_apk() {
    packages=$(cmd package list packages --user 0 "$pkg") || die 'cannot query Android packages'
    if ! printf '%s\n' "$packages" | grep -Fxq "package:$pkg"; then return; fi
    path=$(cmd package path --user 0 "$pkg") || die 'cannot query installed Surface APK'
    case "$path" in *'
'*) die 'unexpected split Surface APK';; package:/*/base.apk) ;; *) die 'unexpected Surface APK path';; esac
    printf '%s\n' "${path#package:}"
}

install_apk() {
    # A package not installed for user 0 can still belong to another Android
    # user. Reuse an identical global APK; never replace another user's APK.
    all=$(cmd package list packages -u -f --user 0 "$pkg") || die 'cannot query retained Android packages'
    known=$(printf '%s\n' "$all" | "$bb" awk -v end="=$pkg" 'substr($0,length($0)-length(end)+1)==end {print substr($0,1,length($0)-length(end))}')
    if [ -n "$known" ]; then
        case "$known" in *'
'*) die 'ambiguous retained Surface APK';; package:/*/base.apk) ;; *) die 'unexpected retained Surface APK path';; esac
        [ "$(file_hash "${known#package:}")" = "$apk_hash" ] || die 'another Android user has a different Surface APK'
        pm install-existing --user 0 "$pkg" || die 'could not enable the retained Surface APK for user 0'
    else
        apk=$candidate/android/ioswine-surface.apk
        # No -r: if another installer wins the race, don't replace its APK.
        msg=$(pm install --user 0 -S "$(stat -c %s "$apk")" < "$apk") || die "APK install failed: $msg"
        [ "$msg" = Success ] || die "APK install failed: $msg"
    fi
    apk_path=$(installed_apk) && [ -n "$apk_path" ] && [ "$(file_hash "$apk_path")" = "$apk_hash" ] || die 'installed APK hash mismatch'
}

verify_candidate() (
    protected_dir "$1" 0:700 || die "unprotected candidate: $1"
    cd -P "$1"
    expected_dirs=$("$bb" awk 'BEGIN {print "."} {n=split($2,p,"/"); dir="."; for(i=1;i<n;i++) {dir=dir "/" p[i]; print dir}}' "$2" | sort -u)
    [ "$(find . -type d | sort)" = "$expected_dirs" ] &&
        [ "$(find . -type d -exec stat -c %u:%a {} + | sort -u)" = 0:700 ] || die 'unexpected or unprotected candidate directories'
    [ "$(file_hash SHA256SUMS)" = "$digest" ] || die 'candidate manifest digest mismatch'
    # The authenticated modes file is the full inventory, including SHA256SUMS.
    count=0
    while read -r mode name; do
        [ -f "$name" ] && [ "$(readlink -f "$name")" = "$PWD/$name" ] &&
            [ "$(stat -c %u:%a "$name")" = "0:$mode" ] || die "invalid candidate file/mode: $name"
        count=$((count+1))
    done < "$2"
    [ "$(find . ! -type d | wc -l)" -eq "$count" ] || die 'unexpected candidate files'
    sha256sum -c SHA256SUMS >/dev/null || die 'on-device payload SHA-256 verification failed'
)

verify_receipt() {
    protected_dir "$receipt" 0:700 && [ "$(cat "$receipt/digest")" = "$digest" ] ||
        die 'another release owns this installation; use its uninstall.sh first'
}

verify_live() {
    if exists "$basefd/launch.sh"; then
        [ -f "$basefd/launch.sh" ] && [ ! -L "$basefd/launch.sh" ] || die 'invalid live launch.sh'
        case $(stat -c %u:%a "$basefd/launch.sh") in 0:755|2000:755) ;; *) die 'unexpected live launch.sh owner or mode';; esac
        [ "$(file_hash "$basefd/launch.sh")" = "$launch_hash" ] || die 'existing launch.sh differs; leaving it in place'
    fi
    if exists selected; then
        asset selected
        [ "$(stat -c %u:%a:%s selected)" = 0:600:65 ] &&
            [ "$(cat selected)" = "$digest" ] || die 'another payload is selected; leaving it in place'
    fi
    apk_path=$(installed_apk) || exit 1
    if [ -n "$apk_path" ]; then
        [ "$(file_hash "$apk_path")" = "$apk_hash" ] || die 'a different Surface APK is installed; leaving it and its data in place'
    fi
}

install_release() {
    stage=$1
    case "$stage" in *[!A-Za-z0-9.-]*) die 'invalid incoming directory';; .gh-stage.????????) ;; *) die 'invalid incoming directory';; esac
    protected_dir "$stage" 0:700 || die 'unprotected incoming directory'
    modes=$storefd/$stage/payload-modes
    verify_candidate "$stage/payload" "$modes"
    cp "$stage/payload/launch.sh" "$stage/launch"
    chmod 0755 "$stage/launch"
    launch_hash=$(file_hash "$stage/launch")
    apk_hash=$(file_hash "$stage/payload/android/ioswine-surface.apk")
    verify_live
    if exists "$candidate"; then verify_candidate "$candidate" "$modes"; fi
    if exists "$receipt"; then
        verify_receipt
        cmp "$modes" "$receipt/modes" && [ "$(cat "$receipt/launch-sha")" = "$launch_hash" ] || die 'installation receipt mismatch'
    else
        # Record ownership before publishing anything. Interrupted installs can
        # be retried or removed; identical, pre-existing files are never owned.
        mkdir "$stage/receipt"
        printf '%s\n' "$digest" > "$stage/receipt/digest"
        printf '%s\n' "$launch_hash" > "$stage/receipt/launch-sha"
        printf '%s\n' "$apk_hash" > "$stage/receipt/apk-sha"
        cp "$modes" "$stage/receipt/modes"
        exists "$candidate" || touch "$stage/receipt/candidate"
        exists selected || touch "$stage/receipt/selector"
        exists "$basefd/launch.sh" || touch "$stage/receipt/launcher"
        exists "$basefd/trustd-state" || touch "$stage/receipt/state-dir"
        [ -n "$apk_path" ] || touch "$stage/receipt/apk"
        [ "$new_store" = 0 ] || touch "$stage/receipt/store"
        mv -T "$stage/receipt" "$receipt"
    fi
    if ! exists "$candidate"; then mv -T "$stage/payload" "$candidate"; fi
    if ! exists "$basefd/trustd-state"; then
        mkdir "$stage/state" && chown 282:282 "$stage/state" && mv -T "$stage/state" "$basefd/trustd-state"
    fi
    (cd -P "$basefd" && valid_state) || die 'invalid trustd-state'
    check_store_binding
    if [ -z "$apk_path" ]; then install_apk; fi
    if ! exists "$basefd/launch.sh" || [ "$(stat -c %u:%g "$basefd/launch.sh")" != 2000:2000 ]; then
        # dev.sh push must be able to update/chmod the live copy. The verified
        # launcher inside the immutable candidate remains UID 0, mode 0500.
        chown 2000:2000 "$stage/launch" && mv -fT "$stage/launch" "$basefd/launch.sh"
    fi
    if ! exists selected; then
        printf '%s\n' "$digest" > "$stage/selected" && chmod 0600 "$stage/selected" && mv -T "$stage/selected" selected
    fi
    check_store_binding
    echo "Selected $digest. Open ioswine Surface (Android user 0) and grant it root to launch your staged app."
}

remove_release() {
    verify_receipt
    if [ "$action" = list ]; then
        echo 'This release owns:'
        [ ! -f "$receipt/candidate" ] || echo "  $root/classic-gpu/$candidate"
        [ ! -f "$receipt/selector" ] || echo "  $root/classic-gpu/selected"
        [ ! -f "$receipt/launcher" ] || echo "  $root/launch.sh"
        [ ! -f "$receipt/apk" ] || echo "  $pkg and its Android user 0 app data"
        [ ! -f "$receipt/state-dir" ] || echo "  $root/trustd-state (only if empty)"
        [ ! -f "$receipt/store" ] || echo "  $root/classic-gpu (only if empty)"
        echo "  $root/classic-gpu/$receipt"
        echo 'Apple assets, staged .app bundles and guest homes are retained.'
        return
    fi
    launch_hash=$(cat "$receipt/launch-sha"); apk_hash=$(cat "$receipt/apk-sha")
    verify_live
    if [ -f "$receipt/candidate" ] && exists "$candidate"; then verify_candidate "$candidate" "$storefd/$receipt/modes"; fi
    if [ -f "$receipt/apk" ] && [ -n "$apk_path" ]; then
        msg=$(pm uninstall --user 0 "$pkg") && [ "$msg" = Success ] || die "Surface uninstall failed: $msg"
    fi
    [ ! -f "$receipt/selector" ] || rm -f selected
    [ ! -f "$receipt/launcher" ] || rm -f "$basefd/launch.sh"
    # Rename before deletion so a disconnect during cleanup cannot leave a
    # half-deleted candidate at its content-addressed path. Retry is safe.
    if [ -f "$receipt/candidate" ] && exists "$candidate"; then mv -T "$candidate" "$receipt/retired"; fi
    if [ -f "$receipt/candidate" ] && exists "$receipt/retired"; then rm -rf "$receipt/retired"; fi
    if [ -f "$receipt/state-dir" ]; then rmdir "$basefd/trustd-state" 2>/dev/null || :; fi
    remove_store=0; [ ! -f "$receipt/store" ] || remove_store=1
    retired=$(mktemp -d .gh-remove.XXXXXXXX)
    mv -T "$receipt" "$retired/receipt"
    for item in candidate selector launcher apk state-dir store modes digest launch-sha apk-sha; do rm -f "$retired/receipt/$item"; done
    rmdir "$retired/receipt" "$retired"
    if [ "$remove_store" = 1 ] && [ "$basefd/classic-gpu" -ef . ]; then rmdir "$basefd/classic-gpu" 2>/dev/null || :; fi
    echo "Uninstalled release $digest."
}

no_receipt() {
    echo 'No managed installation found; nothing removed.'
    [ "$action" != list ] || exit 3
    exit 0
}

device_main() {
    export PATH=/system/bin:/system/xbin
    root=/data/local/tmp/ioswine
    receipt=.gh-release-v1
    pkg=org.ioswine.surface
    bb=/data/adb/ksu/bin/busybox
    action=$1
    digest=$2
    case "$digest" in ''|*[!0-9a-f]*) exit 2;; esac
    [ "${#digest}" = 64 ] || exit 2
    candidate=$digest
    [ "$(id -u)" = 0 ] || die 'root required'
    check_busybox
    if [ "$action" = install ]; then exec 7<.; fi  # the verified upload's pinned store
    if { [ "$action" = list ] || [ "$action" = uninstall ]; } && ! exists "$root"; then no_receipt; fi
    enter_base "$action"
    case "$action" in
        preflight|prepare)
            case "$(uname -m):$(getprop ro.product.cpu.abilist64),$(getprop ro.product.cpu.abi)," in
                aarch64:*arm64-v8a,*|arm64:*arm64-v8a,*) ;; *) die 'requires an arm64 Android device';; esac
            [ "$(getprop ro.build.version.sdk)" -ge 29 ] || die 'requires Android API 29 or later'
            [ -x /system/bin/unshare ] || die 'trustd requires Android unshare'
            available=$(df -k /data | "$bb" awk 'END {print $4}')
            [ "${available:-0}" -ge "$3" ] || die "need $3 KiB available on /data (reported: ${available:-unknown})"
            check_resources
            if exists classic-gpu; then (enter_store existing); fi
            if [ "$action" = prepare ] && [ "$base_meta" = 0:0:755 ]; then
                # Migrate only the directory of an older ZIP install, after all
                # preflight checks pass. Never recursively chown guest resources.
                chown 2000:2000 . || die 'could not make the legacy base writable by adb shell'
            fi
            echo "Preflight passed: 23G90 resources, BusyBox $bb, $available KiB free on /data."
            exit 0;;
        install|uninstall|list) ;;
        *) die 'unknown device operation';;
    esac
    if [ "$action" != install ] && ! exists classic-gpu; then no_receipt; fi
    enter_store existing
    basefd=/proc/$$/fd/8
    if [ "$action" = install ]; then
        [ . -ef /proc/self/fd/0 ] <&7 || die 'the candidate store changed during upload; retry'
        exec 7<&-
        case "$4" in 0|1) new_store=$4;; *) die 'invalid store ownership record';; esac
    fi
    exec 9<.
    storefd=/proc/$$/fd/9
    "$bb" flock -xn 0 <&9 || die 'stop the guest in Surface and retry; another launch or installation holds the lock'
    check_store_binding
    if [ "$action" != install ] && ! exists "$receipt"; then no_receipt; fi
    if pidof ioswine-loader >/dev/null 2>&1; then die 'stop the running guest in Surface before installing or uninstalling'; fi
    case "$action" in install) (cd -P "$basefd" && check_resources); install_release "$3";; *) remove_release;; esac
}
