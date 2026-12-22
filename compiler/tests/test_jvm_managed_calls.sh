#!/bin/sh
# Exercise JVM-backed AIR calls without compiling or opening any native code.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
airc=${1:?usage: test_jvm_managed_calls.sh PATH_TO_AIRC}
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT HUP INT TERM
"$airc" emit jvm-unsafe "$root/examples/native_mix.air" "$out/NativeMix.class"
"${JAVAC:-javac}" --release 22 -cp "$out" -d "$out" \
    "$root/runtime/java22/air/runtime/NativeCalls.java" "$root/tests/JvmManagedCallsOracle.java"

# JDK 24+ can reject restricted native calls without an explicit allowlist.
if "${JAVA:-java}" --illegal-native-access=deny -version >/dev/null 2>&1; then
    set -- --illegal-native-access=deny
else
    set --
fi
"${JAVA:-java}" "$@" -Xverify:all -cp "$out" JvmManagedCallsOracle
