#!/bin/sh
set -eu
cc=$1
ref=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat >"$tmp/ref.c" <<'C'
const char boundary=42;
const void *address(void);
int main(void){return address()!=&boundary;}
C
cat >"$tmp/get.c" <<'C'
extern const void boundary;
static const void *const saved=&boundary;
const void *address(void){extern const void boundary;return saved==&boundary?saved:0;}
C
"$ref" -std=gnu11 "$tmp/ref.c" "$tmp/get.c" -o "$tmp/gcc"
"$tmp/gcc"
"$cc" -std=gnu11 -ffreestanding -c "$tmp/get.c" -o "$tmp/get.o"
nm "$tmp/get.o" | grep -Eq ' U boundary$'
"$ref" "$tmp/ref.c" "$tmp/get.o" -o "$tmp/native"
"$tmp/native"
for text in 'void v;' 'static void v;' 'extern void v=0;' 'void f(void){void v;}'; do
    printf '%s\n' "$text" >"$tmp/bad.c"
    if "$cc" -std=gnu11 -fsyntax-only "$tmp/bad.c"; then exit 1; fi
done
