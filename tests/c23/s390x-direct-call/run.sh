#!/bin/sh
# s390x direct-call ABI regression, executed under qemu-s390x.
# main() returning 5 proves the call reached g().
set -eu
cc=$1
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
for tool in s390x-linux-gnu-as s390x-linux-gnu-ld qemu-s390x; do
    command -v "$tool" >/dev/null 2>&1 || exit 77
done
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$cc" --target=s390x-linux-gnu -ffreestanding -nostdinc -c "$base/test.c" -o "$tmp/test.o"
s390x-linux-gnu-as "$base/start.s" -o "$tmp/start.o"
s390x-linux-gnu-ld -o "$tmp/test" "$tmp/test.o" "$tmp/start.o"
set +e
qemu-s390x "$tmp/test"
status=$?
set -e
if [ "$status" -ne 5 ]; then
    echo "s390x direct call: exit $status, expected 5" >&2
    exit 1
fi
