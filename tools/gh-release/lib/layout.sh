# Shared by the device preflight and the binary upload. The caller supplies
# root (the fixed Android base path) and bb (the protected KernelSU BusyBox).
die() { echo "ioswine: $*" >&2; exit 1; }
exists() { [ -e "$1" ] || [ -L "$1" ]; }
canonical() { [ "$(readlink -f "$1")" = "$PWD/$1" ]; }
protected_dir() { [ -d "$1" ] && canonical "$1" && [ "$(stat -c %u:%a "$1")" = "$2" ]; }

enter_base() {
    if [ "$1" = prepare ] && ! exists "$root"; then
        [ "$(readlink -f "${root%/*}")" = "${root%/*}" ] || die 'unexpected adb staging parent'
        "$bb" setuidgid 2000:2000 mkdir -m 0755 "$root" || [ -d "$root" ] || die "cannot create $root as adb shell"
    fi
    cd -P "$root" 2>/dev/null && [ "$PWD" = "$root" ] || die "prepare a real directory at $root and stage your Apple assets"
    base_meta=$(stat -c %u:%g:%a .)
    # dev.sh creates the directory as shell; its umask may allow writes to
    # the shell group too. Also support a root-owned shell-group drop point.
    case "$base_meta" in
        2000:*:7[0145][0145]|2000:2000:7[0-7][0145]|2000:0:7[0-7][0145]|0:2000:7[37][0145]|0:0:755) ;;
        *) die "$root must be a non-world-writable adb staging directory (use shell:shell 0755; found $base_meta)";;
    esac
}

enter_store() {
    # Pin the base before entering classic-gpu. Validate the directory we
    # actually entered. All private reads, writes and cleanup use this cwd,
    # even if the shell renames the entry in its writable parent.
    exec 8<.
    new_store=0
    if [ "$1" = create ] && mkdir -m 700 classic-gpu 2>/dev/null; then new_store=1; fi
    cd -P classic-gpu 2>/dev/null && [ "$PWD" = "$root/classic-gpu" ] &&
        [ "$(stat -c %u:%a .)" = 0:700 ] || die 'unprotected classic-gpu store (expected a real root-owned directory, mode 0700)'
}
