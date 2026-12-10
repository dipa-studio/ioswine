#!/system/bin/sh
# On-device selector for tools/dev-candidate.sh: switch classic-gpu/selected and
# the launcher copy to a staged, verified candidate. Same invariants as the
# lead's promote scripts; keeps a small rollback dir (selected, launch.sh, APK).
set -eu
umask 077
root=/data/local/tmp/ioswine
store=$root/classic-gpu
new=${1:?digest}
case "$new" in *[!0-9a-f]*) exit 2;; esac
[ "${#new}" = 64 ] || exit 2
pkg=org.ioswine.surface
bb=/data/adb/ksu/bin/busybox
expected_serial=${2:-${DEV_SERIAL:-}}
: "${expected_serial:?expected hardware serial is required}"
[ "$(getprop ro.serialno)" = "$expected_serial" ] || { echo 'Unexpected device hardware serial' >&2; exit 3; }
cd -P "$store"; test "$PWD" = "$store"; test "$(stat -c %u:%a .)" = 0:700
exec 9<.; "$bb" flock -xn 0 <&9 || { echo 'deferred: launcher lock in use'; exit 75; }
old=$(cat selected)
(cd -P "$new"; test "$PWD" = "$store/$new"; test "$(sha256sum SHA256SUMS | cut -d' ' -f1)" = "$new"; sha256sum -c SHA256SUMS >/dev/null)
state() {
    # Pin this installation across pm install -r: the package's user-0 app
    # UID and first install time must both exist and must not change.
    uid=$(cmd package list packages --user 0 -U "$pkg" | "$bb" awk -v p="package:$pkg" '
        $1 == p && $2 ~ /^uid:[0-9]+$/ { n++; uid=substr($2,5) }
        END { if (n != 1 || uid+0 < 10000 || uid+0 > 19999) exit 1; print uid }') || return 1
    installed=$(dumpsys package "$pkg" | "$bb" awk '
        $1=="User" && $2 ~ /^[0-9]+:/ {user=$2}
        /^[[:space:]]*firstInstallTime=/ {
            sub(/^[[:space:]]*firstInstallTime=/, "")
            if (user=="0:") {own=$0; n++} else if (!user) {global=$0; g++}
        }
        END {if (n==1) print own; else if (!n && g==1) print global; else exit 1}') || return 1
    printf '%s\n' "$installed" | grep -Eq '^[0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}:[0-9]{2}([.][0-9]+)?$' || return 1
    printf '%s\n%s\n' "$uid" "$installed"
}
before=$(state) || { echo 'Cannot identify the installed Surface package for user 0' >&2; exit 1; }
installed_copy() {
    path=$(cmd package path --user 0 "$pkg"); case "$path" in package:/*/base.apk) ;; *) return 1;; esac
    cmp -s "${path#package:}" "$1/android/ioswine-surface.apk"
}
if [ "$old" = "$new" ] && cmp -s ../launch.sh "$new/launch.sh" && installed_copy "$new"; then
    echo "selected=$new (already)"; exit 0
fi
if pidof ioswine-loader >/dev/null 2>&1; then echo 'deferred: guest active (press Stop in the Surface app)'; exit 75; fi
backup=$(mktemp -d rollback-dev.XXXXXXXX); chmod 700 "$backup"
cp -p selected "$backup/selected"; cp -p ../launch.sh "$backup/launch.sh"
if ! installed_copy "$new"; then
    apk=$new/android/ioswine-surface.apk
    msg=$(pm install -r --user 0 -S "$(stat -c %s "$apk")" <"$apk"); echo "$msg"; [ "$msg" = Success ]
fi
after=$(state) && [ "$before" = "$after" ] || { echo 'Surface installation identity changed' >&2; exit 1; }
stage=$(mktemp -d .dev-select.XXXXXXXX)
cp "$new/launch.sh" "$stage/launch"; chown 2000:2000 "$stage/launch"; chmod 755 "$stage/launch"
printf '%s\n' "$new" >"$stage/selected"; chmod 600 "$stage/selected"
mv -fT "$stage/launch" ../launch.sh; mv -fT "$stage/selected" selected; rmdir "$stage"
# Keep the 6 newest dev rollback dirs.
ls -dt rollback-dev.* 2>/dev/null | tail -n +7 | while read -r d; do rm -rf "$d"; done
echo "selected=$new previous=$old enforce=$(getenforce)"
