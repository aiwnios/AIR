#!/bin/sh
set -eu
air=$1
host=$2
case "$(uname -sm)" in "Linux x86_64") ;; *) exit 77;; esac
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
# Skip hosts without GCC-compatible quad and half constants and helpers.
echo 'int main(void){volatile __float128 q=1.Q;volatile _Float16 h=2;return q/h!=0.5Q;}' |
  "$host" -x c -std=gnu11 - -o host-probe >/dev/null 2>&1 || exit 77
bfloat=0
echo 'int main(void){volatile __bf16 x=1;return x!=1;}' |
  "$host" -x c -std=gnu11 -fexcess-precision=16 - -o host-bf >/dev/null 2>&1 && bfloat=1
for opt in 0 2; do
  "$air" -std=gnu11 -O"$opt" -c "$dir/arithmetic.c" -o arithmetic.o
  "$host" -std=gnu11 -O2 "$dir/oracle.c" arithmetic.o -o oracle
  ./oracle
  "$air" -std=gnu11 -O"$opt" -c "$dir/conversions.c" -o conversions.o
  "$host" -std=gnu11 -O2 "$dir/conversion-oracle.c" conversions.o -o conversion-oracle
  ./conversion-oracle
  if [ "$bfloat" = 1 ]; then
    "$air" -std=gnu11 -O"$opt" -c "$dir/bfloat.c" -o bfloat.o
    "$host" -std=gnu11 -O2 -fexcess-precision=16 "$dir/bfloat-oracle.c" bfloat.o -o bfloat-oracle
    ./bfloat-oracle
  fi
done

check_constexpr() {
  cc=$1
  for opt in 0 2; do
    "$cc" -std=c23 -pedantic-errors -O"$opt" "$dir/constexpr-positive.c" -o constexpr
    ./constexpr
  done
  for mode in -c -fsyntax-only; do
    rm -f invalid.o
    if "$cc" -std=c23 -pedantic-errors "$mode" "$dir/constexpr-negative.c" \
      -o invalid.o > errors 2>&1; then
      echo 'accepted non-representable 16-bit constexpr initializers' >&2
      exit 1
    fi
    test ! -e invalid.o
    expected=$(awk '/expect-error/{print NR}' "$dir/constexpr-negative.c")
    seen=$(awk -F: '$1~/constexpr-negative[.]c$/ && $4~/error/ {print $2}' errors)
    if [ "$expected" != "$seen" ]; then
      cat errors >&2
      exit 1
    fi
  done
}
check_constexpr "$air"
# Cross-check the diagnostic locations with hosts that implement C23
# constexpr and bfloat16 (older GCCs can still run the AIR-only cases).
if echo 'constexpr __bf16 x=1;' | "$host" -x c -std=c23 -pedantic-errors \
  -fsyntax-only - >/dev/null 2>&1; then
  check_constexpr "$host"
fi
