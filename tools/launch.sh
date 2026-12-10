#!/system/bin/sh
# Phone entry point; release.sh installs this alongside the staged .app bundles.
DIR=/data/local/tmp/ioswine
LOG="$DIR/last-run.log"
GPU_DIR="$DIR/classic-gpu"
TRUST_DIR="$DIR/trustd"
TRUST_STATE_DIR="$DIR/trustd-state"
BB=/data/adb/ksu/bin/busybox
UNSHARE=/system/bin/unshare
SH_BIN=/system/bin/sh
CMD=/system/bin/cmd
STAGE_OWNER=0
TRUST_UID=282
TRUST_STATE_OWNER=282
BUNDLE=System/Library/Extensions/IOSwineMetal.bundle
GLES_BUNDLE=System/Library/Extensions/IOSwineGLEngine.bundle
PASTED=usr/lib/ioswine/pasted.dylib
TRUST_BUNDLE=System/Library/Security/Certificates.bundle
WEBKIT_BRIDGE=usr/lib/ioswine/webkit_bridge.dylib
WEBKIT_LINK=/System/Library/Frameworks/WebKit.framework/WebKit
# AID_INET: netd/dnsproxyd and inet socket creation. Busybox setuidgid sets
# exactly one group, so it is the guest's primary and only group. Never grant
# file access through it (every networked app holds it); grant by guest UID.
INET_GID=3003

die() { echo "launch.sh: $*" >&2; exit 1; }
LF='
'
# Cold-start profiling: a root-owned regular file $DIR/debug-boot-timing (created
# over adb, never by the presenter) logs [launch-timing] marks and enables the
# guest's [boot-timing] marks. Marks taken before the log exists are buffered.
lt_on=0 lt_buf= lt_log=0
if [ -f "$DIR/debug-boot-timing" ] && [ ! -L "$DIR/debug-boot-timing" ] &&
    [ "$(stat -c %u "$DIR/debug-boot-timing" 2>/dev/null)" = 0 ]; then
    lt_on=1
fi
lt_mark() {
    [ "$lt_on" = 1 ] || return 0
    lt_line="[launch-timing] clock=CLOCK_REALTIME event=$1 rt_ns=$(date +%s%N)"
    if [ "$lt_log" = 1 ]; then printf '%s\n' "$lt_line" >> "$LOG"; else lt_buf="$lt_buf$lt_line
"; fi
}
lt_mark launch_entry
unset IOSWINE_READY_FD
# A root guest never starts WebKit. Only the non-root WebKit path below sets
# these, for its own privilege-dropped guest; everything else clears them.
unset IOSWINE_WEBKIT_HELPER IOSWINE_WEBKIT_HELPER_BIN IOSWINE_WEBKIT_CHILD_FD IOSWINE_LOADER \
    IOSWINE_WEBKIT_REPLY_TRACE IOSWINE_VM_BACKING_TRACE IOSWINE_NECP_TRACE

# These files were absent in older releases. Require the exact file to be
# part of the selected manifest, not just present next to a valid candidate.
manifest_has() {
    "$BB" awk -v f="$1" '
        substr($0, 65, 2) == "  " && substr($0, 67) == f && substr($0, 1, 64) ~ /^[0-9a-f]+$/ { ok=1 }
        END { exit !ok }' "$candidate/SHA256SUMS"
}

check_optional_meta() {
    f="$candidate/$1"
    [ -f "$f" ] && [ -s "$f" ] && [ "$(readlink -f "$f")" = "$f" ] &&
        [ "$(stat -c %u:%a "$f")" = "$STAGE_OWNER:$2" ] || die "missing or unprotected $3 file: $1"
    manifest_has "$1" || die "unverified $3 file: $1"
}

# Batched checks (fields are comma-separated: mksh treats | in patterns as
# alternation): every fork costs ~10-25 ms on zeus, so validate a file list
# with one readlink -f, one stat and one awk instead of three processes per file
# (not realpath: some mksh builds make it a single-operand builtin).
# check_files PATTERN PATH...: each absolute PATH is canonical (no symlinked
# component), a non-empty regular file, and its owner:mode matches the case
# PATTERN. On failure cf_bad names the file and cf_why is invalid|unprotected.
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

# manifest_has_all NAME...: every NAME is a canonical entry of the selected
# manifest. On failure mh_bad is the first missing NAME.
manifest_has_all() {
    mh_bad=$(printf '%s\n' "$@" | "$BB" awk '
        NR == FNR { if (!($0 in want)) { want[$0] = 1; order[++n] = $0 }; next }
        substr($0, 65, 2) == "  " && substr($0, 1, 64) ~ /^[0-9a-f]+$/ { ok[substr($0, 67)] = 1 }
        END { for (i = 1; i <= n; i++) if (!(order[i] in ok)) { print order[i]; exit 1 } }' - "$candidate/SHA256SUMS")
}

usage() {
    echo 'usage: launch.sh [aidoku|yattee|feather|<Name.app>|--bundle <Name.app>]' >&2
    exit 2
}

valid_bundle_name() {
    case "$1" in
        *.app) ;;
        *) return 1 ;;
    esac
    case "$1" in
        .*|-*|*/*|*..*|*[!0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz._-]*) return 1 ;;
    esac
    [ -n "${1%.app}" ] && [ "${#1}" -le 128 ]
}

plist_awk() {
    if [ -x "$BB" ]; then LC_ALL=C "$BB" awk "$@"; else LC_ALL=C awk "$@"; fi
}

# Android has no plutil. Follow only the top dictionary's key/value references;
# never guess the executable from printable bytes elsewhere in a binary plist.
# 1 = absent, 2 = malformed or not a safe string. od is a toybox applet.
parse_binary_bundle_executable() {
    size=$(stat -c %s "$1") || return 2
    [ "$size" -ge 40 ] && [ "$size" -le 1048576 ] || return 2
    od -An -v -tu1 -N "$size" "$1" | plist_awk -v size="$size" '
        { for (i=1; i<=NF; i++) byte[used++]=$i+0 }
        function number(pos,width,    v,j) {
            if (width<1 || width>8 || pos<0 || pos+width>size) exit 2
            for (j=0; j<width; j++) { v=v*256+byte[pos+j]; if (v>size) exit 2 }
            return v+0
        }
        function object(ref,    pos) {
            if (ref>=count) exit 2
            pos=number(table+ref*ow,ow); if (pos<8 || pos>=table) exit 2
            return pos
        }
        # Set data to the first payload byte and return the item count.
        function length_at(pos,    n,w) {
            n=byte[pos]%16; data=pos+1
            if (n==15) {
                if (int(byte[data]/16)!=1 || byte[data]%16>3) exit 2
                w=2^(byte[data++]%16); n=number(data,w); data+=w
            }
            return n
        }
        function string_at(pos,required,    t,n,w,j,c,s) {
            t=int(byte[pos]/16); if (t!=5 && t!=6) exit 2
            n=length_at(pos); w=t==6 ? 2 : 1; if (data+n*w>table) exit 2
            if (!required && n!=18) return ""
            if (required && (n<1 || n>255)) exit 2
            for (j=0; j<n; j++) {
                c=byte[data+j*w+w-1]
                if ((w==2 && byte[data+j*w]) || c<32 || c>126) {
                    if (required) exit 2; return ""
                }
                s=s sprintf("%c",c)
            }
            return s
        }
        END {
            if (used!=size) exit 2
            ow=byte[size-26]; rw=byte[size-25]; count=number(size-24,8)
            top=number(size-16,8); table=number(size-8,8)
            if (ow<1 || ow>8 || rw<1 || rw>8 || table<8 || table+count*ow>size-32) exit 2
            pos=object(top); if (int(byte[pos]/16)!=13) exit 2
            nkeys=length_at(pos); refs=data; if (refs+2*nkeys*rw>table) exit 2
            for (k=0;k<nkeys;k++) {
                if (string_at(object(number(refs+k*rw,rw)),0)=="CFBundleExecutable") {
                    if (found++) exit 2
                    value=string_at(object(number(refs+(nkeys+k)*rw,rw)),1)
                }
            }
            if (!found) exit 1
            print value
        }'
}

# As for binary plists, only a direct member of the root dictionary counts.
# Split on tags rather than lines: plists may be compact or pretty-printed.
parse_xml_bundle_executable() {
    plist_awk 'BEGIN { RS="<" }
        NR==1 { next }
        close_value && $0 !~ /^\/string>/ { bad=1; exit }
        { close_value=0 }
        /^!--/ { comment=1 }
        comment { if (index($0,"-->")) comment=0; next }
        /^\?xml[[:space:]]|^!DOCTYPE plist[[:space:]]/ { next }
        {
            end=index($0,">"); if (!end) { bad=1; exit }
            tag=substr($0,1,end-1); text=substr($0,end+1)
            if (tag ~ /^plist([[:space:]]|$)/ || tag=="/plist") next
            if (tag=="/key" && pending) next
            if (pending) {
                if (tag!="string" || text !~ /^[A-Za-z0-9._ -]+$/ || length(text)>255 || found++) { bad=1; exit }
                value=text; pending=0; close_value=1
            }
            if (tag=="dict" || tag=="array") {
                if (!depth && (root++ || tag!="dict")) { bad=1; exit }
                container[++depth]=tag; next
            }
            if (tag=="/dict" || tag=="/array") {
                if (!depth || container[depth--]!=substr(tag,2)) { bad=1; exit }; next
            }
            if (depth==1 && tag=="key" && text=="CFBundleExecutable") pending=1
            if (!depth && tag=="dict/") root++
        }
        END { if (bad || comment || depth || pending || root!=1) exit 2; if (!found) exit 1; print value }' "$1"
}

bundle_mode=0
BUNDLE_DIR=
if [ "$#" -eq 0 ]; then
    APP=aidoku
    NAME=Aidoku
elif [ "$#" -eq 1 ]; then
    case "$1" in
        aidoku)  APP=aidoku; NAME=Aidoku ;;
        yattee)  APP=yattee; NAME=Yattee ;;
        feather) APP=feather; NAME=Feather ;;
        *.app)
            valid_bundle_name "$1" || usage
            bundle_mode=1
            BUNDLE_DIR=$1
            ;;
        *) usage ;;
    esac
elif [ "$#" -eq 2 ] && [ "$1" = --bundle ]; then
    valid_bundle_name "$2" || die "invalid bundle name: $2"
    bundle_mode=1
    BUNDLE_DIR=$2
else
    usage
fi

cd "$DIR" || exit 1
if [ "$bundle_mode" = 0 ]; then
    EXE="$NAME.app/$NAME"
    # A missing selection must leave the current session, log and home untouched.
    [ ! -L "$NAME.app" ] || die "symlinked app bundle: $DIR/$NAME.app"
    for file in "$NAME.app/Info.plist" "$EXE"; do
        if [ ! -f "$file" ] || [ -L "$file" ]; then
            echo "launch.sh: missing staged file: $DIR/$file" >&2
            exit 1
        fi
    done
else
    if [ -L "$BUNDLE_DIR" ] || [ ! -d "$BUNDLE_DIR" ]; then
        die "missing or symlinked app bundle: $DIR/$BUNDLE_DIR"
    fi
    if [ -L "$BUNDLE_DIR/Info.plist" ] || [ ! -f "$BUNDLE_DIR/Info.plist" ]; then
        die "missing or symlinked Info.plist: $DIR/$BUNDLE_DIR/Info.plist"
    fi
    stem=${BUNDLE_DIR%.app}
    plist="$BUNDLE_DIR/Info.plist"
    [ "$(stat -c %s "$plist")" -le 1048576 ] || die 'Info.plist exceeds 1 MiB'
    if [ "$(od -An -tx1 -N8 "$plist" | tr -d ' \n')" = 62706c6973743030 ]; then
        exec_name=$(parse_binary_bundle_executable "$plist")
    else
        exec_name=$(parse_xml_bundle_executable "$plist")
    fi
    parse_rc=$?
    if [ "$parse_rc" = 0 ]; then
        case "$exec_name" in
            ''|.|..|.*|-*|*/*|*..*|' '*|*' '|*[!0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz._' '-]*)
                die "invalid CFBundleExecutable in $DIR/$BUNDLE_DIR/Info.plist" ;;
        esac
        EXE="$BUNDLE_DIR/$exec_name"
        if [ -L "$EXE" ] || [ ! -f "$EXE" ]; then
            die "missing or symlinked bundle executable: $DIR/$EXE"
        fi
    elif [ "$parse_rc" = 1 ]; then
        EXE="$BUNDLE_DIR/$stem"
        if [ -L "$EXE" ] || [ ! -f "$EXE" ] || [ ! -x "$EXE" ]; then
            die "missing or non-executable bundle binary: $DIR/$EXE"
        fi
    else
        die "invalid CFBundleExecutable in $DIR/$BUNDLE_DIR/Info.plist"
    fi
    slug=$(printf '%s' "$stem" | LC_ALL=C tr 'ABCDEFGHIJKLMNOPQRSTUVWXYZ' 'abcdefghijklmnopqrstuvwxyz')
    [ -n "$slug" ] || die "invalid bundle name: $BUNDLE_DIR"
    APP="bundle-$slug"
