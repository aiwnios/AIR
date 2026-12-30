# x64 unified SSA allocation budgets

The typed native AOT request still selects unified allocation. Size admission
now budgets the shape of the work instead of independently limiting IR values,
blocks and variable names. Before selection, estimate linear state + three
dense bit matrices (9 MiB); after lowering, account for four matrices spanning
**only mutable** names (48 MiB). These are admission weights, not a promise
that the process RSS stays below either number. Public AIR format and ABI
limits are unchanged. Checked unsigned 64-bit arithmetic precedes allocation.
The expanded object bank has an independent 96 MiB cap; the optional scheduler
pressure hint retains a six-MiB primary matrix/64M-word propagation ceiling.

When the legacy 262,144-interval bank could fill, count actual live-in bits,
add the already-created intervals and bounded headroom for local/split ranges,
and cap at 32 MiB for intervals plus estimated verifier/index scratch. This is
a budget, not permission to assume a missing range: if a required range cannot
be represented or allocated, abandon the trial. A 64M-edge web-construction
budget also protects extreme fan-in. Occupancy counts use 32 bits; the mask
of physical registers is still 16 bits. The allocator verifies edges, ranges,
homes and call clobbers as before. No storage is silently reused after refusal;
the existing transactional rollback retains the ordinary allocator.

This targets thin, large control-flow graphs. It does not certify performance
for an arbitrary large function or change foreign ABI, setjmp or SIMD gates.
The `resource_shaped_ra` regression checks thin vs dense admission, impossible
dimensions and exact segment-growth/decline boundaries.
