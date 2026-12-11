#!/bin/sh
# Direct runtime test independent of the AIR frontend/emitter.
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
