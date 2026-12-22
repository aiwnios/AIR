#!/bin/sh
set -eu
candidate=$1
host=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
"$host" -std=c17 -O2 -c "$dir/harness.c" -o "$tmp/harness.o"
for opt in -O0 -O2 -O3; do
    "$candidate" -std=c23 -ffreestanding -fno-builtin "$opt" \
      -c "$dir/candidate.c" -o "$tmp/candidate.o"
    if nm -u "$tmp/candidate.o" | grep -Eq '[[:space:]]U[[:space:]]'; then
        echo 'memchr builtin generated an external dependency' >&2
        exit 1
    fi
    "$host" "$tmp/harness.o" "$tmp/candidate.o" -o "$tmp/check"
    "$tmp/check"
done
"$candidate" -std=c23 -ffreestanding --emit-cir "$dir/candidate.c" -o "$tmp/candidate.cir"
# The literal folds should not produce a search loop, memory load or call.
awk '
  /^function @literal_/ { active=1; ++seen; next }
  /^function / { active=0 }
  active && /load|branch|call/ { bad=1 }
  END { if (seen != 5 || bad) exit 1 }
' "$tmp/candidate.cir"
