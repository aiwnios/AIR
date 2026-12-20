#!/bin/sh
# AIR's product is an ordinary ELF object. It need not understand foreign IR
# for a foreign linker plugin to process its own objects in the same link.
set -eu
candidate=$1
gcc=$2
clang=$3
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cd "$tmp"
cat > main.c <<'SRC'
#include <stdio.h>
extern int step(int);
int add_salt(int x) { return x + 1; }
int main(void) { return printf("%d\n", step(5)) < 0; }
SRC
cat > a.c <<'SRC'
extern int add_salt(int);
int step(int x) { return add_salt(x * 13); }
SRC
cat > b.c <<'SRC'
extern int add_salt(int);
int step(int x) { return add_salt(x * 17 + 2); }
SRC
"$candidate" -fintegrated-as -O2 -c main.c -o main.o
for driver in gcc clang; do
  if [ "$driver" = gcc ]; then cc=$gcc; plugin="-fno-fat-lto-objects";
  else cc=$clang; plugin=""; fi
  "$cc" -O2 -flto $plugin -c a.c -o a.o
  "$cc" -O2 -flto $plugin -c b.c -o b.o
  rm -f liba.a libb.a
  ar rcs liba.a a.o
  ar rcs libb.a b.o
  if [ "$driver" = clang ]; then linker="-fuse-ld=lld"; else linker=""; fi
  "$cc" -O2 -flto $linker main.o liba.a libb.a -o order-ab
  "$cc" -O2 -flto $linker main.o libb.a liba.a -o order-ba
  test "$(./order-ab)" = 66
  test "$(./order-ba)" = 88
  printf '%s: native AIR ELF + foreign LTO archive order passed (66, 88)\n' "$driver"
done
