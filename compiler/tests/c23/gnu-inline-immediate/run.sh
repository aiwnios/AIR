#!/bin/sh
set -eu
native=$1
gcc=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# GCC can propagate the argument with optimization, but rejects even this
# known call at -O0. The bounded native lowering works at either setting.
"$gcc" -std=gnu11 -O2 -fno-pie -mcmodel=kernel -c "$dir/subject.c" -o "$tmp/gcc.o"
for opt in 0 2; do
    "$native" -std=gnu11 -O"$opt" -fno-pie -mcmodel=kernel -c "$dir/subject.c" -o "$tmp/air$opt.o"
done
for object in "$tmp/gcc.o" "$tmp/air0.o" "$tmp/air2.o"; do
    "$gcc" -std=gnu11 -fno-pie -no-pie "$dir/host.c" "$object" -o "$tmp/oracle"
    "$tmp/oracle"
    # The assembly is meant to get a run-time address before relocation.
    # Two PC-relative references, and no absolute occurrence, are required.
    readelf -Wr "$object" |
        awk '$5=="table" { if($3!="R_X86_64_PC32") bad=1; ++count; addend[$7]++ }
             END { exit bad || count!=2 || addend[0]!=1 || addend[8]!=1 }'
    if nm "$object" | grep -q 'runtime_address'; then
        echo 'unexpected out-of-line immediate wrapper' >&2
        exit 1
    fi
done
for test in DYNAMIC MUTATION ESCAPE INDIRECT; do
    for tool in "$native" "$gcc"; do
        if "$tool" -std=gnu11 -O2 -fno-pie -D"$test" -c "$dir/reject.c" -o "$tmp/bad.o" >"$tmp/reject.log" 2>&1; then
            echo "$tool accepted nonconstant immediate ($test)" >&2
            exit 1
        fi
        grep -E "(cannot satisfy asm constraint|impossible constraint)" "$tmp/reject.log"
    done
done
