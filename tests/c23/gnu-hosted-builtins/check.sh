#!/bin/sh
set -eu
candidate=$1
host=$2
case "$(uname -sm)" in "Linux x86_64") ;; *) exit 77;; esac
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cd "$tmp"
for opt in 0 2; do
  "$candidate" -std=gnu11 -O"$opt" -c "$dir/candidate.c" -o candidate.o
  "$host" -O2 "$dir/oracle.c" candidate.o -lm -o probe
  ./probe
done
# The mixed-format oracle needs a GCC-compatible binary128/half host.
if "$host" -std=gnu11 -O2 -c "$dir/fpclass-oracle.c" -o fp-oracle.o 2>oracle-diagnostics; then
  for opt in 0 2; do
    "$candidate" -std=gnu11 -O"$opt" -c "$dir/fpclass-candidate.c" -o fpclass.o
    "$host" fp-oracle.o fpclass.o -o probe
    ./probe
  done
fi
cat >recipe.c <<'C'
int bad(double v,int n){return __builtin_fpclassify(n,1,2,3,4,v);}
C
if "$candidate" -std=gnu11 -fsyntax-only recipe.c 2>diagnostics; then exit 1; fi
grep -q 'integer constant expression' diagnostics
cat >missing.c <<'C'
void *bad(void *p){return __builtin_assume_aligned(p);}
C
if "$candidate" -std=gnu11 -fsyntax-only missing.c 2>diagnostics; then exit 1; fi
grep -q 'expected' diagnostics
cat >arity.c <<'C'
void *bad(void *p){return __builtin_assume_aligned(p,16,1,1);}
C
if "$candidate" -std=gnu11 -fsyntax-only arity.c 2>diagnostics; then exit 1; fi
grep -q 'expected' diagnostics
