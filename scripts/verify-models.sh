#!/usr/bin/env bash
# Decoupled model checking and formal verification suite for AIR.
#
# Runs out-of-tree under /tmp so the AIR source tree remains clean:
#   1. TLA+ model checking (TLC2) on specs/*.tla (with pinned SHA-256 tla2tools.jar)
#   2. Real-header sort verification (verify_sort.c ASan+UBSan; both the
#      __int128 and the portable node-power branches)
#   3. Real-code concurrent Tier JIT + PGO MC (mc_air_tier_pgo.c) under
#      BOTH ASan+UBSan AND TSan (-fsanitize=thread)
#   4. Optional Frama-C WP proofs (--frama-c) on tests/proof.c
#
# Usage:
#   scripts/verify-models.sh [--real-only] [--frama-c]
set -euo pipefail

AIR_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TOOLS_DIR="${AIWN_MC_CACHE:-/tmp/mc-tools}"
TLC_JAR="${TLA2TOOLS_JAR:-$TOOLS_DIR/tla2tools.jar}"
# Pinned to immutable v1.7.4 release (v1.8.0 is a rolling pre-release whose asset
# SHA-256 changes nightly).
TLA2TOOLS_URL="https://github.com/tlaplus/tlaplus/releases/download/v1.7.4/tla2tools.jar"
TLA2TOOLS_SHA256="936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88"
CC="${CC:-clang}"

REAL_ONLY=0
RUN_FRAMA_C=0
for arg in "$@"; do
  case "$arg" in
    --real-only) REAL_ONLY=1 ;;
    --frama-c) RUN_FRAMA_C=1 ;;
    -h|--help)
      sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *)
      echo "Unknown option: $arg" >&2
      exit 2
      ;;
  esac
done

sha256_file() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  elif command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1" | awk '{print $1}'
  else
    python3 -c 'import hashlib,sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$1"
  fi
}

ensure_tlc_jar() {
  mkdir -p "$TOOLS_DIR" "$(dirname "$TLC_JAR")"
  if [[ -f "$TLC_JAR" && "${TLA2TOOLS_SKIP_SHA256:-0}" != "1" ]]; then
    local got
    got="$(sha256_file "$TLC_JAR")"
    if [[ "$got" != "$TLA2TOOLS_SHA256" ]]; then
      echo "[air-mc] Cached $TLC_JAR SHA-256 mismatch ($got != $TLA2TOOLS_SHA256); re-downloading pinned v1.7.4..." >&2
      rm -f "$TLC_JAR"
    fi
  fi
  if [[ ! -f "$TLC_JAR" ]]; then
    echo "[air-mc] Downloading pinned tla2tools.jar (v1.7.4) -> $TLC_JAR"
    curl -fsSL "$TLA2TOOLS_URL" -o "$TLC_JAR"
    local got
    got="$(sha256_file "$TLC_JAR")"
    if [[ "$got" != "$TLA2TOOLS_SHA256" ]]; then
      echo "[ERROR] tla2tools.jar SHA-256 mismatch: got $got, expected $TLA2TOOLS_SHA256" >&2
      rm -f "$TLC_JAR"
      exit 1
    fi
  fi
}

run_air_tier_pgo_mc() {
  local mode="$1"
  local san_flag="$2"
  local build_dir
  build_dir="$(mktemp -d "${TMPDIR:-/tmp}/air-mc-tier-${mode}.XXXXXX")"
  trap 'rm -rf -- "$build_dir"' RETURN

  local air_srcs=(
    "$AIR_ROOT/src/abi_profile.c"
    "$AIR_ROOT/src/air.c"
    "$AIR_ROOT/src/cpu.c"
    "$AIR_ROOT/src/slp.c"
    "$AIR_ROOT/src/tier.c"
    "$AIR_ROOT/src/pgo.c"
    "$AIR_ROOT/src/sched.c"
    "$AIR_ROOT/src/text.c"
    "$AIR_ROOT/src/x64_opcode_rows.c"
    "$AIR_ROOT/src/x64_sysv.c"
    "$AIR_ROOT/src/x64_win64.c"
    "$AIR_ROOT/src/risc.c"
    "$AIR_ROOT/src/s390x.c"
    "$AIR_ROOT/src/wasm.c"
    "$AIR_ROOT/src/jvm.c"
  )
  local san_cflags=("$san_flag")
  if [[ "$san_flag" == *undefined* ]] &&
     printf 'int main(void){return 0;}\n' | "$CC" -x c - -fsanitize=undefined -fno-sanitize=function -o "$build_dir/fn_probe" 2>/dev/null; then
    san_cflags+=(-fno-sanitize=function)
    rm -f "$build_dir/fn_probe"
  fi
  local objs=()
  local pids=()
  for src in "${air_srcs[@]}"; do
    local obj="$build_dir/$(basename "$src" .c).o"
    objs+=("$obj")
    "$CC" -std=c11 -O1 "${san_cflags[@]}" -pthread \
      -I"$AIR_ROOT/include" -I"$AIR_ROOT/src" -c "$src" -o "$obj" &
    pids+=($!)
  done
  for pid in "${pids[@]}"; do
    wait "$pid"
  done

  "$CC" -std=c11 -O1 -Wall -Wextra -Werror -Wno-unused-function "${san_cflags[@]}" -pthread \
    -I"$AIR_ROOT/include" -I"$AIR_ROOT/src" \
    "$AIR_ROOT/tests/mc/mc_air_tier_pgo.c" "${objs[@]}" -lm \
    -o "$build_dir/mc_air_tier_pgo"
  "$build_dir/mc_air_tier_pgo"
}

