#!/bin/sh
# No e2k sysroot or host C compiler for e2k required. Set CC to a local C
# preprocessor, E2K_AS/E2K_LD to MCST binutils, E2K_QEMU to qemu-e2k.
set -eu
cd "$(dirname "$0")/.."
work=$(mktemp -d "${TMPDIR:-/tmp}/air-e2k-gateway.XXXXXX")
trap 'rm -rf "$work"' EXIT
: "${CC:=cc}" "${E2K_AS:=e2k-linux-as}" "${E2K_LD:=e2k-linux-ld}"
: "${E2K_QEMU:=qemu-e2k}"
for file in src/e2k_gateway tests/e2k_abi_probe; do
  name=${file##*/}
  "$CC" -E -P -x assembler-with-cpp -I src \
    -DAIR_E2K_PROFILE="${AIR_E2K_PROFILE:-0}" \
    -DAIR_E2K_LINK_BYPASS="${AIR_E2K_LINK_BYPASS:-0}" "$file.S" -o "$work/$name.s"
  "$E2K_AS" -mcpu=elbrus-v3 -mptr64 "$work/$name.s" -o "$work/$name.o"
done
"$E2K_LD" -static -o "$work/probe" "$work/e2k_abi_probe.o" "$work/e2k_gateway.o"
if [ "$E2K_QEMU" = native ]; then
  "$work/probe"
  echo "e2k gateway: native PASS"
else
  for cpu in ${E2K_CPUS:-elbrus-v3 elbrus-v4 elbrus-v5 elbrus-v6 elbrus-v7}; do
    timeout 15 "$E2K_QEMU" -cpu "$cpu" "$work/probe" || {
      status=$?
      echo "e2k gateway: $cpu failed (exit $status)" >&2
      exit "$status"
    }
    echo "e2k gateway: $cpu PASS (QEMU)"
  done
fi
