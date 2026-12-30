# Private scalar snapshots (research option)

On x86-64 System V at O2/O3, `--air-c-private-scalar-snapshot` tries a
post-inlining CIR transform: `memcpy(&private, src, sizeof private)` and
the single exact-width integer read of the home in that same block are
replaced by one unaligned scalar read **at the original copy**. This timing
is essential: a call between the copy and the use may overwrite the source.
No alignment, restrict, alias-class, or effective-type fact is asserted.

Only 1/2/4/8-byte private homes with no other pointer use qualify.
Volatile/atomic accesses, aggregate reads, multiple reads/writes, escaped
addresses, inline-assembly functions and special control/ABI cases are not
rewritten. Inline allocator homes stay intact. The pass is explicitly opt-in;
`--no-air-c-private-scalar-snapshot` is the veto. It does not change AArch64,
RV64 or Windows policy. `AIR_SROA_TRACE=1` prints actual admissions. The
focused CTest compares both tiers and flag order with a GCC-linked runtime
oracle for unaligned inputs, mutation and pointer escape.
