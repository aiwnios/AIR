#!/bin/sh
set -eu
candidate=$1
host=$2
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sh "$root/probes.sh" "$candidate"
for opt in O0 O2; do
    "$host" -std=gnu23 -"$opt" "$root/host.c" "$root/edges.c" -o "$tmp/oracle"
    "$tmp/oracle" > "$tmp/ref"
    "$candidate" -std=gnu23 -"$opt" -c "$root/edges.c" -o "$tmp/edges.o"
    "$host" -std=gnu23 -"$opt" "$root/host.c" "$tmp/edges.o" -o "$tmp/native"
    (ulimit -s 256; "$tmp/native") > "$tmp/out"
    cmp "$tmp/ref" "$tmp/out"
    printf 'PASS %s %s\n' "$host" "$opt"
done
