#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
mkdir -p build/trust-broker-tests
work=$(mktemp -d "$PWD/build/trust-broker-tests/run.XXXXXXXX")
cc=${HOST_CLANG:-clang}
for mode in plain sanitized; do
    flags='-std=c11 -g -Wall -Wextra -Werror -O2'
    if [ "$mode" = sanitized ]; then
        flags="$flags -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all"
    fi
    mkdir "$work/$mode"
    "$cc" $flags -DTRUST_BROKER_HOST_TEST tools/trust-broker/main.c tools/trust-broker/relay.c tools/trust-broker/guest.c -o "$work/$mode/broker"
    "$cc" $flags -pthread -iquote libsystem_kernel/src -iquote tools/trust-broker tools/trust-broker/host-test.c \
        tools/trust-broker/relay.c libsystem_kernel/src/xpcwire.c -o "$work/$mode/test"
done
for mode in plain sanitized; do
    echo "[$mode]"
    (cd "$work/$mode" && "$PWD/test" "$PWD/broker")
done
