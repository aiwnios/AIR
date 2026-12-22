#!/usr/bin/env bash
# AIR-only orphan verifiers that need sanitizer flags outside CMake/CTest:
#   - tests/mc/verify_sched_operands.c against the real src/sched.c
#   - tests/mc/verify_sort.c with __SIZEOF_INT128__ undefined (portable node power)
# Aiwnios keeps its own orphan verifiers in scripts/verify-orphans.sh.
#
# Usage: scripts/verify-orphans.sh
#
# Environment:
#   CC  Native C compiler (default: clang)
set -euo pipefail

AIR_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CC="${CC:-clang}"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/air-orphans.XXXXXX")"
trap 'rm -rf -- "$BUILD_DIR"' EXIT

passed=0
failed=0
run() {
  local label="$1"
  shift
  echo "--- $label"
  set +e
  "$@"
  local rc=$?
  set -e
  if (( rc == 0 )); then
    echo "  [PASS] $label"
    passed=$((passed + 1))
  else
    echo "  [FAIL] $label (rc=$rc)" >&2
    failed=$((failed + 1))
  fi
}

run_sched_operands() {
  "$CC" -std=c11 -O1 -g -fno-omit-frame-pointer -Wall -Wextra -Werror \
    -Wno-unused-function -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$AIR_ROOT/include" -I"$AIR_ROOT/src" \
    "$AIR_ROOT/tests/mc/verify_sched_operands.c" \
    -o "$BUILD_DIR/verify_sched_operands"
  "$BUILD_DIR/verify_sched_operands"
}

run_portable_sort() {
  # -U__SIZEOF_INT128__ forces the shipped portable node-power loop.
  "$CC" -std=c11 -O1 -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -U__SIZEOF_INT128__ -I"$AIR_ROOT/include" \
    "$AIR_ROOT/tests/mc/verify_sort.c" \
    -o "$BUILD_DIR/verify_sort_portable"
  "$BUILD_DIR/verify_sort_portable"
}

echo "================================================================"
echo " AIR orphaned verifiers"
echo "================================================================"
run "AIR scheduler operand verifier (real sched.c)" run_sched_operands
run "Portable AIR sort branch (-U__SIZEOF_INT128__)" run_portable_sort

echo ""
echo "[air-orphans] $passed passed, $failed failed."
if (( failed != 0 )); then
  echo "[air-orphans] FAILED." >&2
  exit 1
fi
echo "[air-orphans] ALL AIR ORPHANED VERIFIERS PASSED."
