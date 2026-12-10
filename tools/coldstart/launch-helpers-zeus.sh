#!/system/bin/sh
# Read-only check of launch.sh's batched helpers on zeus (mksh + toybox), against
# the selected candidate. Writes only under $T (removed at the end). No launch.
DIR=/data/local/tmp/ioswine
BB=/data/adb/ksu/bin/busybox
STAGE_OWNER=0
candidate=$DIR/classic-gpu/$(cat $DIR/classic-gpu/selected)
T=$DIR/.cs/helper-test; rm -rf $T; mkdir -p $T
fail=0
ok() { echo "ok   $*"; }
no() { echo "FAIL $*"; fail=1; }
LF='
'
check_files() {
    cf_pat=$1; shift
    cf_bad= cf_why=invalid
    cf_real=$(readlink -f -- "$@" 2>/dev/null) && cf_meta=$(stat -c '%F,%s,%u:%a' -- "$@" 2>/dev/null) ||
        { cf_bad=$1; for cf_f do [ -f "$cf_f" ] && [ -s "$cf_f" ] && [ ! -L "$cf_f" ] || { cf_bad=$cf_f; break; }; done; return 1; }
    for cf_f do
        cf_r=${cf_real%%"$LF"*}; cf_real=${cf_real#*"$LF"}
        cf_m=${cf_meta%%"$LF"*}; cf_meta=${cf_meta#*"$LF"}
        cf_bad=$cf_f cf_why=invalid
        [ "$cf_r" = "$cf_f" ] || return 1
        case "$cf_m" in 'regular file,0,'*) return 1 ;; 'regular file,'*) ;; *) return 1 ;; esac
        cf_why=unprotected
        case "${cf_m##*,}" in $cf_pat) ;; *) return 1 ;; esac
    done
    cf_bad=
}

manifest_has_all() {
    mh_bad=$(printf '%s\n' "$@" | "$BB" awk '
        NR == FNR { if (!($0 in want)) { want[$0] = 1; order[++n] = $0 }; next }
        substr($0, 65, 2) == "  " && substr($0, 1, 64) ~ /^[0-9a-f]+$/ { ok[substr($0, 67)] = 1 }
        END { for (i = 1; i <= n; i++) if (!(order[i] in ok)) { print order[i]; exit 1 } }' - "$candidate/SHA256SUMS")
}

link_resources() {
    lr_sub=$1
    set --
    for entry in "$DIR/root$lr_sub"/* "$DIR/root$lr_sub"/.[!.]* "$DIR/root$lr_sub"/..?*; do
        [ -e "$entry" ] || [ -L "$entry" ] || continue
        dst="$IOSWINE_SYSROOT$lr_sub/${entry##*/}"
        [ -e "$dst" ] || [ -L "$dst" ] || set -- "$@" "$entry"
    done
    [ "$#" = 0 ] || ln -s "$@" "$IOSWINE_SYSROOT$lr_sub/"
}

webkit_publish() {
    wp_mode=$1; shift
    wp_rel= wp_dst=
    while [ "$#" -ge 2 ]; do wp_rel="$wp_rel$1$LF"; wp_dst="$wp_dst$2$LF"; shift 2; done
    [ -n "$wp_dst" ] || return 0
    (
        IFS=$LF; set -f
        rm -f $wp_dst || exit 1
        set -- $wp_dst
        for wp_r in $wp_rel; do cp "$candidate/$wp_r" "$1" || exit 1; shift; done
        chmod "$wp_mode" $wp_dst || exit 1
        wp_sums=$(sha256sum $wp_dst) || exit 1
        wp_want=; set -- $wp_rel
        for wp_l in $wp_sums; do wp_want="$wp_want${wp_l%% *}  $1$LF"; shift; done
        [ "$#" = 0 ] || exit 1
        printf '%s' "$wp_want" | "$BB" awk 'NR == FNR { have[$0] = 1; next } !($0 in have) { exit 1 }' \
            "$candidate/SHA256SUMS" -
    )
}

