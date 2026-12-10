#!/system/bin/sh
# Time launch.sh's links_webkit scan (old 4 MiB per binary vs load commands only)
# for each staged bundle. Read-only.
D=/data/local/tmp/ioswine
cd $D
WEBKIT_LINK=/System/Library/Frameworks/WebKit.framework/WebKit
up_ms() { read -r up _ < /proc/uptime; echo "${up%.*}${up#*.}0"; }
old() {
    for bin in "$EXE" "$BUNDLE_DIR"/Frameworks/*.framework; do
        case "$bin" in *.framework) name=${bin##*/}; bin="$bin/${name%.framework}" ;; esac
        [ -f "$bin" ] && [ ! -L "$bin" ] || continue
        head -c 4194304 "$bin" | tr '\000' '\n' | LC_ALL=C grep -qF "$WEBKIT_LINK" && return 0
    done
    return 1
}
cmds_len() {
    set -- $(od -An -tu4 -N24 "$1" 2>/dev/null)
    if [ "${1-}" = 4277009103 ] && [ "${6:-0}" -gt 0 ] 2>/dev/null && [ "$6" -le 4194272 ]; then echo $(($6 + 32)); else echo 4194304; fi
}
new() {
    for bin in "$EXE" "$BUNDLE_DIR"/Frameworks/*.framework; do
        case "$bin" in *.framework) name=${bin##*/}; bin="$bin/${name%.framework}" ;; esac
        [ -f "$bin" ] && [ ! -L "$bin" ] || continue
        head -c "$(cmds_len "$bin")" "$bin" | tr '\000' '\n' | LC_ALL=C grep -qF "$WEBKIT_LINK" && return 0
    done
    return 1
}
for BUNDLE_DIR in *.app; do
    stem=${BUNDLE_DIR%.app}
    EXE=$BUNDLE_DIR/$stem
    [ -f "$EXE" ] || EXE=$(ls -S "$BUNDLE_DIR" | head -1 | sed "s|^|$BUNDLE_DIR/|")
    n=$(ls -d "$BUNDLE_DIR"/Frameworks/*.framework 2>/dev/null | wc -l)
    a=$(up_ms); old; o=$?; b=$(up_ms); new; nw=$?; c=$(up_ms)
    echo "$BUNDLE_DIR fw=$n old=$((b - a))ms rc=$o new=$((c - b))ms rc=$nw"
done
