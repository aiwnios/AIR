# Block-local slot promotion for the x64 allocator

Status: design. No code in this increment.

## Problem

When the C frontend cannot run its CIR mem2reg passes, every C local keeps an
explicit frame slot: `CIR_LOCAL` becomes `AIR_FRAME_ADDR`, and each read/write
becomes an `AIR_LOAD`/`AIR_STORE` through that address. This is the normal shape
of large interpreter loops:

- `luaV_execute` contains `CIR_INDIRECT_JUMP` (computed goto), so
  `c23_passes_safe()` rejects it and scalar/scoped mem2reg are disabled.
- Any interposable direct call also makes `plan_scalar_mem2reg()` decline.
- `hit_nested` in the mini-join fixture has exactly this shape because of the
  external `slow()` call.

The x64 allocator then tries `x64_frame_weights()` (include/air/x64_frame_promotion.h)
to give private frame words a callee-saved register home. That analysis declines
the whole function when:

1. an `AIR_FRAME_ADDR` is consumed by anything other than a `LOAD`/`STORE`
   address operand - in practice the address is stored through an `AIR_VSET`
   into an AirVar, which `air_native_frame_address_escapes()` treats as an
   escape;
2. any block ends in `AIR_JMPI` (unknown successors) or `AIR_SWITCH`;
3. the function exceeds 96 blocks, 2048 values or 64 promotable words;
4. there is a switch descriptor or varargs.

Even when it runs, the must-def dataflow is whole-function: a slot written at
the start of each opcode block and read inside it is not must-defined on all
predecessors after a computed-goto dispatch edge, so it cannot get one global
home. The result is the observed code: slot addresses parked in callee-saved
registers, and two memory operations per C local access.

Measured on the pinned Lua 5.4.7 `lvm.c` (AIRcc vs TCC, address-range
attribution from the dispatch table):

| symbol | AIRcc insns | AIRcc frame refs | TCC insns | TCC frame refs |
|---|---:|---:|---:|---:|
| luaV_execute | 14048 | 3011 | 6897 | 2388 |
| OP_GETTABLE | 281 | 79 | 142 | 47 |
| OP_SETTABLE | 344 | 93 | 185 | 55 |

A diagnostic source control that rewrites only the GETTABLE/SETTABLE ternaries
into explicit branches changes lvm.c by 16 bytes (GETTABLE 281 -> 278), so the
residual is not primarily the ternary temporary. `mini-join` shows the same
effect without any ternary mystery: `hit_nested` is 346 B for AIRcc, 268 B for
TCC and 71 B for GCC, and every AIR allocator flag leaves the object identical.

## Goal

Recover register homes for block-scoped C locals inside the x64 allocator
without requiring CIR mem2reg and without a whole-function fixed point.

## Design

### 1. Classify frame slots

For every `AIR_FRAME_ADDR` with offset `O` and width `W` in `{1,2,4,8}`:

- Collect every use. Direct `LOAD`/`STORE` address operands are ordinary.
- A `VSET` of the address into an AirVar is ordinary only if every read of that
  var is itself a `LOAD`/`STORE` address operand and the var is never exported
  (no call argument, no store to memory, no raw asm). This is the existing
  `local_use`/`private_frame_only` notion, applied per slot instead of
  per function.
- Anything else marks the slot escaped and ineligible.

Also reject slots overlapped by a narrower or wider access, `AIR_BOUNDS_CHECK`,
`AIR_LADDR` of a block that can observe the frame, and any access in a function
with `AIR_FRAME_ADDRESS`/`AIR_RETURN_ADDRESS` or raw asm.

### 2. Build per-block access facts

One linear scan of values produces, per block, a small entry for each accessed
slot: `(offset, width, reads, writes, first_pos, last_pos, has_call_before_use)`.
Storage is bounded: at most `X64_LOCAL_PROMOTE_SLOTS` (start with 32) entries
per block and 64 blocks, allocated from the compile's existing scratch arena.
If a block exceeds the budget, only the hottest entries are kept; everything
else remains memory.

A slot is *block-local* when all of its accesses are in one block. A slot is
*cross-block* when several blocks access it; cross-block slots keep using the
existing whole-function promotion (callee-saved) and are not part of this pass.

### 3. Assign registers per block

For each block, after the existing incoming-argument and scratch reservations:

- Rank block-local slots by `reads + 2*writes`, then by loop weight
  (`block_counts` when available).
- Give each slot a caller-saved register from the block's remaining pool.
  Callee-saved registers stay reserved for cross-block AirVars.
- Do not promote a slot if the block contains a call/raw asm/bounds check
  between the slot's first and last access, unless a spill/reload around the
  call still wins (cost model: two memory ops per call vs one save/restore).
- Never promote a slot whose value is live across a `JMPI` dispatch unless it
  is rewritten before the next read; per-block caches die at block boundaries,
  so this is automatic.

The block-local home map is consumed by the existing
`x64_promoted_frame_reg()` path. Instead of one function-wide
`registered_frame_slots`/`frame_regs`, the lookup first checks the current
block's map. During allocation the block index is known; during emission the
block owning value `id` is found from a precomputed `value_block[]` array.

### 4. Entry and exit

For a block-local slot with a register home:

- On the first access in the block: if it is a read, emit one load from the
  frame slot into the home; if it is a write, no load.
- Reads and writes inside the block use the home directly. The existing
  `AIR_LOAD`/`AIR_STORE` cases already do this when
  `x64_promoted_frame_reg()` returns a register.
- At block exit: write the home back only if the slot was written and is
  observable afterwards. A block-local private slot with no escape needs no
  writeback at all. If the slot's address was ever materialized as a value, do
  a writeback before any branch out of the block.
- Calls clobber caller-saved homes. If a promoted slot is live across a call,
  either spill/reload it around the call or decline that slot.

### 5. Correctness invariants

- Promotion never runs for a slot whose address escapes.
- A promoted slot is only read in the block that owns its home; the map is
  switched at every block boundary.
- Memory is written back before any edge that can reach a non-owning access,
  and before raw asm, indirect jumps with an unproven target set, or a call
  that could receive the address.
- The default path is unchanged when the promotion set is empty.

## First safe increment

Implement only the narrowest case first:

- one block-local slot at a time,
- width 8, integer or pointer type,
- direct `LOAD`/`STORE` address uses only (no AirVar indirection),
- no call, raw asm, bounds check or `JMPI` in the block,
- at least two accesses (so the load/store pair pays for itself),
- at most four promoted slots per block, using otherwise idle caller-saved
  registers.

This subset already covers the repeated `ra`/`rb`/`rc`/`slot` pattern inside
an opcode block of `luaV_execute` and is locally verifiable: the slot is
written and read in one block, so no writeback is needed. It can be gated
behind `AIR_X64_OPT_LOCAL_SLOTS` and measured per symbol before widening.

## Measurement

- Lua: per-opcode instruction and frame-reference counts using the dispatch
  table attribution (`lvm.c`), before/after, on unchanged source.
- SQLite: instruction count, text size, object SHA, plus bench instruction
  counts with interleaved reps and A/A controls.
- mini-join: per-symbol bytes/instructions/frame/calls for the nested and
  branch spellings.
