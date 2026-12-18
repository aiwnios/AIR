#!/bin/sh
set -eu
native=$1
gcc=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat >"$tmp/reject.c" <<'C'
int f(void);
int invalid[4]={[0 ... 3]=f(),[0 ... 3]=0};
C
for cc in "$gcc" "$native"; do
    for opt in 0 2; do
        "$cc" -std=gnu11 -O"$opt" -w -c "$dir/subject.c" -o "$tmp/check.o"
        "$gcc" "$tmp/check.o" -o "$tmp/run"
        "$tmp/run"
        readelf -Wr "$tmp/check.o" |
            awk '/^Relocation section / { section=substr($3,2,length($3)-2) }
                 (section==".rela.data" || section==".rela.data.rel.local") &&
                   $5=="symbols" && $3=="R_X86_64_64" { count++; addend[$7]++ }
                 END { exit count!=3 || addend[4]!=2 || addend[8]!=1 }'
    done
    if "$cc" -std=gnu11 -c "$tmp/reject.c" -o "$tmp/reject.o" >"$tmp/error" 2>&1; then
        echo "accepted overwritten nonconstant static range" >&2
        exit 1
    fi
done