core="ioswine-loader libsystem_kernel.dylib tls_sites.bin System/Library/Extensions/IOSwineMetal.bundle/Info.plist System/Library/Extensions/IOSwineMetal.bundle/IOSwineMetal android/metal-helper android/turnip.so android/ioswine-surface.apk"
in_candidate() { for file do set -- "$@" "$candidate/$file"; shift; done; check_files "$STAGE_OWNER:[4567][045][045]" "$@"; }
if in_candidate $core; then ok core files; else no "core files: $cf_why $cf_bad"; fi
if check_files "0:7[0-7][0-7]" "$candidate/ioswine-loader"; then no "mode mismatch accepted"; else [ "$cf_why" = unprotected ] && ok "mode mismatch -> unprotected" || no "mode mismatch -> $cf_why"; fi
if check_files "0:[4567][045][045]" "$candidate/nonexistent"; then no "missing file accepted"; else [ "$cf_why" = invalid ] && ok "missing -> invalid" || no "missing -> $cf_why"; fi
ln -s "$candidate/tls_sites.bin" $T/link
if check_files "0:[4567][045][045]" "$T/link"; then no "symlink accepted"; else ok "symlink -> $cf_why"; fi
: > $T/empty; chmod 400 $T/empty
if check_files "0:[4567][045][045]" "$T/empty"; then no "empty accepted"; else ok "empty -> $cf_why"; fi
if manifest_has_all $core; then ok manifest; else no "manifest: $mh_bad"; fi
if manifest_has_all ioswine-loader not/listed; then no "unlisted accepted"; else [ "$mh_bad" = not/listed ] && ok "unlisted -> $mh_bad" || no "unlisted -> $mh_bad"; fi
tb=$DIR/trustd/System/Library/Security/Certificates.bundle
bf_pat='0:[4567][045][45]'
in_bundle() { for bf do set -- "$@" "$tb/$bf"; shift; done; check_files "$bf_pat" "$@"; }
if in_bundle Info.plist Anchors.plist certsIndex.data certsTable.data valid.sqlite3 CertificatePinning.plist TrustedCTLogs.plist; then ok trust bundle; else no "trust bundle: $cf_why $cf_bad"; fi
IOSWINE_SYSROOT=$T/root; mkdir -p $T/root/System/Library
link_resources '' && link_resources /System && link_resources /System/Library || no link_resources
n1=$(ls -A $DIR/root | wc -l); n2=$(ls -A $T/root | wc -l)
[ "$n1" = "$n2" ] && [ -L $T/root/usr ] && ok "link_resources $n2 entries" || no "link_resources $n1 vs $n2"
link_resources '' && ok "link_resources idempotent" || no "link_resources rerun"
mkdir $T/ro
if webkit_publish 0444 tls_sites.bin $T/ro/tls libsystem_kernel.dylib $T/ro/kernel && [ "$(stat -c %a $T/ro/tls)" = 444 ]; then ok webkit_publish; else no webkit_publish; fi
if webkit_publish 0444 tls_sites.bin $T/ro/x ioswine-loader $T/ro/y; then
    printf z >> $T/ro/y
fi
cp $candidate/tls_sites.bin $T/src; ln $T/src $T/ro/hard
( candidate=$T/fake; mkdir -p $candidate; cp $DIR/classic-gpu/$(cat $DIR/classic-gpu/selected)/SHA256SUMS $candidate/; printf bad > $candidate/tls_sites.bin
  webkit_publish 0444 tls_sites.bin $T/ro/hard ) && no "tampered copy accepted" || ok "tampered copy rejected"
cmp -s $T/src $candidate/tls_sites.bin && ok "hard-linked destination not written through" || no "hard link written through"
rm -rf $T
[ $fail = 0 ] && echo ALL-OK || echo SOME-FAILED
