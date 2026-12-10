#!/bin/bash
# Lead only: install and verify the small test tools, then run the gate. No DSC.
set -euo pipefail
case $#:${1:-} in
    0:|1:offline) mode=--preflight;;
    1:live) mode=--preflight-live;;
    *) echo "usage: $0 [offline|live]" >&2; exit 2;;
esac
cd "$(dirname "$0")/../.."
tools/dev.sh verify-device
rootcmd() {
    local receipt
    receipt=$(tools/dev.sh root "$1") || return 1
    receipt=${receipt//$'\r'/}
    printf '%s\n' "$receipt"
    [[ ${receipt##*$'\n'} == '[exit 0]' ]]
}
make -j2 build/ioswine-trust-broker-android build/trust-broker-preflight-android
d=/data/local/tmp/ioswine
# mkdir inside a pinned cwd, without following existing symlinks or changing
# existing ownership. The root shell never executes the shell-writable upload.
rootcmd "cd $d && umask 077 && test ! -L trust-080 && { test -d trust-080 || mkdir trust-080; } && cd trust-080 && stat -c %u:%g:%a . | grep -Fxq 0:0:700 && test ! -L ../trustd-state && { test -d ../trustd-state || { mkdir ../trustd-state && chown -h 282:282 ../trustd-state; }; } && stat -c %u:%g:%a ../trustd-state | grep -Fxq 282:282:700"
for src in build/ioswine-trust-broker-android build/trust-broker-preflight-android tools/trust-broker/run-zeus.sh; do
    name=${src##*/}; digest=$(sha256sum "$src" | cut -d' ' -f1)
    upload=trust-preflight-$$-$name
    tools/dev.sh push "$src" "$upload"
    rootcmd "cd $d/trust-080 && stat -c %u:%g:%a . | grep -Fxq 0:0:700 && umask 077 && mkdir install-$$ && cp ../$upload install-$$/$name && echo $digest install-$$/$name > install-$$/digest && sha256sum -c install-$$/digest && chmod 0555 install-$$/$name && mv -f install-$$/$name $name && rm install-$$/digest && rmdir install-$$ && rm ../$upload"
done
rootcmd "cd $d/trust-080 && stat -c %u:%g:%a . | grep -Fxq 0:0:700 && ./run-zeus.sh $mode"
