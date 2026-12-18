#!/bin/sh
# Usage: elf_linkage.sh /absolute/path/to/aircc [host reference compiler]
set -eu
cc=$1
host=${2:-gcc}
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

for opt in O0 O2; do
  for model in pie absolute; do
    case $model in
      pie) cf=-fPIE; lf=-pie;;
      absolute) cf=-fno-pie; lf=-no-pie;;
    esac
    "$cc" -std=gnu11 -"$opt" "$cf" -c "$here/elf_linkage.c" -o "$tmp/air.o"
    for overrides in no yes; do
      df=-UOVERRIDE
      [ "$overrides" = no ] || df=-DOVERRIDE
      "$host" -std=gnu11 -"$opt" "$cf" "$lf" "$df" "$here/elf_linkage_host.c" "$tmp/air.o" -o "$tmp/run"
      "$tmp/run"
    done
  done
done

readelf -sW "$tmp/air.o" >"$tmp/symbols"
awk '
NF == 8 {
    name=$8; value[name]=$2; size[name]=$3; kind[name]=$4; bind[name]=$5; sec[name]=$7
}
END {
    if (kind["weak_function"]!="FUNC" || bind["weak_function"]!="WEAK" ||
        kind["weak_data"]!="OBJECT" || bind["weak_data"]!="WEAK") exit 1
    if (bind["optional_data"]!="WEAK" || sec["optional_data"]!="UND" ||
        bind["optional_call"]!="WEAK" || sec["optional_call"]!="UND") exit 1
    if (kind["weak_alias"]!="FUNC" || bind["weak_alias"]!="WEAK" ||
        kind["alias_chain"]!="FUNC" || bind["alias_chain"]!="GLOBAL" ||
        kind["local_alias"]!="FUNC" || bind["local_alias"]!="LOCAL") exit 1
    if (value["weak_alias"]!=value["local_target"] || size["weak_alias"]!=size["local_target"] ||
        value["alias_chain"]!=value["local_target"] || sec["alias_chain"]!=sec["local_target"]) exit 1
    if (kind["object_weak"]!="OBJECT" || bind["object_weak"]!="WEAK" ||
        value["object_chain"]!=value["data_body"] || size["object_chain"]!=size["data_body"] ||
        sec["object_chain"]!=sec["data_body"]) exit 1
    if (kind["tls_alias"]!="TLS" || kind["tls_target"]!="TLS" ||
        value["tls_alias"]!=value["tls_target"] || sec["tls_alias"]!=sec["tls_target"]) exit 1
}' "$tmp/symbols"
readelf -SW "$tmp/air.o" | grep -Eq '[.]text[.]retained_target .* AXR '
"$host" -no-pie -Wl,--gc-sections "$here/elf_linkage_host.c" "$tmp/air.o" -o "$tmp/gc-link"
readelf -sW "$tmp/gc-link" | grep -q ' retained_alias$'

reject() {
    printf '%s\n' "$1" >"$tmp/reject.c"
    if "$cc" -std=gnu11 -fsyntax-only "$tmp/reject.c" >"$tmp/reject.log" 2>&1; then
        printf 'Unexpected acceptance: %s\n' "$1" >&2
        exit 1
    fi
    grep -Fq "$2" "$tmp/reject.log"
}
reject 'static int a(void) __attribute__((weak));' 'must have external linkage'
reject 'int f(void){int a __attribute__((weak)); return 0;}' 'cannot apply to an automatic object'
reject 'extern int a __attribute__((alias("missing")));' 'names undefined symbol'
reject 'extern int a __attribute__((alias("b"))); extern int b __attribute__((alias("a")));' 'cyclic alias'
reject 'int x; int a(void) __attribute__((alias("x")));' 'has a different symbol kind'
reject 'int x; extern int a __attribute__((alias("x"), section(".wrong")));' 'must use the same section'
reject 'int x,y; extern int a __attribute__((alias("x"))); extern int a __attribute__((alias("y")));' 'conflicting alias targets'
reject 'int x; extern int a __attribute__((alias("x"))); int a=1;' 'cannot have both a definition and an alias target'
reject 'static int f(void) __attribute__((weakref,alias("f")));' "unsupported ABI-affecting attribute 'weakref'"