fi

lt_mark bundle_parsed
# Only an operator-selected, private release can change a normal Launch button.
# The selector is a digest, never a shell fragment, executable path or UID.
gpu=0
trustd=0
playback=0
loader=./ioswine-loader
case "${IOSWINE_TRUSTD-0}" in
    ''|0) trustd=0 ;;
    1) trustd=1 ;;
    *) die 'invalid IOSWINE_TRUSTD (expected 0 or 1)' ;;
esac
case "${IOSWINE_YATTEE_PLAYBACK-0}" in
    ''|0) ;;
    1) [ "$APP" != yattee ] || playback=1 ;;
    *) die 'invalid IOSWINE_YATTEE_PLAYBACK (expected 0 or 1)' ;;
esac
# GLES-only (no AAudio) for OpenGL ES apps. auto: Telegram.app when the selected
# candidate ships a verified engine; 1: required for any app; 0: never.
gles=0
gles_req=0
case "${IOSWINE_GLES-auto}" in
    ''|auto) [ "$BUNDLE_DIR" != Telegram.app ] || gles=1 ;;
    0) ;;
    1) gles=1; gles_req=1 ;;
    *) die 'invalid IOSWINE_GLES (expected auto, 0 or 1)' ;;
esac
# AAudio + MediaCodec helpers for GPU sessions (default OFF until live video is
# verified on zeus). auto: enable whenever the
# selected candidate ships the verified helper; 1: required; 0: never.
audio=0
audio_req=0
case "${IOSWINE_AUDIO-0}" in
    ''|auto) audio=1 ;;
    0) ;;
    1) audio=1; audio_req=1 ;;
    *) die 'invalid IOSWINE_AUDIO (expected auto, 0 or 1)' ;;
esac
vdec=0
vdec_req=0
case "${IOSWINE_VDEC-0}" in
    ''|auto) vdec=1 ;;
    0) ;;
    1) vdec=1; vdec_req=1 ;;
    *) die 'invalid IOSWINE_VDEC (expected auto, 0 or 1)' ;;
esac
[ "$playback" = 0 ] || { gles=1; gles_req=1; audio=1; audio_req=1; vdec=1; }
# Only the launcher's private sockets and the packaged engine may reach a guest.
unset IOSWINE_YATTEE_PLAYBACK IOSWINE_GLES IOSWINE_AUDIO IOSWINE_VDEC \
    IOSWINE_GLES_PLUGIN IOSWINE_GLES_HELPER_SOCK IOSWINE_AUDIO_SOCK IOSWINE_AUDIO_REMOTEIO IOSWINE_VDEC_SOCK
case "${IOSWINE_CLIPBOARD_BRIDGE-0}" in
    ''|0) clipboard=0 ;;
    1) clipboard=1 ;;
    *) die 'invalid IOSWINE_CLIPBOARD_BRIDGE (expected 0 or 1)' ;;
esac
unset IOSWINE_CLIPBOARD_BRIDGE IOSWINE_CLIPBOARD_UID IOSWINE_CLIPBOARD_SOCKET
# Presenter Settings arrive as fixed spellings; anything else fails here,
# before an existing guest, the log, a home or SELinux is touched.
force_cpu=0
case "${IOSWINE_RENDERER-}" in
    ''|auto|gpu) ;;
    cpu) force_cpu=1 ;;
    *) die 'invalid IOSWINE_RENDERER (expected auto, gpu or cpu)' ;;
esac
unset IOSWINE_RENDERER
case "${IOSWINE_SCREEN-}" in
    '') unset IOSWINE_SCREEN ;;
    1080x2400@3|1440x3200@4) export IOSWINE_SCREEN ;;
    *) die 'invalid IOSWINE_SCREEN (expected 1080x2400@3 or 1440x3200@4)' ;;
esac
case "${IOSWINE_LIQUID_GLASS-}" in
    ''|0|1) ;;
    *) die 'invalid IOSWINE_LIQUID_GLASS (expected 0 or 1)' ;;
esac
debug_trace=0
case "${IOSWINE_DEBUG_TRACE-0}" in
    ''|0) debug_trace=0 ;;
    1) debug_trace=1 ;;
    *) die 'invalid IOSWINE_DEBUG_TRACE (expected 0 or 1)' ;;
esac
unset IOSWINE_DEBUG_TRACE
case "${IOSWINE_TOUCH_TRACE:-$debug_trace}" in
    0) touch_trace=0 ;;
    1) touch_trace=1 ;;
    *) die 'invalid IOSWINE_TOUCH_TRACE (expected 0 or 1)' ;;
esac
case "${IOSWINE_CA_SCENE_TRACE:-$debug_trace}" in
    0) ca_scene_trace=0 ;;
    1) ca_scene_trace=1 ;;
    *) die 'invalid IOSWINE_CA_SCENE_TRACE (expected 0 or 1)' ;;
esac
# WebKit apps: auto (default) = staged bundles whose executable or embedded
# frameworks link WebKit; 1 = any app; 0 = kill switch (root guest, no WebKit).
case "${IOSWINE_WEBKIT-auto}" in
    ''|auto) webkit_req=auto ;;
    0) webkit_req=0 ;;
    1) webkit_req=1 ;;
    *) die 'invalid IOSWINE_WEBKIT (expected auto, 0 or 1)' ;;
esac
# Never 0, an app UID, the presenter, trustd (282) or vendor_qti_diag (2901).
case "${IOSWINE_GUEST_UID-}" in
    '') webkit_uids='2990 2000' ;;
    2990|2000) webkit_uids=$IOSWINE_GUEST_UID ;;
    *) die 'invalid IOSWINE_GUEST_UID (expected 2990 or 2000)' ;;
esac
unset IOSWINE_WEBKIT IOSWINE_GUEST_UID
dsc_dir="$DIR/dsc"
# An administrator may install prepare-dsc's atomic, slide-zero view here.
# Its main header is a hard link to THIS extraction; a replaced IPSW must not
# silently select a stale prepared set. No caller-supplied path reaches trustd.
prepared_dsc="$dsc_dir/ioswine-plain-v1"
if [ -d "$prepared_dsc" ] && [ "$(readlink -f "$prepared_dsc")" = "$prepared_dsc" ] &&
    [ "$(stat -c %u:%a "$prepared_dsc")" = "$STAGE_OWNER:755" ] &&
    [ ! -L "$prepared_dsc/dyld_shared_cache_arm64e" ] &&
    [ "$prepared_dsc/dyld_shared_cache_arm64e" -ef "$dsc_dir/dyld_shared_cache_arm64e" ]; then
    dsc_dir=$prepared_dsc
fi
has_selected=0
if [ -e "$GPU_DIR/selected" ] || [ -L "$GPU_DIR/selected" ]; then has_selected=1; fi
# IOSWINE_RENDERER=cpu keeps software rendering (gpu=0), while still reusing a
# verified selected candidate's loader, kernel, TLS table and trustd runtime.
if [ "$force_cpu" = 0 ] && [ "$has_selected" = 1 ]; then gpu=1; fi
[ "$playback" = 0 ] || [ "$gpu" = 1 ] || die 'Yattee playback requires a selected classic GPU candidate'
[ "$gles_req" = 0 ] || [ "$gpu" = 1 ] || die 'OpenGL ES requires a selected classic GPU candidate'
[ "$audio_req" = 0 ] || [ "$gpu" = 1 ] || die 'AAudio requires a selected classic GPU candidate'
[ "$vdec_req" = 0 ] || [ "$gpu" = 1 ] || die 'MediaCodec requires a selected classic GPU candidate'
[ "$gpu" = 1 ] || { gles=0; audio=0; vdec=0; }
[ "$clipboard" = 0 ] || [ "$gpu" = 1 ] || die 'Clipboard Sync requires a selected classic GPU candidate'
if [ "$gpu" = 1 ] || [ "$trustd" = 1 ] || [ "$has_selected" = 1 ]; then export PATH=/system/bin; fi
launcher_lock=
if [ -d "$GPU_DIR" ] && [ ! -L "$GPU_DIR" ] && [ "$(stat -c %u:%a "$GPU_DIR")" = "$STAGE_OWNER:700" ] &&
    [ -f "$BB" ] && [ ! -L "$BB" ] && [ -x "$BB" ]; then
    case $(stat -c %u:%a "$BB") in
        "$STAGE_OWNER":[57][0145][0145])
            # Keep the open file description through teardown. Classic launches
            # may share it; an opt-out racing a GPU startup cannot kill its guest.
            # mksh may close high fds on exec, so present the lock fd as stdin.
            exec 9<"$GPU_DIR" || exit 1
            if [ "$gpu" = 1 ]; then lock=-x; else lock=-s; fi
            "$BB" flock "$lock" -n 0 <&9 || die 'another GPU launch or guest is running'
            launcher_lock=$lock;;
        *) [ "$gpu" = 0 ] && [ "$has_selected" = 0 ] || die 'protected KernelSU BusyBox required';;
    esac
elif [ "$gpu" = 1 ] || [ "$has_selected" = 1 ]; then
    die 'protected GPU store and KernelSU BusyBox required'
