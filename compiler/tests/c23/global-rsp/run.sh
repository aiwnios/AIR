#!/bin/sh
set -eu
cc=$1
reference=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for optimization in O0 O2; do
    "$reference" -std=gnu11 -"$optimization" "$base/host.c" "$base/sample.c" "$base/other.c" -o "$tmp/reference"
    "$tmp/reference"
    "$cc" -std=gnu11 -"$optimization" -c "$base/sample.c" -o "$tmp/sample.o"
    "$cc" -std=gnu11 -"$optimization" -c "$base/other.c" -o "$tmp/other.o"
    if nm "$tmp/sample.o" "$tmp/other.o" | grep -q current_stack_pointer; then
        printf '%s\n' 'global stack register unexpectedly has an ELF symbol' >&2
        exit 1
    fi
    "$reference" -std=gnu11 -"$optimization" "$base/host.c" "$tmp/sample.o" "$tmp/other.o" -o "$tmp/native"
    "$tmp/native"
done
for register in rbp r15; do
    printf 'register unsigned long stack asm("%s");\n' "$register" > "$tmp/reject.c"
    if "$cc" -std=gnu11 -fsyntax-only "$tmp/reject.c" 2>"$tmp/log"; then exit 2; fi
    grep -q 'unsupported global register' "$tmp/log"
done
reject() {
    {
        printf 'register unsigned long stack asm("rsp");\n'
        printf '%s\n' "$1"
    } > "$tmp/reject.c"
    if "$cc" -std=gnu11 -fsyntax-only "$tmp/reject.c" 2>"$tmp/log"; then exit 3; fi
    grep -q "$2" "$tmp/log"
}
reject 'int f(void){ stack=0; return 0; }' 'cannot assign'
reject 'int f(void){ stack++; return 0; }' 'cannot assign'
reject 'unsigned long *f(void){ return &stack; }' 'not addressable'
reject 'int f(void){ asm ("" : "=r"(stack)); return 0; }' 'balanced asm constraint'
reject 'int f(void){ asm ("" : : "m"(stack)); return 0; }' 'balanced asm constraint'
reject 'extern unsigned long stack;' 'conflicting declaration'
reject 'register unsigned long stack asm("rsp") = 0;' 'cannot initialize'
reject 'int f(void){ extern unsigned long stack; return 0; }' 'cannot be redeclared'
