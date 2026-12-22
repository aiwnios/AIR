#!/bin/sh
# s390x odd-address larl regression, executed under qemu-s390x.
# main() returning 0 proves both literals were addressed exactly.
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
if [ "$status" -ne 0 ]; then
    echo "s390x odd literal address: exit $status, expected 0" >&2
    exit 1
fi