fi
lt_mark lock_acquired
candidate_verified=0
candidate_trustd=0
trust_verify_pid=
if [ "$gpu" = 1 ] || [ "$has_selected" = 1 ]; then
    if [ "$gpu" = 1 ]; then
        scanout_credits=2
        case "${IOSWINE_SCANOUT_CREDITS-2}" in
            1) scanout_credits=1 ;;
            ''|2) scanout_credits=2 ;;
            *) die 'invalid IOSWINE_SCANOUT_CREDITS (expected 1 or 2)' ;;
        esac
    fi
    [ -f "$GPU_DIR/selected" ] && [ ! -L "$GPU_DIR/selected" ] &&
        [ "$(stat -c %u:%a:%s "$GPU_DIR/selected")" = "$STAGE_OWNER:600:65" ] || die 'invalid GPU selector'
    IFS= read -r digest < "$GPU_DIR/selected" || die 'invalid GPU selector'
    case "$digest" in *[!0123456789abcdef]*) die 'invalid GPU selector';; esac
    [ "${#digest}" = 64 ] || die 'invalid GPU selector'
    candidate="$GPU_DIR/$digest"
    [ "$(readlink -f "$candidate")" = "$candidate" ] &&
        [ "$(stat -c %u:%a "$candidate")" = "$STAGE_OWNER:700" ] || die 'unprotected GPU candidate'
    f="$candidate/SHA256SUMS"
    [ -f "$f" ] && [ -s "$f" ] && [ "$(readlink -f "$f")" = "$f" ] || die 'invalid GPU candidate: SHA256SUMS'
    case $(stat -c %u:%a "$f") in
        "$STAGE_OWNER":[46][04][04]) ;;
        *) die 'unprotected GPU candidate manifest' ;;
    esac
    # Hash every listed file while the remaining metadata checks and the
    # presenter queries run; both must pass before anything is used.
    (cd "$candidate" && exec sha256sum -c SHA256SUMS >/dev/null) &
    verify_pid=$!
    # The trustd stage hash (when it has a manifest) overlaps the same work.
    if [ "$trustd" = 1 ] && [ -f "$TRUST_DIR/SHA256SUMS" ] && [ ! -L "$TRUST_DIR/SHA256SUMS" ]; then
        (cd "$TRUST_DIR" && exec sha256sum -c SHA256SUMS >/dev/null) &
        trust_verify_pid=$!
    fi
    if [ "$gpu" = 1 ]; then
        core_files="ioswine-loader libsystem_kernel.dylib tls_sites.bin $BUNDLE/Info.plist $BUNDLE/IOSwineMetal android/metal-helper android/turnip.so android/ioswine-surface.apk"
    else
        core_files="ioswine-loader libsystem_kernel.dylib tls_sites.bin"
    fi
    in_candidate() { for file do set -- "$@" "$candidate/$file"; shift; done; check_files "$STAGE_OWNER:[4567][045][045]" "$@"; }
    if ! in_candidate $core_files; then
        if [ "$cf_why" = invalid ]; then die "invalid GPU candidate: ${cf_bad#"$candidate/"}"; fi
        die "unprotected GPU candidate file: ${cf_bad#"$candidate/"}"
    fi
    manifest_has_all $core_files || die "unverified GPU candidate file: $mh_bad"
    [ -x "$candidate/ioswine-loader" ] || die 'invalid GPU executable or driver permissions'
    if [ "$gpu" = 1 ]; then
        [ "$(stat -c %u:%a "$candidate/android/metal-helper" "$candidate/android/turnip.so")" = \
            "$STAGE_OWNER:555$LF$STAGE_OWNER:444" ] || die 'invalid GPU executable or driver permissions'
    fi
    [ -d "$DIR/root/System/Library" ] && [ -f "$dsc_dir/dyld_shared_cache_arm64e" ] || die 'missing installed guest resources or DSC'
    manifest=$(sha256sum "$candidate/SHA256SUMS") && [ "${manifest%% *}" = "$digest" ] || die 'GPU candidate checksum mismatch'
    if [ "$gpu" = 1 ]; then
        if [ "$playback" = 1 ]; then
            for file in "$GLES_BUNDLE/Info.plist" "$GLES_BUNDLE/IOSwineGLEngine" android/gles-helper android/audio-helper; do
                case "$file" in */Info.plist) mode=400 ;; */IOSwineGLEngine) mode=500 ;; *) mode=555 ;; esac
                check_optional_meta "$file" "$mode" 'Yattee playback'
            done
        fi
        if [ "$playback" = 0 ] && [ "$gles" = 1 ]; then
            if [ "$gles_req" = 1 ] || { manifest_has "$GLES_BUNDLE/IOSwineGLEngine" && manifest_has android/gles-helper; }; then
                for file in "$GLES_BUNDLE/Info.plist" "$GLES_BUNDLE/IOSwineGLEngine" android/gles-helper; do
                    case "$file" in */Info.plist) mode=400 ;; */IOSwineGLEngine) mode=500 ;; *) mode=555 ;; esac
                    check_optional_meta "$file" "$mode" 'OpenGL ES'
                done
            else
                gles=0
            fi
        fi
        if [ "$playback" = 0 ] && [ "$audio" = 1 ]; then
            if [ "$audio_req" = 1 ] || manifest_has android/audio-helper; then
                check_optional_meta android/audio-helper 555 'AAudio'
            else
                audio=0
            fi
        fi
        if [ "$vdec" = 1 ]; then
            if [ "$vdec_req" = 1 ] || manifest_has android/vdec-helper; then
                check_optional_meta android/vdec-helper 555 'MediaCodec'
            else
                vdec=0
            fi
        fi
        if [ "$clipboard" = 1 ]; then check_optional_meta "$PASTED" 500 'Clipboard Sync'; fi
    fi
    if [ "$trustd" = 1 ] && manifest_has android/trust-broker && manifest_has trustd/daemon.dylib; then
        check_optional_meta android/trust-broker 500 'trustd'
        check_optional_meta trustd/daemon.dylib 400 'trustd'
        candidate_trustd=1
    fi
    lt_mark verify_started
fi
query_presenter() {
    user=$("$BB" timeout 5 "$CMD" activity get-current-user) || die 'cannot identify Android user'
    case "$user" in ''|*[!0-9]*|0?*) die 'invalid Android user';; esac
    [ "${#user}" -le 5 ] || die 'invalid Android user'
    package=org.ioswine.surface
    records=$("$BB" timeout 5 "$CMD" package list packages -U --user "$user" "$package") || die 'cannot query presenter UID'
    # The package filter is a substring search; accept exactly one exact record
    # and only an ordinary application UID in this Android user's namespace.
    presenter_uid=$(printf '%s\n' "$records" | "$BB" awk -v pkg="package:$package" -v user="$user" '
        $1 == pkg { n++; uid=substr($2,5); app=uid%100000;
                    ok=NF==2 && $2 ~ /^uid:[1-9][0-9]*$/ && uid+0<=2147483647 &&
                       int(uid/100000)==user && app>=10000 && app<=19999 }
        END { if (n!=1 || !ok) exit 1; printf "%.0f\n", uid }') || die 'missing or ambiguous presenter UID'
    apk=$("$BB" timeout 5 "$CMD" package path --user "$user" "$package") || die 'cannot query installed presenter APK'
    case "$apk" in *'
'*) die 'ambiguous presenter APK';; package:/*/base.apk) ;; *) die 'invalid presenter APK';; esac
    installed_sum=$(sha256sum "${apk#package:}") &&
        grep -Fxq "${installed_sum%% *}  android/ioswine-surface.apk" "$candidate/SHA256SUMS" ||
        die 'installed presenter is not the selected scanout APK'
    printf '%s\n' "$presenter_uid"
}
query_ok=1
if [ "$gpu" = 1 ]; then
    presenter_uid=$(query_presenter) || query_ok=0
    lt_mark presenter_queried
fi
if [ "$gpu" = 1 ] || [ "$has_selected" = 1 ]; then
    wait "$verify_pid" || die 'GPU candidate checksum mismatch'
    [ "$query_ok" = 1 ] || exit 1
    candidate_verified=1
    loader="$candidate/ioswine-loader"
fi
lt_mark verify_done
if [ "$gpu" != 1 ]; then
    unset IOSWINE_CA_LAYERS IOSWINE_CA_LAYER_OUTPUT IOSWINE_METAL_PLUGIN IOSWINE_METAL_HELPER_SOCK IOSWINE_METAL_SCANOUT IOSWINE_SCANOUT_CREDITS
    if [ "$candidate_verified" = 1 ]; then
        export IOSWINE_LSK="$candidate/libsystem_kernel.dylib" IOSWINE_TLS="$candidate/tls_sites.bin"
    fi
fi

if [ "$trustd" = 1 ]; then
    [ -f "$BB" ] && [ ! -L "$BB" ] && [ -x "$BB" ] || die 'protected KernelSU BusyBox required for IOSWINE_TRUSTD'
    case $(stat -c %u:%a "$BB") in
        "$STAGE_OWNER":[57][0145][0145]) ;;
        *) die 'protected KernelSU BusyBox required for IOSWINE_TRUSTD' ;;
    esac
    # Android ships unshare as a toybox applet. Keep argv[0] as "unshare"
    # for dispatch, but validate the executable behind the system link.
    unshare_bin=$(readlink -f "$UNSHARE") || die 'unshare required for IOSWINE_TRUSTD'
    case "$unshare_bin" in "$UNSHARE"|"${UNSHARE%/*}/toybox") ;; *) die 'unexpected unshare target';; esac
    [ -f "$unshare_bin" ] && [ -x "$unshare_bin" ] || die 'unshare required for IOSWINE_TRUSTD'
    case $(stat -c %u:%a "$unshare_bin") in
        "$STAGE_OWNER":[57][0145][0145]) ;;
        *) die 'unprotected unshare executable';;
    esac
    [ -d "$TRUST_DIR" ] && [ ! -L "$TRUST_DIR" ] && [ "$(readlink -f "$TRUST_DIR")" = "$TRUST_DIR" ] &&
        [ "$(stat -c %u:%a "$TRUST_DIR")" = "$STAGE_OWNER:700" ] || die 'unprotected trustd stage'
    [ -d "$TRUST_STATE_DIR" ] && [ ! -L "$TRUST_STATE_DIR" ] && [ "$(readlink -f "$TRUST_STATE_DIR")" = "$TRUST_STATE_DIR" ] &&
        [ "$(stat -c %u:%a "$TRUST_STATE_DIR")" = "$TRUST_STATE_OWNER:700" ] || die 'invalid trustd-state directory'
    f="$TRUST_DIR/usr/libexec/trustd"
    [ -f "$f" ] && [ ! -L "$f" ] && [ -x "$f" ] && [ "$(readlink -f "$f")" = "$f" ] || die 'invalid trustd executable: usr/libexec/trustd'
    case $(stat -c %u:%a "$f") in
        "$STAGE_OWNER":[57][0145][0145])
            if [ "$STAGE_OWNER" = 0 ]; then
                case $(stat -c %a "$f") in
                    [57][0145]5) ;;
                    *) die 'invalid trustd permissions: usr/libexec/trustd' ;;
                esac
            fi ;;
        *) die 'invalid trustd permissions: usr/libexec/trustd' ;;
    esac
    if [ "$candidate_trustd" = 1 ]; then
        trust_broker_bin="$candidate/android/trust-broker"
        trust_daemon_lsk="$candidate/trustd/daemon.dylib"
    else
        f="$TRUST_DIR/ioswine-trust-broker-android"
        [ -f "$f" ] && [ ! -L "$f" ] && [ -x "$f" ] && [ "$(readlink -f "$f")" = "$f" ] || die 'invalid trustd executable: ioswine-trust-broker-android'
        case $(stat -c %u:%a "$f") in
            "$STAGE_OWNER":[57][0145][0145]) ;;
            *) die 'invalid trustd permissions: ioswine-trust-broker-android' ;;
        esac
        f="$TRUST_DIR/daemon.dylib"
        [ -f "$f" ] && [ ! -L "$f" ] && [ -s "$f" ] && [ "$(readlink -f "$f")" = "$f" ] || die 'invalid trustd daemon.dylib'
        case $(stat -c %u:%a "$f") in
            "$STAGE_OWNER":[4567][045][045]) ;;
            *) die 'invalid trustd daemon.dylib permissions' ;;
        esac
        trust_broker_bin="$TRUST_DIR/ioswine-trust-broker-android"
        trust_daemon_lsk="$TRUST_DIR/daemon.dylib"
    fi
    tb_dir="$TRUST_DIR/$TRUST_BUNDLE"
    [ -d "$tb_dir" ] && [ ! -L "$tb_dir" ] && [ "$(readlink -f "$tb_dir")" = "$tb_dir" ] &&
        [ -d "$tb_dir/Anchors" ] && [ ! -L "$tb_dir/Anchors" ] || die 'missing trustd Certificates.bundle'
    case $(stat -c %u:%a "$tb_dir") in
        "$STAGE_OWNER":[57][0145][0145])
            if [ "$STAGE_OWNER" = 0 ]; then
                case $(stat -c %a "$tb_dir") in
                    [57][0145]5) ;;
                    *) die 'invalid trustd Certificates.bundle permissions' ;;
                esac
            fi ;;
        *) die 'invalid trustd Certificates.bundle permissions' ;;
    esac
    # A root stage must leave the bundle readable by the jailed trustd UID.
    if [ "$STAGE_OWNER" = 0 ]; then bf_pat='0:[4567][045][45]'; else bf_pat="$STAGE_OWNER:[4567][045][045]"; fi
    in_bundle() { for bf do set -- "$@" "$tb_dir/$bf"; shift; done; check_files "$bf_pat" "$@"; }
    if ! in_bundle Info.plist Anchors.plist certsIndex.data certsTable.data valid.sqlite3 CertificatePinning.plist TrustedCTLogs.plist; then
        if [ "$cf_why" = invalid ]; then die "missing trustd bundle file: ${cf_bad#"$tb_dir/"}"; fi
        die "invalid trustd bundle file permissions: ${cf_bad#"$tb_dir/"}"
    fi
    if [ -e "$TRUST_DIR/SHA256SUMS" ] || [ -L "$TRUST_DIR/SHA256SUMS" ]; then
        f="$TRUST_DIR/SHA256SUMS"
        [ -f "$f" ] && [ ! -L "$f" ] && [ -s "$f" ] && [ "$(readlink -f "$f")" = "$f" ] || die 'invalid trustd stage manifest'
        case $(stat -c %u:%a "$f") in
            "$STAGE_OWNER":[46][04][04]) ;;
            *) die 'unprotected trustd stage manifest' ;;
        esac
        if [ -n "$trust_verify_pid" ]; then
            wait "$trust_verify_pid" || die 'trustd stage checksum mismatch'
        else
            (cd "$TRUST_DIR" && sha256sum -c SHA256SUMS >/dev/null) || die 'trustd stage checksum mismatch'
        fi
    fi
    if [ "$candidate_verified" = 1 ]; then
        trust_loader="$candidate/ioswine-loader"
        trust_tls="$candidate/tls_sites.bin"
    else
        trust_loader="$DIR/ioswine-loader"
        trust_tls="$DIR/tls_sites.bin"
    fi
    [ -x "$trust_loader" ] && [ -f "$trust_tls" ] && [ -s "$trust_tls" ] &&
        [ -d "$DIR/root/System/Library" ] && [ -f "$dsc_dir/dyld_shared_cache_arm64e" ] ||
        die 'missing installed guest resources, loader, tls_sites.bin or DSC for IOSWINE_TRUSTD'
