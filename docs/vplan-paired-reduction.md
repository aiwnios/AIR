# Complete-pair qword reduction (experimental)

`--air-vplan-paired-reduce` is an explicit, default-off native x86-64
counted-loop policy. Neither the existing affine matcher nor normal vector
memory legality accepts `i ^ 1` as affine. The separate grouped matcher
recognizes two modulo-64-bit additive read/modify/write updates only:

```
D[i ^ 1] += X[i];
D[i]     += Y[i];
```

or the second contribution formed by multiplying the two unsigned 32-bit
halves of `X[i] ^ Y[i]`. This is a typed expression/operand proof, not
function or source name recognition. It requires a literal, positive even
trip count, zero start, exact unit 64-bit induction, qword accesses with
no extra loads/stores and no volatile/atomic/call/trap or surviving local
state in the transformed loop. A true trap is never treated as an assume.

For each adjacent pair `j,j+1`, the scalar destination sequence is
`j+1,j,j,j+1`. The per-location contributions are independent of the old
value except for associative wrapping addition. Therefore, after a whole
pair, the final result is `old D[j] + X[j^1] + contribution[j]`. There is
no dependence that crosses that pair. The vector factor is exactly two
qwords, unroll steps are even, and any unprocessed tail remains scalar.
Odd starts/trips and unknown trip counts are deliberately not admitted.

The full destination span is runtime-checked against *both* source spans
before choosing the grouped path (even when ordinary scalar TBAA would
permit lane-wise use). Source/source overlap is allowed; destination/source
alias falls back to original scalar order. The existing VPlan address-wrap
and range checks still apply. Like existing memory vectorization, the proof
assumes the original nonvolatile accesses are valid; it must not be used to
move a real explicit trap or other observable operation. The original loop
is retained as guard fallback.

The new lane modes are 128-bit memory RMW operations consuming all three
address operands, including the old destination, and returning the
original destination address. The x64 SSE2 lowering uses unaligned MOVDQU,
PSHUFD 0x4e to exchange qwords, PADDQ, and for the split-product mode a
PSRLQ by 32 and PMULUDQ (full 32x32 unsigned products). Every input is read
before any store. The existing VPlan cost/size policy can still reject
a technically legal but unprofitable loop. `AIR_CV_TRACE=1` distinguishes
proof, cost rejection, and selected `paired-reduce` plans. No public
AIR opcode/wire IDs change. The experimental modes are not emitted for
non-x64 targets, no-SSE, LLVM/AIRBC modes. Raw interpreter requests for
these new native-only modes return unsupported rather than reinterpret
unknown lane ops. Existing vector-home SSA conservatively declines the
three-input RMW until it has explicit handling for it.
