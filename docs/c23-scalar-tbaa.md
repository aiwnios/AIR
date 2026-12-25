# C23 TBAA and wide vector/small-memory AA

Both analyses are enabled by default in `aircc` at `-O2`/`-O3` across
all native targets (disabled at `-O0`/`-O1`, and opt-in for non-C AIR
producers). Use `--no-air-tbaa` or `-fno-strict-aliasing` to disable
C type-based aliasing (matching GCC/Clang), and `--no-air-vector-aa` to
disable wide-op byte-range/restrict AA; ordinary restrict and frame
facts remain governed by `--[no-]air-strict-aliasing`.
The vector option is a separate **byte-range and restrict-root AA**
pass across `AIR_V128_*`, `AIR_V256_*`, and `AIR_MEM(SET|CPY|CMP)_SMALL`,
not C vector type-based aliasing.

## Scalar source contract

CIR records the access tag from its original AST lvalue, not the erased
CIR result kind. Its LOAD/STORE immediate carries the transient source
class into AIR's existing load/store immediate, including the shared
Apter lowerer. Compiler-generated object representation accesses do not
use this path. No serialized CIR schema is changed.

* Classify ordinary standard integer widths 16/32/64 and standard
  real floating widths 32/64. Each integer-width group conservatively
  merges signed/unsigned and same-width standard types. Char types,
  enum, boolean, bit-precise, extension floats, complex, vector,
  aggregate/union member paths, bit-fields, explicit casts, volatile,
  atomic, and named-segment accesses remain unknown.
* Direct automatic/internal scalar objects and direct arrays with
  compatible array decay carry a declared-storage attestation. Plain
  indirect typed access classes do **not** attest declared storage.
  Two indirect pointers alone cannot prove disjointness: allocated
  storage can have changing effective type. Require at least one
  declared-object access and a different eligible class.
* Until GNU may_alias and aliases survive the parser's type metadata,
  a translation unit containing an expanded alias/may_alias identifier
  falls back to unknown (including __alias__/__may_alias__ spellings).
  This intentionally declines some harmless TUs. Byte copies, raw
  representation helpers, synthetic vectorizer recipes, and unknown
  classes are never tagged. Actual stores and loads remain subject to
  the existing trap/volatile/barrier ordering rules.
* Legacy AIR producers still use unmarked nonzero classes. Source C
  tags reserve the top marker bit and declared-storage bit; mixed
  legacy/C classes do not prove disjointness. The central alias query
  checks the marker and provenance rather than class inequality alone.
  RLE and counted-vectorization consume this same query. The scheduler
  carries source classes separately from its historical frame/root
  fields, so a tagged nonframe value does not accidentally recover
  unrelated restrict/frame proofs.

## Vector footprint contract

AIR_VGET/VSET identify virtual homes, not physical pointer accesses.
The scalar AIR_LOAD/STORE width nibble cannot represent 16 bytes.
Only actual AIR_V128_LOAD/STORE are recognized here when a complete
16-byte interval is proven inside negative-offset direct/constant
derived frame storage. Type tags remain zero. Adjacent ranges may be
disjoint; partial overlap never is. Arbitrary-pointer vectors and
AIR_V256_LANE_MEM / AIR_X64_V256_CMP and other memory recipes remain
unknown. Widened recipes may read/write multiple different footprint
sizes; a generic 32-byte tag is not a valid proof. AIR currently has
no standalone AIR_V256_LOAD/STORE or AIR_V512_LOAD/STORE opcode.

## Testing

`tests/c23/scalar_tbaa.py` exercises the feature at O0/O1/O2/O3/Os/Oz,
the explicit language opt-out, signed/unsigned/qualifiers, char and
byte-copy aliases, union/common initial sequence, GNU may_alias,
volatile and atomic, and heap effective-type changes. It also checks
that the positive case really changes object code, not just flags.
Pass an independent pristine AIRcc path as the third positional argument
to verify stock-object identity with all switches off. It uses GCC as
oracle and additionally Clang when installed. `test_air_aa` checks source
tag rules and vector intervals/scheduling.

For census runs only, `AIR_TBAA_TRACE=1` prints emitted scalar counts,
RLE and AA totals, additional type-only scheduler proof count, and
proven vector frame footprints. `AIR_CV_TRACE=1` prints counted
vectorization plans. Trace counts are not used in performance runs.
