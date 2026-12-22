#!/bin/sh
# WP verifies the scalar folds' contracts. CBMC checks the truncation
# equivalence directly on those C functions, including arbitrary 64-bit inputs.
# Requires Frama-C/WP (why3 config detect for Z3/CVC5), CBMC and Bitwuzla.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
frama-c -cpp-extra-args=-Iinclude -wp -wp-cache none -wp-rte -wp-split \
  -wp-prover "${AIR_WP_PROVERS:-qed,z3,cvc5}" -wp-timeout "${AIR_WP_TIMEOUT:-15}" \
  -wp-out "$tmp/wp" -wp-fct air_fold_un,air_fold_bin tests/proof.c \
  >"$tmp/wp.log" 2>&1 || { cat "$tmp/wp.log"; exit 1; }
cat "$tmp/wp.log"
# WP returns zero for some incomplete runs.
awk '/Proved goals:/ { found=1; if ($4==$6 && $4>0) ok=1 } END { exit !(found && ok) }' "$tmp/wp.log"

for entry in verify_store_arith verify_store_ext; do
  "${CBMC:-cbmc}" -I include tests/proof_width_store.c --function "$entry" \
    --drop-unused-functions --slice-formula --bitwuzla \
    --unwind 7 --unwinding-assertions
done