else
    unset IOSWINE_TRUST_SOCK IOSWINE_TRUST_BRIDGE_SOCK IOSWINE_TRUST_LAUNCH
fi

lt_mark trust_checked
APP_HOME="$DIR/home/$APP"
# Aidoku restores previously observed push geometry. Feather's presented
# form asks the SwiftUI owner for its size before repairing a collapsed host.
case "$APP" in
    aidoku) export IOSWINE_SNAPSHOT_NAV_RECOVERY="${IOSWINE_SNAPSHOT_NAV_RECOVERY:-1}" ;;
    feather) export IOSWINE_SNAPSHOT_NAV_RECOVERY="${IOSWINE_SNAPSHOT_NAV_RECOVERY:-sheet}" ;;
esac
mkdir -p "$APP_HOME/tmp" "$APP_HOME/Documents" "$APP_HOME/Library/Application Support" \
    "$APP_HOME/Library/Caches" "$APP_HOME/Library/Preferences" "$APP_HOME/Library/SharedResources" || exit 1

# The dylib path is a NUL-terminated load command string before any code.
# Read only the header and load commands of a thin 64-bit Mach-O; anything
# else (fat, unexpected magic) keeps the 4 MiB prefix scan.
macho_cmds_len() {
    set -- $(od -An -tu4 -N24 "$1" 2>/dev/null)
    if [ "${1-}" = 4277009103 ] && [ "${6:-0}" -gt 0 ] 2>/dev/null && [ "$6" -le 4194272 ]; then
        echo $(($6 + 32))
    else
        echo 4194304
    fi
}
links_webkit() {
    for bin in "$EXE" "$BUNDLE_DIR"/Frameworks/*.framework; do
        case "$bin" in *.framework) name=${bin##*/}; bin="$bin/${name%.framework}" ;; esac
        [ -f "$bin" ] && [ ! -L "$bin" ] || continue
        head -c "$(macho_cmds_len "$bin")" "$bin" | tr '\000' '\n' | LC_ALL=C grep -qF "$WEBKIT_LINK" && return 0
    done
    return 1
}

# Prove the exact drop the guest will get: identity, no usable capabilities
# (inheritable bits grant nothing without file capabilities), the installed
# sysroot/DSC/bundle readable, and the private stores unreachable.
guest_uid_ok() {
    "$BB" setuidgid "$1:$INET_GID" "$SH_BIN" -c '
        [ "$(id -u)" = "$1" ] && [ "$(id -g)" = "$2" ] || exit 1
        while read -r key value; do
            case "$key" in CapPrm:|CapEff:|CapAmb:) case "$value" in *[!0]*) exit 1 ;; esac ;; esac
        done < /proc/self/status
        [ -x "$3" ] && [ -r "$4" ] && [ -r "$5" ] && [ -x "$6" ] && [ ! -x "$7" ] && [ ! -x "$8" ]
    ' _ "$1" "$INET_GID" "$DIR/root/System/Library" "$dsc_dir/dyld_shared_cache_arm64e" "$EXE" "$DIR/home" \
        "$GPU_DIR" "$TRUST_STATE_DIR" </dev/null >/dev/null 2>&1
}

webkit_gate() {
    [ "$candidate_verified" = 1 ] || { webkit_why=no-candidate; return 1; }
    manifest_has WebKitHelper && manifest_has "$WEBKIT_BRIDGE" || { webkit_why=legacy-candidate; return 1; }
    check_optional_meta WebKitHelper 500 WebKit
    check_optional_meta "$WEBKIT_BRIDGE" 400 WebKit
    if [ -d "$DIR/home" ] && [ ! -L "$DIR/home" ] && [ "$(stat -c %u "$DIR/home")" = "$STAGE_OWNER" ]; then
        chmod 0711 "$DIR/home" || { webkit_why=home-mode; return 1; }
    fi
    for uid in $webkit_uids; do
        if guest_uid_ok "$uid"; then guest_uid=$uid; return 0; fi
    done
    webkit_why=no-guest-uid
    return 1
}

webkit=0 guest_uid= webkit_why= webkit_note=
if [ "$webkit_req" = 1 ] || { [ "$bundle_mode" = 1 ] && links_webkit; }; then
    if [ "$webkit_req" = 0 ]; then webkit_why=kill-switch
    elif webkit_gate; then webkit=1
    fi
    if [ "$webkit" = 1 ]; then webkit_note="webkit: enabled uid=$guest_uid gid=$INET_GID app=$APP"
    else webkit_note="webkit: disabled reason=$webkit_why app=$APP"; fi
fi
lt_mark webkit_gated
supervised=0
if [ "$gpu" = 1 ] || [ "$trustd" = 1 ] || [ "$webkit" = 1 ]; then supervised=1; fi
# The CPU renderer loses the Settings list with Solarium enabled. Keep the
# tested appearance by default; allow the experimental Glass path explicitly.
if [ "$gpu" = 1 ]; then
    export IOSWINE_LIQUID_GLASS=0
    enabled=":${FEATUREFLAGS_ENABLED-}:"
    while [ "${enabled#*:SwiftUI/Solarium:}" != "$enabled" ]; do
        enabled=${enabled%%:SwiftUI/Solarium:*}:${enabled#*:SwiftUI/Solarium:}
    done
    enabled=${enabled#:}; export FEATUREFLAGS_ENABLED=${enabled%:}
    case ":${FEATUREFLAGS_DISABLED-}:" in *:SwiftUI/Solarium:*) ;; *)
        export FEATUREFLAGS_DISABLED="${FEATUREFLAGS_DISABLED:+$FEATUREFLAGS_DISABLED:}SwiftUI/Solarium";; esac
elif [ -z "${FEATUREFLAGS_ENABLED+x}${FEATUREFLAGS_DISABLED+x}" ]; then
    if [ "${IOSWINE_LIQUID_GLASS:-0}" = 1 ]; then
        export FEATUREFLAGS_ENABLED=SwiftUI/Solarium
    else
        export FEATUREFLAGS_DISABLED=SwiftUI/Solarium
    fi
fi
set --
if [ "${IOSWINE_LOCAL_KEYBOARD:-1}" = 1 ]; then
    case ":$FEATUREFLAGS_DISABLED:$FEATUREFLAGS_ENABLED:" in
        *:UIKit/keyboard_oop:*) ;;
        *) export FEATUREFLAGS_DISABLED="${FEATUREFLAGS_DISABLED:+$FEATUREFLAGS_DISABLED:}UIKit/keyboard_oop" ;;
    esac
    case ":$FEATUREFLAGS_DISABLED:$FEATUREFLAGS_ENABLED:" in
        *:UIKit/UIPreferences:*) ;;
        *) export FEATUREFLAGS_ENABLED="${FEATUREFLAGS_ENABLED:+$FEATUREFLAGS_ENABLED:}UIKit/UIPreferences" ;;
    esac
    export IOSWINE_KEYBOARD_LOCAL_TOUCH="${IOSWINE_KEYBOARD_LOCAL_TOUCH:-1}"
    set -- -_UIRemoteKeyboardsEnabled NO
fi
if [ "$playback" = 1 ]; then
    # Keep mpv selected if Yattee re-evaluates power/network after opening its player.
    # NSArgumentDomain overrides the user's stored profiles for this launch only.
    set -- "$@" -batteryCellularProfile hd720pMPVProfile -batteryNonCellularProfile hd720pMPVProfile \
        -chargingCellularProfile hd1080pMPVProfile -chargingNonCellularProfile hd1080pMPVProfile
fi

restore_selinux() {
    # A relaunch kills this run's loader; never flip back to Enforcing
    # while a newer run's loader is alive (presenter then cannot map the
    # memfd and the app reconnects forever).
    sleep 1
    pidof ioswine-loader >/dev/null 2>&1 && return
    setenforce 1 2>/dev/null || true
}

# Keep the PIDs of $@ that still run; poll up to $1 times 50 ms.
await_children() {
    sc_polls=$1
    shift
    sc_alive=$*
    while [ -n "$sc_alive" ] && [ "$sc_polls" -gt 0 ]; do
        sleep .05
        sc_polls=$((sc_polls - 1))
        sc_left=
        for sc_pid in $sc_alive; do
            if kill -0 "$sc_pid" 2>/dev/null; then sc_left="$sc_left $sc_pid"; fi
        done
        sc_alive=$sc_left
    done
}

# TERM every session child at once, allow 1 s together, then SIGKILL. Reap
# only children that exited: a task in uninterruptible sleep must not hang
# the teardown (its pending SIGKILL completes once its I/O returns).
stop_children() {
    sc_term=
    for sc_pid do
        if [ -n "$sc_pid" ] && kill -TERM "$sc_pid" 2>/dev/null; then sc_term="$sc_term $sc_pid"; fi
    done
    await_children 20 $sc_term
    sc_killed=$sc_alive
    for sc_pid in $sc_killed; do kill -KILL "$sc_pid" 2>/dev/null || :; done
    await_children 10 $sc_killed
    for sc_pid do
        [ -n "$sc_pid" ] || continue
        case " $sc_alive " in
            *" $sc_pid "*) echo "teardown: pid $sc_pid still exiting after SIGKILL" >> "$LOG" 2>/dev/null || : ;;
            *) wait "$sc_pid" 2>/dev/null || : ;;
        esac
    done
}

# A launcher SIGKILLed before its EXIT trap leaves its session trees and
# possibly orphans running from them. Runs only with the exclusive launcher
# lock, so no other session exists: signal only processes whose executable
# or working directory lies inside such a tree, then remove the trees.
stale_session_dir() {
    an='[A-Za-z0-9]'
    case "${1##*/}" in .iw[mtg].$an$an$an$an$an$an$an$an) ;; *) return 1 ;; esac
    [ -d "$1" ] && [ ! -L "$1" ]
}

