# Canonical SSA with optimized source-line information

The x64 debug sink (`AirFunction.x64_debug`) receives an emitted instruction
PC offset and an opaque producer source-location ID. AIRcc records those
pairs and resolves IDs against its unchanged `SrcLoc` table when emitting
DWARF line rows. The callback has no AirVar index or SSA value ID contract.

Canonical SSA can consequently accept line information using the existing
line-preserving flow admission mode. The normal restrictions on inline/raw
assembly, indirect jumps, unknown memory modes, separate unwind CFI, PGO,
pinned registers, setjmp and hazard certificates remain. This is not a
permission to ignore these separate kinds of metadata.

At SSA destruction, each nonzero location on a surviving instruction must
match its original producer instruction's source ID and line. If it does
not, the canonical candidate is declined. Copies that implement phis or
reload/rematerialize values carry no source ID. LICM clears the ID when it
moves an instruction. An optimized-away expression is not required to retain
a line-table row. The original source-location table and callback are borrowed
unchanged when reconstructing AIR. The existing x64 encoder regenerates PC
offsets after layout; it does not reuse old offsets. The existing source
branch-hint admission remains independent.

This change does not add variable location lists, permit CFI/PGO projection,
or raise canonical SSA's bounded function-size limits. Source-line ownership
is tested in the SSA unit, including a deliberately invalid source ID and
CFI/PGO vetoes. `air_c23_debug_scalar_homes` exercises actual executable code
and DWARF line rows over distinct source paths, verifying that emitted PCs
are instruction boundaries for O2/O3 and forced frame-pointer/CFI modes.
