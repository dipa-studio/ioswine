#!/bin/bash
# Linux x86-64: use the same source and host syscall shim as NamedListenerProbe.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
src=tests/apps/NetProbe/trust-launch
out=build/trust-launch/host
mkdir -p "$out"
cp libsystem_kernel/src/{ipc,launchd}.c tests/host/host-shim/linux.h "$out/"
export TMPDIR="$PWD/$out"
flags=(-std=gnu11 -O1 -g -Wall -Wextra -Werror -iquote "$out" -iquote libsystem_kernel/src)
sources=("$src/domain_test.c" libsystem_kernel/src/xpcwire.c)
for profile in plain sanitized; do
    if [[ $profile == sanitized ]]; then
        flags+=(-fsanitize=address,undefined -fno-sanitize-recover=all)
    fi
    b="$out/$profile"
    mkdir -p "$b"
    "${HOST_CLANG:-clang}" "${flags[@]}" "${sources[@]}" "$out/launchd.c" -o "$b/domain-test"
    IOSWINE_TRUST_LAUNCH=declare "$b/domain-test"
    "${HOST_CLANG:-clang}" "${flags[@]}" -Dlaunchd_process_msg=trust_launch_handle \
        -c "$src/observer.c" -o "$b/observer.o"
    "${HOST_CLANG:-clang}" "${flags[@]}" "${sources[@]}" "$b/observer.o" -o "$b/observer-test"
    IOSWINE_TRUST_LAUNCH=declareX "$b/observer-test" 2>"$b/off.log"
    test ! -s "$b/off.log"
    IOSWINE_TRUST_LAUNCH=observe "$b/observer-test" 2>"$b/observe.log"
    grep -Fx '[trust-launch] 0x325: error 124' "$b/observe.log"
    grep -Fx '[trust-launch] 0xce: error 124' "$b/observe.log"
    IOSWINE_TRUST_LAUNCH=declare "$b/observer-test" declared-helper 2>"$b/declare.log"
    grep -Fx '[trust-launch] 0x325: MOVE_RECEIVE reply built' "$b/declare.log"
    grep -Fx '[trust-launch] listener receive right live' "$b/declare.log"
    grep -Fx '[trust-launch] 0x325: busy' "$b/declare.log"
    echo "trust-launch: $profile stock, off, observe and declare passed"
done