overall_fail=0

if (( ! REAL_ONLY )); then
  ensure_tlc_jar
  echo "================================================================"
  echo " [AIR-MC] 1. TLA+ Model Checking (TLC2)"
  echo "================================================================"
  for cfg in "$AIR_ROOT"/specs/*.cfg; do
    [[ -e "$cfg" ]] || continue
    base="$(basename "$cfg" .cfg)"
    tla="$AIR_ROOT/specs/${base}.tla"
    metadir="$TOOLS_DIR/air_states_${base}"
    rm -rf "$metadir"
    mkdir -p "$metadir"
    log="$TOOLS_DIR/air_tlc_${base}.log"
    echo "--- Running TLC on specs/${base}.tla ---"
    set +e
    java -XX:+UseParallelGC -cp "$TLC_JAR" tlc2.TLC \
      -cleanup -workers auto -metadir "$metadir" \
      -config "$cfg" "$tla" >"$log" 2>&1
    rc=$?
    set -e
    rm -f "$AIR_ROOT"/specs/*_TTrace_*.tla
    rm -rf "$AIR_ROOT"/specs/states
    grep -E "Model checking completed|Error: Invariant|Error: Temporal|Error: Deadlock|Error: Parsing|Semantic errors|states generated|distinct states" "$log" || true
    if [[ $rc -ne 0 ]]; then
      echo "[FAIL] AIR TLC failed on $base (rc=$rc)" >&2
      cat "$log" >&2
      overall_fail=1
    else
      echo "[PASS] AIR $base verified cleanly."
    fi
  done

  echo ""
  echo "================================================================"
  echo " [AIR-MC] 2. Sort Verification (Real air/sort.h C11 Harness)"
  echo "================================================================"
  sort_build="$(mktemp -d "${TMPDIR:-/tmp}/air-sort-proof.XXXXXX")"
  "$CC" -std=c11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -I"$AIR_ROOT/include" "$AIR_ROOT/tests/mc/verify_sort.c" -o "$sort_build/verify_sort"
  "$sort_build/verify_sort"
  # Force the portable node-power loop on compilers that define __int128.
  "$CC" -std=c11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -U__SIZEOF_INT128__ \
    -I"$AIR_ROOT/include" "$AIR_ROOT/tests/mc/verify_sort.c" -o "$sort_build/verify_sort_portable"
  "$sort_build/verify_sort_portable"
  rm -rf "$sort_build"
fi

echo ""
echo "================================================================"
echo " [AIR-MC] 3. Real-Code Concurrent Tier & PGO MC (ASan+UBSan + TSan)"
echo "================================================================"
echo "--- 3.1 ASan + UBSan ---"
run_air_tier_pgo_mc asan -fsanitize=address,undefined
echo "--- 3.2 TSan ---"
run_air_tier_pgo_mc tsan -fsanitize=thread

if (( RUN_FRAMA_C )); then
  echo ""
  echo "================================================================"
  echo " [AIR-MC] 4. Frama-C WP Proofs (tests/proof.c)"
  echo "================================================================"
  frama-c -cpp-extra-args="-I$AIR_ROOT/include" -wp -wp-rte -wp-prover qed,z3 -wp-timeout 15 \
    -wp-fct air_operand,air_arity,air_has_side_effect,air_fold_un,air_fold_bin,air_fold_icmp,air_is_pow2,air_is_identity_rhs,air_is_zero_rhs,x64_put,x64_rex_w,x64_modrm,x64_cc_from_air,x64_fixup,x64_patch_rel32 \
    "$AIR_ROOT/tests/proof.c"
fi

if [[ $overall_fail -ne 0 ]]; then
  echo "[air-mc] FAILED." >&2
  exit 1
fi
echo ""
echo "[air-mc] ALL AIR VERIFICATIONS COMPLETED SUCCESSFULLY."
