> Historical snapshot of AIRRules at cfa05f3f. The links, commands and generation steps below describe that revision. See the [current C optimizer index](../../optimizer-rules.md).

# Scalar scheduler rewrite tables

[AIRRules](../src/rules/optimizer.airrule) is the source for same-value,
zero-left and three constant-right dispatch groups. The generator emits
ordinary C switches into the build tree. Python-less configurations use
the same checked-in output, not a second rule table. No text is loaded or
interpreted when AIR compiles a user program.

Before matching, the scheduler resolves operands in a barrier-free region
and admits only pure scalar operators and supported integer value widths.
The incoming values may have opaque producers; matching must not turn a
load, call, trap or pin into a pure expression. The scheduler still owns
which producers are observable and applies the same dependencies as before.

- `same_width_value` requires the same resolved operand on both sides
  and a matching result width when retaining that value.
- `zero_left_at_width` requires a masked zero constant on the left and a
  same-width right value. The sealed edit is zero or ordinary negation of
  the matched right operand.
- `rhs_is_zero`, `rhs_is_one`, and `rhs_is_all_bits` use the caller's
  already-masked constant RHS and a same-width LHS. The only allowed edit
  is the one registered for that opcode and fact. ONE remains before
  ALL_BITS when both can match a one-bit value.
- The scheduler checks two constants first, then equal operands, canonicalizes
  commutative operands, and checks left zero before the existing right-constant
  rules. Comparison predicates, target costs and reassociation are still
  handled separately. There is no change in C undefined-behavior policy or in
  the meaning of an AIR shift.

When adding an identity, first show its bit-vector equivalence,
including width boundaries and opaque producers. An unregistered
opcode/fact pair, changed edit, or duplicate case is rejected by the
generator. Test both the admitted and refused cases through the real
scheduler; target-specific choices belong outside this small family.
