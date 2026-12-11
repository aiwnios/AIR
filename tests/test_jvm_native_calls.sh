#!/bin/sh
# Direct runtime test; optional airc argument adds an end-to-end emitter test.
# Requires a JDK 22+ and a C compiler; tested on Linux.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT HUP INT TERM
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror -fPIC -shared \
    "$root/tests/jvm_native_calls_fixture.c" -o "$out/libairtest.so"
"${JAVAC:-javac}" --release 22 -d "$out" \
    "$root/runtime/java22/air/runtime/NativeCalls.java" "$root/tests/JvmNativeCallsOracle.java"
"${JAVA:-java}" --enable-native-access=ALL-UNNAMED -Xverify:all -cp "$out" \
    JvmNativeCallsOracle "$out/libairtest.so"


if [ "$#" -gt 0 ]; then
    airc=$1
    if "$airc" emit jvm "$root/examples/native_mix.air" "$out/Rejected.class"; then
        echo "plain jvm unexpectedly accepted a native call" >&2
        exit 1
    fi
    test ! -e "$out/Rejected.class"
    "$airc" emit jvm-unsafe "$root/examples/native_mix.air" "$out/NativeMix.class"
    "${JAVAC:-javac}" --release 22 -cp "$out" -d "$out" "$root/tests/JvmGeneratedCallsOracle.java"
    "${JAVA:-java}" --enable-native-access=ALL-UNNAMED -Xverify:all -cp "$out" \
        JvmGeneratedCallsOracle "$out/libairtest.so"
fi
