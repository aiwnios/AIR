#!/bin/sh
set -eu
candidate=$1
host=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
"$host" -std=c17 -O2 -c "$dir/harness.c" -o "$tmp/harness.o"
for opt in -O0 -O2; do
    "$candidate" -std=gnu23 -fno-builtin -ffreestanding -funsigned-char "$opt" \
      -c "$dir/candidate.c" -o "$tmp/candidate.o"
    nm -u "$tmp/candidate.o" >"$tmp/aliases"
    for symbol in strcmp strncmp strcasecmp strncasecmp strstr; do
        grep -q "[[:space:]]U[[:space:]]${symbol}\$" "$tmp/aliases"
    done
    if grep -q '__builtin_' "$tmp/aliases"; then
        echo 'an explicit string builtin emitted a reserved symbol instead of its libc alias' >&2
        exit 1
    fi
    "$host" "$tmp/harness.o" "$tmp/candidate.o" -o "$tmp/check"
    "$tmp/check"
done

reject() {
    printf '%s\n' "$1" >"$tmp/reject.c"
    if "$candidate" -std=c23 -fsyntax-only -Werror "$tmp/reject.c" 2>"$tmp/diagnostics"; then
        echo 'accepted an invalid string builtin use' >&2
        exit 1
    fi
    grep -q "$2" "$tmp/diagnostics"
}
reject 'int f(void) { return __builtin_strncmp("a", "b"); }' 'too few function arguments'
reject 'int f(void) { return __builtin_strcasecmp("a", "b", 1); }' 'too many function arguments'
reject 'int f(const int *x) { return __builtin_strncasecmp(x, "b", 1); }' 'incompatible assignment'
reject 'int f(void) { return __builtin_strcmp("a", "b") + strcmp("a","b"); }' "undeclared expression identifier 'strcmp'"
