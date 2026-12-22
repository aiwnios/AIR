#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
printf 'unsigned long invoke(int); int main(void){return invoke(0)!=42 || invoke(1)!=42;}\n' >"$tmp/main.c"
for opt in -O0 -O2; do
  for shape in -DFIXED -DDYNAMIC; do
    "$cc" -mpreferred-stack-boundary=3 -mcmodel=kernel -fno-pie -mno-red-zone -mno-sse -mno-80387 "$opt" "$shape" -c "$base/bridge.c" -o "$tmp/bridge.o"
    "$ref" -no-pie "$tmp/main.c" "$base/host.S" "$tmp/bridge.o" -o "$tmp/test"
    "$tmp/test"
  done
done
if "$cc" -mpreferred-stack-boundary=3 -fsyntax-only "$base/bridge.c"; then exit 1; fi
"$cc" -mcmodel=kernel -fno-pie -mno-red-zone -mno-sse -mno-80387 -O2 -DFIXED -c "$base/bridge.c" -o "$tmp/bridge.o"
"$ref" -no-pie "$tmp/main.c" "$base/host.S" "$tmp/bridge.o" -o "$tmp/control"
if "$tmp/control"; then exit 1; fi
