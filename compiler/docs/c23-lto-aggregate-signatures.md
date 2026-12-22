# Aggregate signatures for C LTO: bounded-step design and blockers

Status: **representation settled and implemented** (`3ba6a5e7`,
`c826d24c`). The aggregate convention is documented in
`compiler/c23/frontend/cir.h` and a 16-byte struct-by-value function now
imports in Full LTO. A v2 signature with explicit eightbyte classes is still
open, but only Thin recipes would need it and they cannot express aggregate
memory at all.

## Where the aggregate case stands

`aircc --emit-cir` for

```c
typedef struct { long a,b; } Pair;
Pair swap(Pair p){ Pair r; r.a=p.b; r.b=p.a; return r; }
```

shows the CIR shape aggregates actually have:

```text
function @swap(aggregate[16,8]) -> aggregate[16,8] {
bb1:
  %1 = local ptr64 bytes=16 align=8
  %2 = param aggregate[16,8] 0x0
  copy aggregate[16,8] %1 %2
  %3 = local ptr64 bytes=16 align=8
  ...
  %8 = load i64 %7
  store i64 %5 %8
  return %3
}
```

and the caller does `%15 = call aggregate[16,8] @swap %2` followed by
`copy aggregate[16,8] %1 %15`. So a by-value aggregate is a **home plus a
copy**, the argument is a pointer to the home, and the return is a pointer to
a home (hidden sret-style convention). It is not a scalar value flowing
through the signature.

## Step 1: a v2 per-call signature encoding

Current format: one 16-bit signature per call and per function, stored in
`CirInst.subop | lto_sig_hi << 8` and `CirFn.lto_sig`. It is three bits per
position (1 = i32, 2 = u32, 3 = i64, 4 = u64), so at most a 4-parameter
function plus result fits. 5-7 are free codes.

A v2 that carries SysV eightbyte classes needs per position: size (1..16),
and for each eightbyte a class (INTEGER, SSE, or MEMORY for the whole
aggregate). Even two bits per eightbyte plus a size code does not fit in the
16-bit field next to four scalar positions. A real v2 therefore has to move
the signature out of line, for example a `CirCall`-owned descriptor array
referenced by an index, and the summary would need a matching record stream.
That touches every place that reads the signature:

- `compiler/c23/frontend/cir_lto.c` (summary record/read, `summarize`,
  `candidate`, `optimize`),
- `compiler/c23/frontend/cir_full_artifact.c` (`valid_sig` and the call
  record),
- `compiler/c23/frontend/cir_full_lto.c` (`importable`, `inline_one`),
- `compiler/c23/frontend/emit_cir.c` (where the flag and signature are set),
- the driver checks (`compiler/c23/native_driver.c`) and the Thin plan.

The exact classifier itself is well defined (psABI 3.2.3: recursive field
classification into up to two eightbytes, MEMORY for >16 bytes, for
unaligned fields, or when any eightbyte is MEMORY), and AIR already computes
it for `AirReflectAbi` in `compiler/reflection`. Reusing that classifier is the
natural source of truth.

## Step 2 blockers: importing aggregate bodies

Even with an exact v2 signature, importing `swap` needs more than the current
body model:

1. `CIR_COPY` is not in the importable opcode whitelist, and the full-CIR
   artifact checker currently requires both copy operands to be `CIR_PTR`
   (`invalid full CIR aggregate copy operands`), so the artifact-time shape
   of `copy aggregate %1 %2` must be reconciled first.
2. `inline_one` would have to remap the aggregate copy's source and
   destination, and the destination is a callee home whose address escapes
   into the copy - the current rule rejects a home used by anything but a
   direct load/store. A non-escaping home-pointer analysis (address
   arithmetic, copy, sret) is required.
3. The hidden return convention: the callee returns a pointer to a local home,
   and the caller copies the call result into its own home. The import must
   preserve that convention exactly (which home, which copy, who owns the
   storage) or the result silently aliases callee storage.
4. Thin LTO cannot participate at all: recipes are a straight-line value
   model with no memory copies or sret, so aggregate import is Full-only.

## Step 3: proving the ABI

The proof obligation is that the spliced body preserves SysV classification
for every aggregate boundary (registers vs memory, sret pointer, stack
alignment) and that the copy/sret homes stay private. That needs a dedicated
differential test against GCC for several classes (INTEGER,INTEGER / SSE /
INTEGER,SSE / MEMORY) and a home-escape proof. I could not complete that in
this slice, so no aggregate-import code was landed.

## Next bounded step

Land the v2 signature format first, with the psABI classifier shared with the
reflection ABI code, and a round-trip test through the artifact checker and
Thin summaries - without changing any inline decision yet. Then the aggregate
copy/sret import can be built on an exact signature instead of a guess.

## Prototype result (reverted)

I prototyped the coarse aggregate signature code (5) with the artifact checker
accepting `CIR_AGG`, whitelisted `CIR_COPY`, allowed 16-byte homes and tracked
home-derived addresses. `swap` still was not imported. The remaining
inconsistency is in the aggregate value convention itself: the call result is
an `CIR_AGG` value that is then the source operand of `CIR_COPY`, while the
full-CIR artifact checker requires both copy operands to be `CIR_PTR`; and the
callee returns a home pointer (`return %3`) as an `CIR_AGG` result. Until the
aggregate lowering owner settles that representation (value vs address, and
who owns the sret home), an exact import cannot be proven, so the prototype is
reverted and only this note is landed.

## Resolution

The settled convention is that a `CIR_AGG` value is the address of its
storage. The artifact checker now accepts `CIR_AGG` where an address is
expected, matching `copy_object()`, which passes both copy operands to
`memmove`/small-copy as addresses. Full LTO signatures use one coarse
aggregate code (7) and rely on the exact `eqtype` checks in `importable()`;
Thin LTO declines aggregate signatures. `importable()` accepts `CIR_COPY`,
16-byte homes and home-derived addresses that stay private to the region, and
`full_lto.py` proves a cross-unit `Pair swapPair(Pair)` disappears from
`main` with output matching GCC.
