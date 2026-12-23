#!/bin/sh
# Driver-level ABI selection for airc.
#
#   air_abi_flag.sh AIRC FIXTURE OUTDIR
#
# - the default invocation is unchanged (no profile is installed),
# - an explicit 'sysv' specification reproduces the default object,
# - stack alignment and a custom register file change the object,
# - an invalid specification is rejected before code generation with a
#   clear diagnostic and no output file.
set -eu
AIRC=$1
FIXTURE=$2
OUT=$3
mkdir -p "$OUT"
rm -f "$OUT"/*.bin "$OUT"/*.err

"$AIRC" emit x64-sysv "$FIXTURE" "$OUT/default.bin"
"$AIRC" emit x64-sysv --air-abi=sysv "$FIXTURE" "$OUT/sysv.bin"
"$AIRC" emit --air-abi=sysv,stack-align=32 x64-sysv "$FIXTURE" "$OUT/align32.bin"
"$AIRC" emit x64-sysv --air-abi=custom,int-args=rsi+rdi+rdx+rcx+r8+r9 \
  "$FIXTURE" "$OUT/custom.bin"

# The native default and an explicit SysV profile are the same object.
cmp "$OUT/default.bin" "$OUT/sysv.bin"

if cmp -s "$OUT/default.bin" "$OUT/align32.bin"; then
  echo "stack-align=32 did not change the object" >&2
  exit 1
fi
if cmp -s "$OUT/default.bin" "$OUT/custom.bin"; then
  echo "custom register file did not change the object" >&2
  exit 1
fi

if "$AIRC" emit x64-sysv --air-abi=sysv,stack-align=3 "$FIXTURE" "$OUT/bad.bin" \
     2>"$OUT/bad.err"; then
  echo "invalid --air-abi was accepted" >&2
  exit 1
fi
test ! -e "$OUT/bad.bin"
grep -q "invalid --air-abi" "$OUT/bad.err"
grep -q "stack-align" "$OUT/bad.err"

if "$AIRC" emit x64-sysv --air-abi "$FIXTURE" "$OUT/missing.bin" \
     2>"$OUT/missing.err"; then
  echo "--air-abi without a value was accepted" >&2
  exit 1
fi
