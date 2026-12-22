#!/bin/sh
set -eu
candidate=$1
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
for opt in -O0 -O2; do
    "$candidate" -std=gnu11 -ffreestanding -fno-builtin "$opt" -c "$dir/candidate.c" -o "$tmp/object.o"
    if nm -u "$tmp/object.o" | grep -E 'does_not_link|must_not_load|external|incomplete'; then
        echo 'object size operand escaped into runtime code' >&2
        exit 1
    fi
    "$candidate" "$tmp/object.o" -o "$tmp/check"
    "$tmp/check" || { code=$?; echo "object-size case $code failed at $opt" >&2; exit "$code"; }
    for reference in gcc clang; do
        if command -v "$reference" >/dev/null 2>&1; then
            "$reference" -std=gnu11 -DBOS_REFERENCE "$opt" "$dir/candidate.c" -o "$tmp/reference"
            "$tmp/reference" || { code=$?; echo "$reference disagreement on common case $code at $opt" >&2; exit "$code"; }
        fi
    done
done
for mode in 'which' '-1' '4' '0.0' '(side++, 0)' '0x100000000ULL'; do
    printf 'extern int side; unsigned long f(char *p, int which) { return __builtin_object_size(p, %s); }\n' "$mode" > "$tmp/bad-mode.c"
    if "$candidate" -std=gnu11 -fsyntax-only "$tmp/bad-mode.c" >"$tmp/err" 2>&1 ||
       ! grep -Fq 'mode must be an integer constant in [0, 3]' "$tmp/err"; then
        echo "invalid object-size mode accepted: $mode" >&2; cat "$tmp/err" >&2; exit 1
    fi
done
for expr in '1' '1.0' 'fun'; do
    printf 'extern void fun(void); unsigned long f(void) { return __builtin_object_size(%s, 0); }\n' "$expr" > "$tmp/bad-pointer.c"
    if "$candidate" -std=c23 -fsyntax-only "$tmp/bad-pointer.c" >"$tmp/err" 2>&1 ||
       ! grep -Fq 'requires an object pointer' "$tmp/err"; then
        echo "invalid object-size pointer accepted: $expr" >&2; cat "$tmp/err" >&2; exit 1
    fi
done
printf 'unsigned long f(void) { return __builtin_object_size(nullptr, 1); }\n' > "$tmp/nullptr.c"
"$candidate" -std=c23 -fsyntax-only "$tmp/nullptr.c"
printf 'unsigned long f(void) { int a[4]; return __builtin_object_size(&a[1], 3); }\n' > "$tmp/strict.c"
"$candidate" -std=c11 -pedantic-errors -c "$tmp/strict.c" -o "$tmp/strict.o"
