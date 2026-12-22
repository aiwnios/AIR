# Checked repeated branches across one bridge

Ordinary AIR folds a branch at the **direct** successor of a known
conditional arm; it also forwards empty blocks. The bounded x86-64 AIRRules
driver can now handle a strictly different shape:

```
source JNZ --selected physical arm--> bridge JMP/NEXT --> later JNZ
```

The bridge must contain a real VSET to another addressless virtual slot, not
just an empty or pure-only block. Both the bridge and the later branch have
one reachable physical predecessor each, with no duplicate arms, implicit
entry, or other reachable incoming path. The path is outside natural loops
and excludes backedges. The prepared graph uses the same predecessor masks
and conservative scalar effect gate as the checked slot-join view. The
explicit probe keeps its stricter no-memory policy. In the native bridge
adapter, already-validated integer volatile loads and stores may stay in
place, but never supply a condition fact: the proof uses only an
addressless slot. Unmarked memory, frame/data pointers, escaping addresses,
calls, unknown control, and debug/profile state still decline.

`air_cfg_prove_bridge_branch` identifies exact taken/not-taken inputs using
the immutable CFG, reuses the established AIR edge comparison and possible
outcome helpers, and requires that both tests read the same I64/U64 slot
with the same type. The original observation, all bridge instructions and
the prefix of the later branch must leave that slot unchanged. A comparison
with a different bound is permitted only where the existing signed/unsigned
relation helper proves a single outcome. Opposite or unknown relations don't
match.

`air_cfg_commit_bridge_branch` checks the same function and revalidates the
full region, normalized predicates, exact CFG arms and chosen outcome.
Only the later branch terminator becomes JMP or NEXT. The source branch,
bridge effects, later computations and all block-local value IDs are
preserved. The generated adapter recomputes liveness for only the resolved
later branch. The native optimizer keeps one attempt per function across
both bridge and repeated-join rules: it prefers the direct repeated join
if selected, otherwise checks the first cheap bridge shape (in block order,
taken before fallthrough). If a proof fails, it does not try another arm.

The executable oracle compares two live slot-writing bridges (JMP/taken and
NEXT/not-taken) against an independent unsigned C expression, unedited AIR
and x86-64 native code. The existing direct-only pass does not fold either
later branch in the fixture. A reachable extra predecessor makes folding
wrong in both the interpreter and native code and is specifically refused.
Clobbers, uncertain comparisons, real loops, stale tests/edges, duplicate
physical arms and unsupported memory/debug effects are separate controls.
The production test enters the ordinary compiler with two conditional
bridges and verifies only one later test disappears. A native test also
checks volatile access width/order and memory results for aliased and
distinct caller-owned objects, both in the bridge and later branch.
