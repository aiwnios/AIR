#!/bin/sh
# Frama-C/WP on selected production AIR helpers. Run why3 config detect once
# to make Z3 and CVC5 available, or point WHY3CONFIG to a local prover config.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
report="$tmp/wp.log"
frama-c -cpp-extra-args=-Iinclude -wp -wp-cache none -wp-rte \
  -wp-prover "${AIR_WP_PROVERS:-qed,z3,cvc5}" -wp-timeout "${AIR_WP_TIMEOUT:-15}" \
  -wp-out "$tmp" -wp-fct air_cmp_chunk,air_reload_range,air_ssa_meet,x64_put \
  tests/proof.c >"$report" 2>&1 || { cat "$report"; exit 1; }
cat "$report"
# Frama-C can exit successfully with timed-out goals. Reject partial coverage.
awk '/Proved goals:/ { found=1; if ($4==$6 && $4>0) ok=1 } END { exit !(found && ok) }' "$report"
