#!/bin/sh
set -eu
native=$1
gcc=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

for fallthrough in 0 1; do
    "$gcc" -std=gnu11 -O2 -fno-pie -mcmodel=kernel -DIMPLICIT_FALLTHROUGH="$fallthrough" \
        -c "$dir/subject.c" -o "$tmp/gcc.o"
    for opt in 0 2; do
        "$native" -std=gnu11 -O"$opt" -fno-pie -mcmodel=kernel -DIMPLICIT_FALLTHROUGH="$fallthrough" \
            -c "$dir/subject.c" -o "$tmp/air$opt.o"
    done
    for object in "$tmp/gcc.o" "$tmp/air0.o" "$tmp/air2.o"; do
        "$gcc" -std=gnu11 -fno-pie -no-pie -DIMPLICIT_FALLTHROUGH="$fallthrough" \
            "$dir/host.c" "$object" -o "$tmp/run"
        "$tmp/run"
        objcopy -O binary -j .air_feature_ids "$object" "$tmp/ids"
        test "$(od -An -tx1 "$tmp/ids" | tr -d ' \n')" = 190000003900000071000000
        readelf -Wr "$object" |
            awk '$5=="feature_table" { if($3!="R_X86_64_PC32") bad=1; ++count; addend[$7]++ }
                 END { exit bad || count!=3 || addend[2]!=1 || addend[6]!=1 || addend["d"]!=1 }'
        if nm "$object" | grep -q 'lookup'; then
            echo 'unexpected out-of-line asm-goto wrapper' >&2
            exit 1
        fi
    done
done
for tool in "$native" "$gcc"; do
    if "$tool" -std=gnu11 -O2 -fno-pie -DREJECT -c "$dir/subject.c" -o "$tmp/bad.o" >"$tmp/reject.log" 2>&1; then
        echo "$tool accepted a dynamic required asm immediate" >&2
        exit 1
    fi
    grep -E '(cannot satisfy asm constraint|impossible constraint)' "$tmp/reject.log"
done