sweep_stale_sessions() {
    sweep_note= stale=0
    for s in "$DIR"/.iwm.* "$DIR"/.iwt.* "$DIR"/.iwg.*; do
        if stale_session_dir "$s"; then stale=1; fi
    done
    [ "$stale" = 1 ] || return 0
    orphans=$(ls -l /proc/[0-9]*/exe /proc/[0-9]*/cwd 2>/dev/null | "$BB" awk -v d="$DIR/" '
        { i = index($0, " -> "); if (!i) next
          t = substr($0, i + 4); sub(/ [(]deleted[)]$/, "", t)
          if (index(t, d) != 1) next
          r = substr(t, length(d) + 1)
          if (r !~ /^[.]iw[mtg][.][A-Za-z0-9][A-Za-z0-9][A-Za-z0-9][A-Za-z0-9][A-Za-z0-9][A-Za-z0-9][A-Za-z0-9][A-Za-z0-9](\/|$)/) next
          j = index($0, "/proc/"); if (!j) next
          p = substr($0, j + 6); sub(/\/.*/, "", p)
          if (p ~ /^[0-9]+$/ && !seen[p]++) print p }')
    if [ -n "$orphans" ]; then
        kill -KILL $orphans 2>/dev/null || :
        await_children 20 $orphans
        sweep_note="stale session: killed orphan pids $(echo $orphans); "
    fi
    removed=
    for s in "$DIR"/.iwm.* "$DIR"/.iwt.* "$DIR"/.iwg.*; do
        stale_session_dir "$s" || continue
        find "$s" -type d -exec chmod u+w {} + 2>/dev/null || :
        rm -rf "$s" 2>/dev/null || :
        removed="$removed ${s##*/}"
    done
    sweep_note="${sweep_note}stale session: removed$removed"
}

archive_run() {
    end=$(date +%s 2>/dev/null || echo 0)
    duration=0
    if [ "$START_TS" -gt 0 ] 2>/dev/null && [ "$end" -ge "$START_TS" ] 2>/dev/null; then
        duration=$((end - START_TS))
    fi
    printf '=== ioswine launch exit=%d duration=%ds ===\n' "$1" "$duration" >> "$LOG"
    mkdir -p "$DIR/runs"
    archive="$DIR/runs/run-$START_TS"
    if [ "$gpu" = 1 ]; then archive="$archive-${run##*.}";
    elif [ "$trustd" = 1 ]; then archive="$archive-${trust_run##*.}"; fi
    cp "$LOG" "$archive.log" 2>/dev/null
    ls -1t "$DIR/runs"/run-*.log 2>/dev/null | tail -n +501 | while read -r f; do rm -f "$f"; done
}

finish_session() {
    status=$?
    trap '' INT TERM HUP QUIT USR1 USR2
    exec 8>&-  # EOF before teardown if startup failed before the go-token
    stop_children "$guest" "$trust_broker" "$trust_prep_pid" "$vdec_helper" "$audio_helper" "$gles_helper" "$helper"
    if [ -n "$START_TS" ] && [ -n "$trust_run" ] && [ -f "$trust_run/trustd.log" ]; then
        cat "$trust_run/trustd.log" >> "$LOG" 2>/dev/null || :
    fi
    [ -z "$trust_state" ] || rm -f "$trust_state/run/bridge.sock" 2>/dev/null || :
    if [ -n "$trust_run" ]; then
        chmod -R u+w "$trust_run" 2>/dev/null || :
        rm -rf "$trust_run"
    fi
    # Directories only: $run's executables are hard links into the candidate.
    [ -z "$run" ] || { find "$run" -type d -exec chmod u+w {} + 2>/dev/null || :; rm -rf "$run"; }
    [ -z "$gs" ] || { find "$gs" -type d -exec chmod u+w {} + 2>/dev/null || :; rm -rf "$gs"; }
    [ -z "$START_TS" ] || archive_run "$status"
    [ "$restore" = 0 ] || restore_selinux
}

session_checkpoint() {
    [ "$interrupted" = 0 ] || exit "$interrupted"
    # The Launch button's blocking process can itself be SIGKILLed. Detect
    # reparenting in its supervising child, even if the old PID was recycled.
    read -r _ _ _ owner _ < /proc/self/stat && [ "$owner" = "$launch_pid" ] || exit 143
}

# Mirror installed resource entries without modifying the old sysroot. Keep all
# ancestors of each staged bundle real directories for the loader's O_NOFOLLOW walk.
# One ln for all missing entries of a directory (each process costs ~10-25 ms).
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

stage_bundle() {
    mkdir -p "$IOSWINE_SYSROOT/$1" && ln "$candidate/$1/Info.plist" "$candidate/$1/$2" "$IOSWINE_SYSROOT/$1/"
}

init_supervisor_traps() {
    guest= helper= gles_helper= audio_helper= vdec_helper= trust_broker= trust_prep_pid= run= trust_run= trust_state= gs= START_TS= restore=0 interrupted=0
    trust_stage=0
    trap finish_session EXIT
    # Defer signals across mktemp and fork/$! assignments so every acquired
    # resource is known to the EXIT trap. The polling loops also check this flag.
    trap 'interrupted=130' INT USR1
    trap 'interrupted=143' TERM
    trap 'interrupted=129' HUP
    trap 'interrupted=131' QUIT USR2
    session_checkpoint
}

prepare_gpu() {
    run=$(mktemp -d "$DIR/.iwm.XXXXXXXX") || die 'cannot create private GPU session'
    export IOSWINE_SYSROOT="$run/root" IOSWINE_LSK="$candidate/libsystem_kernel.dylib" IOSWINE_TLS="$candidate/tls_sites.bin"
    mkdir -m 700 "$IOSWINE_SYSROOT" "$run/io" && stage_bundle "$BUNDLE" IOSwineMetal || die 'cannot stage Metal bundle'
    if [ "$gles" = 1 ]; then
        stage_bundle "$GLES_BUNDLE" IOSwineGLEngine || die 'cannot stage GLES bundle'
        ln "$candidate/android/gles-helper" "$run/" && mkdir -m 700 "$run/gles" &&
            chown "$presenter_uid:$presenter_uid" "$run/gles" || die 'cannot isolate GLES helper'
        export IOSWINE_GLES_PLUGIN=1 IOSWINE_GLES_HELPER_SOCK="$run/gles/iwg"
    fi
    if [ "$audio" = 1 ]; then
        ln "$candidate/android/audio-helper" "$run/" && mkdir -m 700 "$run/audio" &&
            chown "$presenter_uid:$presenter_uid" "$run/audio" || die 'cannot isolate AAudio helper'
        export IOSWINE_AUDIO_REMOTEIO=1 IOSWINE_AUDIO_SOCK="$run/audio/iswa"
    fi
    if [ "$vdec" = 1 ]; then
        ln "$candidate/android/vdec-helper" "$run/" && mkdir -m 700 "$run/vdec" &&
            chown "$presenter_uid:$presenter_uid" "$run/vdec" || die 'cannot isolate MediaCodec helper'
        export IOSWINE_VDEC_SOCK="$run/vdec/iwvd"
    fi
    if [ "$clipboard" = 1 ]; then
        mkdir -p "$IOSWINE_SYSROOT/${PASTED%/*}" && ln "$candidate/$PASTED" "$IOSWINE_SYSROOT/$PASTED" &&
            link_resources /usr && link_resources /usr/lib && link_resources /usr/lib/ioswine || die 'cannot stage Clipboard Sync runtime'
        export IOSWINE_CLIPBOARD_BRIDGE=1 IOSWINE_CLIPBOARD_UID="$presenter_uid"
    fi
    link_resources '' && link_resources /System && link_resources /System/Library &&
        link_resources /System/Library/Extensions || die 'cannot stage guest resources'
    # The helpers' Android UID can traverse the session and write its socket/cache
    # directories. Executables and driver remain read-only, root-owned hard links.
    ln "$candidate/android/metal-helper" "$run/helper" && ln "$candidate/android/turnip.so" "$run/turnip.so" &&
        chown "$presenter_uid:$presenter_uid" "$run/io" && chgrp "$presenter_uid" "$run" && chmod 0710 "$run" || die 'cannot isolate GPU helper'
    # The UIWindow scene owns the one whole-window IWC layer. A guest Metal
    # view can render with the plugin but must not scan its sublayer out over the whole app.
    export IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=scanout IOSWINE_METAL_PLUGIN=1 IOSWINE_METAL_SCANOUT=0
    export IOSWINE_METAL_HELPER_SOCK="$run/io/iwm" IOSWINE_SURFACE_SOCKET=ioswine-surface
    unset IOSWINE_PRESENTER_UID IOSWINE_VULKAN_HAL IOSWINE_SCANOUT_SOCKET IOSWINE_METAL_CACHE_DIR IOSWINE_VK_PIPELINE_CACHE IOSWINE_METAL_COMPILER IOSWINE_SCANOUT_CREDITS
    # Anchor creation in the locked, root-private candidate store. Only chown
    # a directory we just created; never repair a pre-existing path as root.
    cache_leaf="vk-cache-$digest-$presenter_uid"
    (
        cd /proc/self/fd/9 || exit 1
        if mkdir -m 700 "$cache_leaf" 2>/dev/null; then
            chown "$presenter_uid:$presenter_uid" "$cache_leaf" || exit 1
        fi
        [ ! -L "$cache_leaf" ] && [ -d "$cache_leaf" ] &&
            [ "$(stat -c %u:%g:%a "$cache_leaf")" = "$presenter_uid:$presenter_uid:700" ] || exit 1
        cd "$cache_leaf" || exit 1
        if [ -e pipeline.vkcache ] || [ -L pipeline.vkcache ]; then
            [ ! -L pipeline.vkcache ] && [ -f pipeline.vkcache ] &&
                [ "$(stat -c %u:%g:%a pipeline.vkcache)" = "$presenter_uid:$presenter_uid:600" ] || exit 1
        fi
    ) || die 'unprotected Metal cache'
    session_checkpoint
}

prepare_trustd() {
    trust_run=$(mktemp -d "$DIR/.iwt.XXXXXXXX") || die 'cannot create private trustd session'
    chmod 0700 "$trust_run" || die 'cannot protect trustd session'
    trust_state="$TRUST_STATE_DIR/$APP"
    d="$trust_run/daemon"
    export IOSWINE_TRUST_SOCK="$trust_run/app.sock"
    unset IOSWINE_TRUST_BRIDGE_SOCK IOSWINE_TRUST_LAUNCH
    # The copies and the jail skeleton (~15 processes) overlap the WebKit and
    # guest staging; start_trustd_broker waits for them. Only $trust_run's
    # contents and this app's trustd state are touched here.
    stage_trustd_files </dev/null & trust_prep_pid=$!
    session_checkpoint
}

stage_trustd_files() {
    # A background job: never run the supervisor's teardown from here.
    trap - EXIT INT TERM HUP QUIT USR1 USR2
    # Bind mounts preserve the source inode's mode. GPU candidates keep their
    # loader/TLS/daemon kernel owner-only; the jailed daemon runs as UID 282.
    cp "$trust_loader" "$trust_run/daemon-loader" && chmod 0555 "$trust_run/daemon-loader" &&
        cp "$trust_tls" "$trust_run/daemon-tls" && chmod 0444 "$trust_run/daemon-tls" &&
        cp "$trust_daemon_lsk" "$trust_run/daemon-kernel" && chmod 0444 "$trust_run/daemon-kernel" ||
        die 'cannot stage read-only trustd loader, TLS table and daemon kernel'
    mkdir -p "$trust_state/run" "$trust_state/tmp" "$trust_state/protected/trustd" \
        "$trust_state/preferences" "$trust_state/db/home/Documents" \
        "$trust_state/db/home/Library/Preferences" "$trust_state/db/home/Library/Caches" \
        "$trust_state/db/home/Library/SharedResources" \
        "$trust_state/db/home/Library/Application Support" || die 'cannot create trustd state layout'
    chmod 0700 "$trust_state" && chown -R "$TRUST_UID:$TRUST_UID" "$trust_state" || die 'cannot own trustd state'
    rm -f "$trust_state/run/bridge.sock"
    mkdir -p "$d/private/var" "$d/sysroot" "$d/dsc" "$d/proc/self/fd" "$d/dev" \
        "$d/usr/libexec" "$d/$TRUST_BUNDLE" || die 'cannot create trustd chroot skeleton'
    : > "$d/proc/self/maps"
    : > "$d/proc/self/smaps"
    for dev in null zero random urandom; do : > "$d/dev/$dev"; done
    : > "$d/loader"
    : > "$d/kernel"
    : > "$d/tls"
    : > "$d/usr/libexec/trustd"
    ln -s private/var "$d/var"
    ln -s var/tmp "$d/tmp"
    chmod 0555 "$d/private" "$d/dev" "$d/proc/self" "$d/proc" "$d/usr/libexec" "$d/usr" \
        "$d/System/Library/Security" "$d/System/Library" "$d/System" "$d" || die 'cannot lock trustd chroot dirs'
}

# Copy a manifest entry out of the root-only store and re-hash the copy, so
# the guest UID only ever maps bytes the manifest names.
# Copy manifest entries out of the root-only store and verify the copies, so
# the guest UID only ever maps bytes the manifest names. Pairs of REL DST; one
# rm, one chmod, one sha256sum and one awk for the whole set plus a cp per file.
# Every DST is in a private session directory nothing else can traverse yet;
# rm first so a DST that is a hard link into the store is never written through.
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

# Runs as root after any stale guest is gone and before the guest is forked.
prepare_webkit() {
    gs=$(mktemp -d "$DIR/.iwg.XXXXXXXX") || die 'cannot create private WebKit session'
    chmod 0700 "$gs" && mkdir -m 700 "$gs/ro" || die 'cannot create private WebKit session'
    # Keep the loader's name: restore_selinux and the stale-guest check use pidof.
    webkit_publish 0555 ioswine-loader "$gs/ro/ioswine-loader" WebKitHelper "$gs/ro/WebKitHelper" &&
        webkit_publish 0444 libsystem_kernel.dylib "$gs/ro/kernel" tls_sites.bin "$gs/ro/tls" ||
        die 'cannot stage read-only WebKit runtime'
    if [ "$gpu" = 1 ]; then
        # The helpers' UID already traverses $run; the guest UID may now too.
        # It cannot list it, and every reachable file is read-only to it.
        chmod 0711 "$run" || die 'cannot open GPU session to the WebKit guest'
    else
        export IOSWINE_SYSROOT="$gs/root"
        mkdir -m 700 "$IOSWINE_SYSROOT" && link_resources '' || die 'cannot stage WebKit guest resources'
    fi
    s=$IOSWINE_SYSROOT
    # Hard links into the store keep its owner-only modes. Publish 0444 copies.
    files=$(find "$s" -type f) || die 'cannot stage WebKit guest resources'
    publish_files() {
        set --
        while IFS= read -r f; do [ -z "$f" ] || set -- "$@" "${f#"$s"/}" "$f"; done <<EOF
$files
EOF
        webkit_publish 0444 "$@"
    }
    publish_files || die 'cannot publish read-only guest files'
    for d in /usr /usr/lib /usr/lib/ioswine; do
        if [ -L "$s$d" ]; then rm -f "$s$d" || die 'cannot stage WebKit bridge'; fi
        if [ ! -d "$s$d" ]; then mkdir -m 700 "$s$d" || die 'cannot stage WebKit bridge'; fi
        link_resources "$d" || die 'cannot stage WebKit bridge'
    done
    webkit_publish 0444 "$WEBKIT_BRIDGE" "$s/$WEBKIT_BRIDGE" || die 'cannot stage WebKit bridge'
    find "$s" -type d -exec chmod 0555 {} + && chmod 0555 "$gs/ro" && chmod 0711 "$gs" ||
        die 'cannot protect WebKit guest resources'
    # The guest UID owns only this app's home. Other homes stay root-private.
    other_homes() {
        set --
        for h in "$DIR/home"/*; do
            if [ -d "$h" ] && [ ! -L "$h" ] && [ "$h" != "$APP_HOME" ]; then set -- "$@" "$h"; fi
        done
        [ "$#" = 0 ] || chmod go-rwx "$@"
    }
    other_homes || die 'cannot protect app homes'
    [ ! -L "$APP_HOME" ] && chown -hR "$guest_uid:$INET_GID" "$APP_HOME" && chmod 0700 "$APP_HOME" ||
        die 'cannot hand the app home to the WebKit guest'
    if [ "$trustd" = 1 ]; then
        # The broker's app.sock is 0222 and checks SO_PEERCRED; the guest only
        # needs traversal. Keep the broker log root-private.
        : > "$trust_run/trustd.log" && chmod 0600 "$trust_run/trustd.log" && chmod 0711 "$trust_run" ||
            die 'cannot open trustd session to the WebKit guest'
    fi
    loader="$gs/ro/ioswine-loader"
    export IOSWINE_LSK="$gs/ro/kernel" IOSWINE_TLS="$gs/ro/tls" IOSWINE_LOADER="$loader" \
        IOSWINE_WEBKIT_HELPER=1 IOSWINE_WEBKIT_HELPER_BIN="$gs/ro/WebKitHelper" IOSWINE_GUEST_UID="$guest_uid"
    # CoreIPC message names only (never payloads), for the presenter's debug toggle.
    if [ "$debug_trace" = 1 ]; then export IOSWINE_WEBKIT_REPLY_TRACE=1; fi
    # Live WebKit diagnosis without the touch/CA scene traces: a root-owned
    # regular file $DIR/debug-webkit (created over adb) adds the CoreIPC names
    # and the NECP path decisions of the UI process and its helpers.
    if [ -f "$DIR/debug-webkit" ] && [ ! -L "$DIR/debug-webkit" ] && [ "$(stat -c %u "$DIR/debug-webkit" 2>/dev/null)" = 0 ]; then
        export IOSWINE_WEBKIT_REPLY_TRACE=1 IOSWINE_NECP_TRACE=1
    fi
    session_checkpoint
}

# Helper sockets are 0600 and owned by the presenter UID. lchown never follows
# a substituted link; only root can rename entries in the root-owned $run.
grant_guest_socket() {
    [ -n "$guest_uid" ] || return 0
    [ -S "$1" ] && [ ! -L "$1" ] && chown -h "$guest_uid" "$1" && chmod 0711 "${1%/*}" ||
        die "cannot hand the $2 helper socket to the WebKit guest"
}

exec_guest() {
    if [ -n "$guest_uid" ]; then
        umask 077
        exec "$BB" setuidgid "$guest_uid:$INET_GID" "$@"
    fi
    exec "$@"
}

export \
    JavaScriptCoreUseJIT=0 JSC_useJIT=0 GIGACAGE_ENABLED=0 \
    IOSWINE_ATT_DEFAULT="${IOSWINE_ATT_DEFAULT:-denied}" \
    IOSWINE_SWIFT_CACHE="${IOSWINE_SWIFT_CACHE:-1}" \
    IOSWINE_RENDERS_LOCALLY=1 \
    HOME="$APP_HOME" CFFIXED_USER_HOME="$APP_HOME" TMPDIR="$APP_HOME/tmp/" \
    IPHONE_SHARED_RESOURCES_DIRECTORY="$APP_HOME/Library/SharedResources" \
    IOSWINE_TOUCH=1 \
    IOSWINE_TOUCH_DIRECT=1 \
    IOSWINE_TOUCH_TAP_HACK="${IOSWINE_TOUCH_TAP_HACK:-0}" \
    PTHREAD_MUTEX_USE_ULOCK=1 \
    IOSWINE_IOKIT=1 \
    IOSWINE_FAKEBOARD=1 \
    IOSWINE_DSC="$dsc_dir/dyld_shared_cache_arm64e"
if [ "$touch_trace" = 1 ]; then export IOSWINE_TOUCH_TRACE=1; else unset IOSWINE_TOUCH_TRACE; fi
if [ "$ca_scene_trace" = 1 ]; then export IOSWINE_CA_SCENE_TRACE=1; else unset IOSWINE_CA_SCENE_TRACE; fi
# Frame profiling for live launches: a root-owned regular file $DIR/debug-profile
# (created over adb, never by the presenter) enables guest [ca-prof] and helper [iwm-prof].
ca_profile=0
if [ -f "$DIR/debug-profile" ] && [ ! -L "$DIR/debug-profile" ] && [ "$(stat -c %u "$DIR/debug-profile" 2>/dev/null)" = 0 ]; then
    ca_profile=1
fi
if [ "$ca_profile" = 1 ]; then export IOSWINE_CA_PROFILE=1; else unset IOSWINE_CA_PROFILE; fi
# Per-socket network trace (lsk net_trace.c, "[net] ..." lines): a root-owned regular
# file $DIR/debug-net, created over adb like debug-profile.
if [ -f "$DIR/debug-net" ] && [ ! -L "$DIR/debug-net" ] && [ "$(stat -c %u "$DIR/debug-net" 2>/dev/null)" = 0 ]; then
    export IOSWINE_NET_TRACE=1
else
    unset IOSWINE_NET_TRACE
fi
if [ "$lt_on" = 1 ]; then export IOSWINE_BOOT_TIMING=1; fi
# Main-thread hang watchdog (lsk hangwd.c): a root-owned regular file $DIR/debug-hangwd
# holding the threshold in ms (e.g. 150; "150 nostack" skips the SIGUSR2 frame dump).
unset IOSWINE_HANG_WD IOSWINE_HANG_WD_STACK
if [ -f "$DIR/debug-hangwd" ] && [ ! -L "$DIR/debug-hangwd" ] && [ "$(stat -c %u "$DIR/debug-hangwd" 2>/dev/null)" = 0 ]; then
    read -r hangwd_ms hangwd_opt < "$DIR/debug-hangwd" || :
    case "$hangwd_ms" in
        ''|*[!0-9]*) hangwd_ms=150 ;;
    esac
    export IOSWINE_HANG_WD="$hangwd_ms"
    if [ "${hangwd_opt:-}" = nostack ]; then export IOSWINE_HANG_WD_STACK=0; fi
fi

start_trustd_broker() {
    if [ -n "$trust_prep_pid" ]; then
        wait "$trust_prep_pid" || die 'cannot stage the trustd session'
        trust_prep_pid=
    fi
    # A retried broker must not see the previous attempt's endpoint or marker.
    rm -f "$trust_run/ready" "$trust_run/app.sock" "$trust_state/run/bridge.sock"
    trust_broker_started=$(date +%s 2>/dev/null || echo 0)
    app_uid=${guest_uid:-$(id -u)}
    orig_mnt=$(readlink /proc/self/ns/mnt 2>/dev/null || echo "")
    "$UNSHARE" -m "$SH_BIN" -c '
        set -eu
        bb=$1; orig=$2; run=$3; state=$4; sysroot=$5; dsc=$6
        loader=$7; tls=$8; kernel=$9; broker=${10}; tdir=${11}; tbundle=${12}
        app_uid=${13}; app_pid=${14}; tuid=${15}; owner=${16}
        cur=$(readlink /proc/self/ns/mnt 2>/dev/null || echo "")
        if [ "$owner" = 0 ] && [ -n "$orig" ] && [ "$orig" = "$cur" ]; then
            echo "trustd: mount namespace was not isolated" >&2
            exit 1
        fi
        "$bb" mount -n --make-rprivate /
        robind() { "$bb" mount -n -o bind "$1" "$2" && "$bb" mount -n -o remount,bind,ro,nosuid "$1" "$2"; }
        d="$run/daemon"
        "$bb" mount -n -o bind "$state" "$d/private/var"
        "$bb" mount -n -o remount,bind,rw,nosuid,nodev,noexec "$state" "$d/private/var"
        for dev in null zero random urandom; do robind "/dev/$dev" "$d/dev/$dev"; done
        robind "$sysroot" "$d/sysroot"
        robind "$dsc" "$d/dsc"
        robind "$loader" "$d/loader"
        robind "$tls" "$d/tls"
        robind "$kernel" "$d/kernel"
        robind "$tdir/usr/libexec/trustd" "$d/usr/libexec/trustd"
        robind "$tdir/$tbundle" "$d/$tbundle"
        if [ -d "$d/sysroot/$tbundle" ]; then robind "$tdir/$tbundle" "$d/sysroot/$tbundle"; fi
        cd "$run"
        exec env -i HOME=/var/db/home CFFIXED_USER_HOME=/var/db/home TMPDIR=/var/tmp/ \
            IOSWINE_DSC=/dsc/dyld_shared_cache_arm64e IOSWINE_LSK=/kernel IOSWINE_TLS=/tls \
            IOSWINE_SYSROOT=/sysroot IOSWINE_IOKIT=1 IOSWINE_TRUST_LAUNCH=declare \
            IOSWINE_TRUST_BRIDGE_SOCK=/var/run/bridge.sock \
            "$broker" \
            --app-uid "$app_uid" --app-pid "$app_pid" --app-sock app.sock \
            --daemon-uid "$tuid" --daemon-sock daemon/var/run/bridge.sock \
            --daemon-root daemon --ready-file ready \
            --spawn-daemon /loader /usr/libexec/trustd
    ' _ "$BB" "$orig_mnt" "$trust_run" "$trust_state" "$DIR/root" "$dsc_dir" \
        "$trust_run/daemon-loader" "$trust_run/daemon-tls" "$trust_run/daemon-kernel" \
        "$trust_broker_bin" "$TRUST_DIR" "$TRUST_BUNDLE" "$app_uid" "$guest" \
        "$TRUST_UID" "$STAGE_OWNER" \
        8>&- 9<&- </dev/null >"$trust_run/trustd.log" 2>&1 & trust_broker=$!
}

trust_stage_line() {
    printf '[stage] %s\n' "$1" >> "$LOG"
    trust_stage=1
}

wait_trustd_broker() {
    attempts=0 broker_retry=0 stall_seen=0
    trust_deadline=$(( $(date +%s 2>/dev/null || echo 0) + 30 ))
    # A verified-relay broker forwards no byte of a request to the daemon, and
    # returns no reply, until the daemon passes the same jail checks as
    # trust_daemon_ready (tools/trust-broker/relay.c). With it the guest may
    # start once the broker serves app.sock; the launcher still verifies the
    # daemon below and ends the session if it cannot. Older brokers keep the
    # full barrier.
    trust_early_gate=0 trust_verified=1
    if LC_ALL=C grep -Fq 'verified-relay-v1' "$trust_broker_bin" 2>/dev/null; then trust_early_gate=1; fi
    while :; do
        session_checkpoint
        check_gpu_helpers
        if kill -0 "$guest" 2>/dev/null && ! kill -0 "$trust_broker" 2>/dev/null; then
            brc=0
            wait "$trust_broker" 2>/dev/null || brc=$?
            now=$(date +%s 2>/dev/null || echo 0)
            # One automatic retry when the broker fails fast (mount, bind,
            # daemon crash loop). The guest still waits on the loader gate.
            if [ "$broker_retry" = 0 ] && [ $((now - trust_broker_started)) -le 5 ]; then
                broker_retry=1
                cat "$trust_run/trustd.log" >> "$LOG" 2>/dev/null || :
                printf 'trustd broker exited before readiness (status %s); retrying once\n' "$brc" >> "$LOG"
                trust_stage_line 'Restarting Apple trustd…'
                start_trustd_broker
                attempts=0
                continue
            fi
            trust_broker=
        fi
        if [ -z "$trust_broker" ] || ! kill -0 "$guest" 2>/dev/null; then
            echo 'trustd broker did not start: broker or guest exited before readiness' >> "$LOG"
            if grep -q '^trustd start stalled again' "$trust_run/trustd.log" 2>/dev/null; then
                die 'trustd broker did not start (trustd stalled twice at startup); see last-run.log'
            fi
            die 'trustd broker did not start; see last-run.log'
        fi
        # The broker restarts a daemon that publishes no listener in time.
        if [ "$stall_seen" = 0 ] && grep -q '^trustd start stalled; restarting daemon' "$trust_run/trustd.log" 2>/dev/null; then
            stall_seen=1
            echo 'trustd daemon start stalled; broker restarted it' >> "$LOG"
            trust_stage_line 'Restarting Apple trustd (start stalled)…'
        fi
        if [ ! -f "$trust_run/ready" ]; then pending=broker-marker
        elif [ ! -S "$IOSWINE_TRUST_SOCK" ]; then pending=app-socket
        elif [ "$trust_early_gate" = 1 ]; then trust_verified=0; break
        elif [ ! -S "$trust_state/run/bridge.sock" ]; then pending=daemon-bridge
        elif trust_daemon_ready; then break
        else pending=daemon-identity; fi
        if [ "$attempts" -ge 600 ] || [ "$(date +%s 2>/dev/null || echo 0)" -ge "$trust_deadline" ]; then
            dp=$(trust_daemon_pid)
            printf 'trustd readiness timed out: pending=%s broker=%s daemon=%s polls=%s\n' \
                "$pending" "$trust_broker" "${dp:-unknown}" "$attempts" >> "$LOG"
            case "$dp" in ''|*[!0-9]*) ;; *)
                grep -E '^(State|PPid|Threads|Uid|Gid|Groups|CapEff|NoNewPrivs|Seccomp):' "/proc/$dp/status" >> "$LOG" 2>/dev/null || :
                if [ -r "/proc/$dp/wchan" ]; then printf 'trustd wchan=%s\n' "$(cat "/proc/$dp/wchan")" >> "$LOG"; fi ;;
            esac
            die "trustd broker did not start (timed out waiting for $pending); see last-run.log"
        fi
        startup_poll_delay
    done
    if [ "$trust_verified" = 1 ]; then
        printf 'trustd broker active; app=%s daemon_uid=%s daemon_pid=%s sock=%s\n' \
            "$APP" "$TRUST_UID" "$dp" "$IOSWINE_TRUST_SOCK" >> "$LOG"
    else
        printf 'trustd broker serving %s; requests wait for the verified daemon\n' "$IOSWINE_TRUST_SOCK" >> "$LOG"
    fi
    if [ "$trust_stage" = 1 ]; then trust_stage_line 'Loading iOS app…'; fi
    session_checkpoint
}

# After an early gate: finish the launcher's own daemon checks while the guest
# runs. A daemon that never verifies ends the session (the broker never relayed
# to it either).
check_trustd_verified() {
    [ "$trust_verified" = 0 ] || return 0
    if [ "$stall_seen" = 0 ] && grep -q '^trustd start stalled; restarting daemon' "$trust_run/trustd.log" 2>/dev/null; then
        stall_seen=1
        echo 'trustd daemon start stalled; broker restarted it' >> "$LOG"
    fi
    if [ -S "$trust_state/run/bridge.sock" ] && trust_daemon_ready; then
        trust_verified=1
        printf 'trustd broker active; app=%s daemon_uid=%s daemon_pid=%s sock=%s\n' \
            "$APP" "$TRUST_UID" "$dp" "$IOSWINE_TRUST_SOCK" >> "$LOG"
        lt_mark trustd_verified
    elif [ "$(date +%s 2>/dev/null || echo 0)" -ge "$trust_deadline" ]; then
        echo 'trustd daemon was not verified in time; ending the session' >> "$LOG"
        exit 1
    fi
}

trust_daemon_pid() {
    "$BB" awk -v ap="$guest" -v au="$app_uid" -v du="$TRUST_UID" '
        $0 ~ ("^trust-broker: app pid=" ap " uid=" au " daemon pid=[0-9]+ uid=" du "$") { seen=1; pid=$6 }
        seen && $0 ~ ("^trust-broker: respawned daemon pid=[0-9]+ uid=" du "$") { pid=$4 }
        END { sub(/^pid=/,"",pid); print pid }' "$trust_run/trustd.log"
}

trust_daemon_ready() {
    # The marker is broker-scoped. Re-read the latest daemon on every retry.
    dp=$(trust_daemon_pid)
    case "$dp" in ''|*[!0-9]*) return 1 ;; esac
    bridge="$trust_state/run/bridge.sock"
    inode=$(stat -c %d:%i "$bridge" 2>/dev/null) || return 1
    if [ "$STAGE_OWNER" = 0 ]; then
        "$BB" awk -v bp="$trust_broker" -v du="$TRUST_UID" '
            $1=="Uid:"||$1=="Gid:" { if ($2==du && $3==du && $4==du && $5==du) ok++ }
            $1=="CapEff:" && $2 ~ /^0+$/ {ok++}
            $1=="Groups:" && NF==1 {ok++}
            $1=="NoNewPrivs:" && $2==1 {ok++}
            $1=="PPid:" && $2==bp {ok++}
            $1=="Seccomp:" && $2==2 {ok++}
            END { exit ok!=7 }' "/proc/$dp/status" 2>/dev/null || return 1
        dnet=$(readlink "/proc/$dp/ns/net") || return 1
        pnet=$(readlink /proc/self/ns/net) || die 'launcher netns unreadable'
        [ -n "$dnet" ] && [ "$dnet" != "$pnet" ] || die 'trustd shares launcher network namespace'
    fi
    # A respawn unlinks the old bridge before the new child's PID is logged.
    # Do not combine a socket observation and credentials from different attempts.
    [ -S "$bridge" ] && [ "$(stat -c %d:%i "$bridge" 2>/dev/null)" = "$inode" ] &&
        [ "$(trust_daemon_pid)" = "$dp" ] && [ -f "$trust_run/ready" ] && [ -S "$IOSWINE_TRUST_SOCK" ] &&
        kill -0 "$trust_broker" 2>/dev/null
}

check_gpu_helpers() {
    [ "$gpu" = 1 ] || return 0
    if ! kill -0 "$helper" 2>/dev/null; then dead=GPU
    elif [ "$gles" = 1 ] && ! kill -0 "$gles_helper" 2>/dev/null; then dead=GLES
    elif [ "$audio" = 1 ] && ! kill -0 "$audio_helper" 2>/dev/null; then dead=AAudio
    elif [ "$vdec" = 1 ] && ! kill -0 "$vdec_helper" 2>/dev/null; then dead=MediaCodec
    else return 0; fi
    echo "$dead helper exited during the session" >> "$LOG"
    exit 1
}

wait_helper() {
    attempts=0
    while :; do
        session_checkpoint
        kill -0 "$1" 2>/dev/null && [ "$attempts" -lt 100 ] || die "$3 helper did not start; see last-run.log"
        [ -S "$2" ] && return
        startup_poll_delay
    done
}

startup_poll_delay() {
    attempts=$((attempts + 1))
    case "$attempts" in 1) sleep .005 ;; 2) sleep .01 ;; 3|4) sleep .025 ;; *) sleep .05 ;; esac
}

place_top_app() {
    for cg in /dev/cpuset/top-app/cgroup.procs /dev/cpuctl/top-app/cgroup.procs /dev/cpuset/top-app/tasks; do
        if [ -w "$cg" ]; then
            for pid do
                [ -n "$pid" ] && printf '%s\n' "$pid" > "$cg" 2>/dev/null || :
            done
        fi
    done
    for pid do
        [ -n "$pid" ] && renice -n -4 "$pid" >/dev/null 2>&1 || :
    done
}

place_top_app_self() {
    self_pid=
    IFS=' ' read -r self_pid _ < /proc/self/stat 2>/dev/null || :
    case "$self_pid" in ''|*[!0-9]*) return 0 ;; esac
    place_top_app "$self_pid"
}

serve_metal() {
    # The helper need not traverse the private candidate store. Relative paths
    # stay pinned to its own directory after setuid; close the launcher lock.
    cd "/proc/self/fd/9/$cache_leaf" || die 'cannot enter Metal cache'
    exec 9<&-
    # Place metal-helper in top-app cpuset/cpuctl and nice -4 before exec so
    # all worker and Vulkan driver threads inherit the boost from startup.
    place_top_app_self
    set --
    if [ "$ca_scene_trace" = 1 ]; then set -- IOSWINE_CA_SCENE_TRACE=1; fi
    if [ "$ca_profile" = 1 ]; then set -- "$@" IOSWINE_METAL_PROFILE=1; fi
    exec env -i PATH=/system/bin ANDROID_ROOT=/system ANDROID_DATA=/data HOME="$run/io" TMPDIR="$run/io" IOSWINE_PRESENTER_UID="$presenter_uid" \
        IOSWINE_METAL_SCANOUT=1 IOSWINE_SCANOUT_CREDITS="$scanout_credits" IOSWINE_VULKAN_HAL="$run/turnip.so" \
        IOSWINE_METAL_CACHE_DIR=. IOSWINE_VK_PIPELINE_CACHE=./pipeline.vkcache "$@" \
        "$BB" setuidgid "$presenter_uid:$presenter_uid" "$run/helper" "$IOSWINE_METAL_HELPER_SOCK"
}

serve_playback() {
    sp_kind=$1 sp_sock=$2
    if [ -n "$guest_uid" ] && [ "$sp_kind" != gles ]; then
        set -- --allow-uid "$guest_uid"
    else
        set --
    fi
    exec env -i PATH=/system/bin ANDROID_ROOT=/system ANDROID_DATA=/data HOME="${sp_sock%/*}" TMPDIR="${sp_sock%/*}" \
        "$BB" setuidgid "$presenter_uid:$presenter_uid" "$run/$sp_kind-helper" --serve "$sp_sock" "$@"
}

run_supervised_guest() {
    if [ "$gpu" = 1 ]; then
        export IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_NO_ANIM=0
        unset IOSWINE_SNAPSHOT_PNG IOSWINE_SNAPSHOT_MS IOSWINE_SNAPSHOT_SCALE
        # Keep the selected guest pixel grid. Android fits it within the
        # SurfaceView below the status bar; that viewport is not a new iOS mode.
        case "${IOSWINE_SCREEN-}" in
            1080x2400@3|1440x3200@4) export IOSWINE_SNAPSHOT_SCALE="${IOSWINE_SCREEN##*@}" ;;
        esac
        printf 'classic GPU scanout requested; presenter_uid=%s candidate=%s credits=%s\n' "$presenter_uid" "$digest" "$scanout_credits" >> "$LOG"
        # Do not pass the app's home, environment, supplementary groups or the
        # privileged launcher's UID to the translator. setuidgid execs it in place.
        serve_metal </dev/null >> "$LOG" 2>&1 & helper=$!
        lt_mark helper_spawned
        if [ "$gles" = 1 ]; then
            serve_playback gles "$IOSWINE_GLES_HELPER_SOCK" 9<&- </dev/null >> "$LOG" 2>&1 & gles_helper=$!
        fi
        if [ "$audio" = 1 ]; then
            serve_playback audio "$IOSWINE_AUDIO_SOCK" 9<&- </dev/null >> "$LOG" 2>&1 & audio_helper=$!
        fi
        if [ "$vdec" = 1 ]; then
            serve_playback vdec "$IOSWINE_VDEC_SOCK" 9<&- </dev/null >> "$LOG" 2>&1 & vdec_helper=$!
        fi
    else
        export IOSWINE_SNAPSHOT=1 IOSWINE_SNAPSHOT_MS=50 IOSWINE_SNAPSHOT_SCALE=2 IOSWINE_NO_ANIM=1 IOSWINE_SNAPSHOT_PNG="$DIR/snap.png"
    fi
    # Open a read-only and a write-only endpoint without blocking in open().
    # The Linux O_RDWR bootstrap endpoint exists only until both are open.
    fifo="${trust_run:-${run:-$gs}}/loader-gate"
    (umask 077; mkfifo "$fifo") || die 'cannot create loader gate'
    exec 6<>"$fifo" 7<"$fifo" 8>"$fifo" 6>&-
    rm "$fifo" || die 'cannot unlink loader gate'
    protocol=/dev/null/ioswine-gated-v1
    if LC_ALL=C grep -Fq "$protocol" "$loader"; then
        # Place the guest in top-app cpuset/cpuctl before exec so loader
        # image preparation (loader/dyld.c commpage ACTIVE_CPUS) sees all
        # cores before blocking on IOSWINE_READY_FD.
        ( place_top_app_self
          export IOSWINE_READY_FD=3
          exec_guest "$loader" "$protocol" "$EXE" "$@" ) 3<&7 7<&- 8>&- 9<&- </dev/null >> "$LOG" 2>&1 & guest=$!
    else
        # Older verified candidates do not understand READY_FD. Keep their
        # original serial guest handoff and preserve the broker-pinned PID.
        ( place_top_app_self
          [ "$(dd bs=1 count=1 <&3 2>/dev/null)" = G ] || exit 1
          exec 3<&-
          exec_guest "$loader" "$EXE" "$@" ) 3<&7 7<&- 8>&- 9<&- </dev/null >> "$LOG" 2>&1 & guest=$!
    fi
    lt_mark guest_spawned
    exec 7<&-
    if [ "$clipboard" = 1 ]; then printf 'Clipboard Sync guest pid=%s\n' "$guest" >> "$LOG"; fi
    if [ "$trustd" = 1 ]; then start_trustd_broker; fi
    if [ "$gpu" = 1 ]; then
        wait_helper "$helper" "$IOSWINE_METAL_HELPER_SOCK" GPU
        lt_mark helper_ready
        grant_guest_socket "$IOSWINE_METAL_HELPER_SOCK" GPU
        if [ "$gles" = 1 ]; then
            wait_helper "$gles_helper" "$IOSWINE_GLES_HELPER_SOCK" GLES
            grant_guest_socket "$IOSWINE_GLES_HELPER_SOCK" GLES
        fi
        if [ "$audio" = 1 ]; then
            wait_helper "$audio_helper" "$IOSWINE_AUDIO_SOCK" AAudio
            grant_guest_socket "$IOSWINE_AUDIO_SOCK" AAudio
        fi
        if [ "$vdec" = 1 ]; then
            wait_helper "$vdec_helper" "$IOSWINE_VDEC_SOCK" MediaCodec
            grant_guest_socket "$IOSWINE_VDEC_SOCK" MediaCodec
        fi
        if [ "$playback" = 1 ]; then
            echo 'Yattee playback helpers ready (GLES + AAudio)' >> "$LOG"
        else
            [ "$gles" = 0 ] || echo 'GLES helper ready' >> "$LOG"
            [ "$audio" = 0 ] || echo 'AAudio helper ready' >> "$LOG"
        fi
        [ "$vdec" = 0 ] || echo 'MediaCodec helper ready' >> "$LOG"
    fi
    if [ "$trustd" = 1 ]; then wait_trustd_broker; fi
    lt_mark trustd_ready
    check_gpu_helpers
    if [ "$gpu" = 1 ]; then
        [ -S "$IOSWINE_METAL_HELPER_SOCK" ] || die 'GPU helper socket disappeared'
        [ "$gles" = 0 ] || [ -S "$IOSWINE_GLES_HELPER_SOCK" ] || die 'GLES helper socket disappeared'
        [ "$audio" = 0 ] || [ -S "$IOSWINE_AUDIO_SOCK" ] || die 'AAudio helper socket disappeared'
        [ "$vdec" = 0 ] || [ -S "$IOSWINE_VDEC_SOCK" ] || die 'MediaCodec helper socket disappeared'
    fi
    session_checkpoint
    # Post-start safety placement: ensure guest and GPU helper are in Android's
    # top-app cpuset (all 8 big+little cores) and top-app cpuctl (foreground
    # WALT boost) before releasing the loader gate.
    place_top_app "$guest" "${helper-}"
    (printf G >&8) || die 'cannot release loader gate'
    lt_mark gate_released
    exec 8>&-
    while kill -0 "$guest" 2>/dev/null; do
        session_checkpoint
        check_gpu_helpers
        if [ "$trustd" = 1 ] && ! kill -0 "$trust_broker" 2>/dev/null; then
            echo 'trustd broker exited while the guest was running' >> "$LOG"
            exit 1
        fi
        if [ "$trustd" = 1 ] && [ "$trust_verified" = 0 ]; then check_trustd_verified; sleep .1; continue; fi
        sleep .25
    done
    session_checkpoint
    wait "$guest"; rc=$?; guest=
    exit "$rc"
}

launch_session() {
    sweep_note=
    if [ "$launcher_lock" = -x ]; then sweep_stale_sessions; fi
    if [ "$supervised" = 1 ]; then
        init_supervisor_traps
        if [ "$gpu" = 1 ]; then prepare_gpu; fi
        lt_mark gpu_prepared
    else
        trap restore_selinux EXIT INT TERM HUP QUIT
    fi

    # Ensure no stale loader holds @ioswine-surface or fights over files.
    PIDS=$(pidof ioswine-loader 2>/dev/null || true)
    if [ -n "$PIDS" ]; then
        [ "$gpu" = 0 ] || die 'a loader is already running; stop it before starting a GPU guest'
        kill -TERM $PIDS 2>/dev/null || true
        sleep 0.3
        PIDS2=$(pidof ioswine-loader 2>/dev/null || true)
        [ -n "$PIDS2" ] && kill -KILL $PIDS2 2>/dev/null || true
        sleep 1.5  # let the old run's trap finish before we go Permissive
    fi
    lt_mark stale_checked
    if [ "$trustd" = 1 ]; then prepare_trustd; fi
    lt_mark trustd_prepared
    if [ "$webkit" = 1 ]; then prepare_webkit; fi
    lt_mark webkit_prepared
    if [ "$supervised" = 1 ]; then session_checkpoint; restore=1; fi
    setenforce 0
    START_TS=$(date +%s 2>/dev/null || echo 0)
    printf '=== ioswine launch start=%s app=%s ===\n' "$START_TS" "$APP" > "$LOG"
    if [ "$lt_on" = 1 ]; then
        # Pair the realtime marks with the guest's CLOCK_MONOTONIC [boot-timing] marks.
        # /proc/timer_list bases 0..2: MONOTONIC, REALTIME and BOOTTIME offsets.
        lt_off=$(grep -m3 '^ *[.]offset:' /proc/timer_list 2>/dev/null | "$BB" awk '{ printf " %s", $2 }')
        printf '%s[launch-timing] clock-offsets-ns%s\n' "$lt_buf" "$lt_off" >> "$LOG"
        lt_buf= lt_log=1
        lt_mark log_started
    fi
    # One machine-readable line for the presenter's Status tab.
    glass=0
    case ":${FEATUREFLAGS_ENABLED-}:" in *:SwiftUI/Solarium:*) glass=1 ;; esac
    if [ "$gpu" = 1 ]; then renderer=gpu credits=$scanout_credits; else renderer=cpu credits=-; fi
    printf 'settings: renderer=%s screen=%s credits=%s glass=%s trustd=%s playback=%s clipboard=%s\n' \
        "$renderer" "${IOSWINE_SCREEN:-default}" "$credits" "$glass" "$trustd" "$playback" "$clipboard" >> "$LOG"
    if [ -n "$webkit_note" ]; then printf '%s\n' "$webkit_note" >> "$LOG"; fi
    if [ -n "$sweep_note" ]; then printf '%s\n' "$sweep_note" >> "$LOG"; fi

    if [ "$supervised" = 1 ]; then run_supervised_guest "$@"; fi
    export IOSWINE_SNAPSHOT=1 IOSWINE_SNAPSHOT_MS=50 IOSWINE_SNAPSHOT_SCALE=2 IOSWINE_NO_ANIM=1 IOSWINE_SNAPSHOT_PNG="$DIR/snap.png"
    "$loader" "$EXE" "$@" 9<&- >> "$LOG" 2>&1
    rc=$?
    archive_run "$rc"
    exit "$rc"
}

if [ "$supervised" = 1 ]; then
    launch_pid=$$ supervisor= forwarded=
    forward() { forwarded=$1; [ -z "$supervisor" ] || kill -"$1" "$supervisor" 2>/dev/null || :; }
    # A non-job-control shell can start asynchronous commands with INT/QUIT
    # ignored. Use USR1/USR2 to convey those two requests to the supervisor.
    trap 'forward USR1' INT
    trap 'forward USR2' QUIT
    trap 'forward HUP' HUP
    trap 'forward TERM' TERM
    launch_session "$@" & supervisor=$!
    [ -z "$forwarded" ] || forward "$forwarded"
    while :; do
        wait "$supervisor"; rc=$?
        kill -0 "$supervisor" 2>/dev/null || exit "$rc"
    done
else
    launch_session "$@"
fi
