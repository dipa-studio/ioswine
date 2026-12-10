#!/bin/bash
set -eu -o pipefail
cd "$(dirname "$0")/../../../.."
p=tests/apps/NetProbe/trust-bridge
b=build/trust-bridge
make -f Makefile -f "$p/bridge.mk" "$b/ipc.c" "$b/xpcwire.c"
mkdir -p "$b/host" "$b/promoted"
cp tests/host/host-shim/linux.h "$b/host/base-linux.h"
cp "$p/host-linux.h" "$b/host/linux.h"
cp libsystem_kernel/src/{launchd,svchost,iflist}.c "$b/host/"
cp tests/host/host-shim/linux.h "$b/promoted/linux.h"
cp libsystem_kernel/src/{ipc,launchd,svchost,iflist}.c "$b/promoted/"
cc=${HOST_CLANG:-clang}
flags=(-std=gnu11 -Wall -Wextra -Werror -O1 -g -pthread -iquote "$b/host" -iquote "$b" -iquote "$p" -iquote libsystem_kernel/src -iquote tests/host)
pflags=(-std=gnu11 -Wall -Wextra -Werror -O1 -g -pthread -iquote "$b/promoted" -iquote libsystem_kernel/src -iquote tests/host)
for mode in plain sanitized; do
    if [[ $mode == sanitized ]]; then
        flags+=(-fsanitize=address,undefined -fno-sanitize-recover=all)
        pflags+=(-fsanitize=address,undefined -fno-sanitize-recover=all)
    fi
    dir="$b/host/$mode"
    mkdir -p "$dir"
    "$cc" "${flags[@]}" -Dsvchost_init=tb_runtime_init -c libsystem_kernel/src/daemons.c -o "$dir/daemons.o"
    "$cc" "${flags[@]}" -Dlaunchd_process_msg=trust_launch_handle -c tests/apps/NetProbe/trust-launch/observer.c -o "$dir/observer.o"
    for role in client daemon; do
        svc=("$b/host/launchd.c")
        if [[ $role == daemon ]]; then svc=("$dir/observer.o" -DTB_HOST_DAEMON); fi
        "$cc" "${flags[@]}" -DTB_ROLE="\"$role.h\"" -DTB_EXCHANGE_MS=1100 "$p/host.c" "$p/transport.c" \
            "$dir/daemons.o" "$b/xpcwire.c" "$b/host/svchost.c" "$b/host/iflist.c" libsystem_kernel/src/dnssd.c \
            "${svc[@]}" -o "$dir/$role"
    done
    "$cc" "${pflags[@]}" -DTRUST_BRIDGE_EXCHANGE_MS=1100 tests/host/trust_bridge_client_test.c \
        libsystem_kernel/src/trust_bridge.c libsystem_kernel/src/daemons.c libsystem_kernel/src/xpcwire.c \
        "$b/promoted/svchost.c" "$b/promoted/iflist.c" libsystem_kernel/src/dnssd.c \
        "$b/promoted/launchd.c" -o "$dir/promoted-client"
    "$cc" "${pflags[@]}" "$p/log_reply_test.c" \
        libsystem_kernel/src/trust_bridge.c libsystem_kernel/src/xpcwire.c \
        -o "$dir/log-reply-test"
    "$dir/log-reply-test"
    python3 -B "$p/host_test.py" "$dir"
done
