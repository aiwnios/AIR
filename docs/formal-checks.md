# Selected AIR helper proofs

`tools/prove_memory.sh` runs Frama-C/WP on the actual C definitions and fails
if any generated obligation is not discharged. It needs Frama-C (tested
with 33.0), Why3, Z3 and CVC5. Run `why3 config detect` once if needed.
To use an isolated prover configuration:

```sh
why3 config detect -C /tmp/air-why3.conf
WHY3CONFIG=/tmp/air-why3.conf tools/prove_memory.sh
```

The ACSL contracts cover:

* `air_cmp_chunk`: for valid 16/32-byte vector chunks of a 16–128-byte
  comparison (at least one full vector), every read fits, the final read
  ends exactly at the requested bound, and every byte is covered.
* `air_reload_range`: accepts exactly the encoded 1/2/4/8-byte accesses to
  the specified local/extended incoming-home ranges. Rejection leaves the
  output untouched.
* `air_ssa_meet`: pending predecessors do not lose an established fact.
  Two known facts remain known only when their type, root opcode, 64-bit
  value and auxiliary symbol identity all agree.
* `x64_put`: for valid stream metadata disjoint from a valid backing
  buffer, writes only the committed span and increases length by the
  requested width, or raises failure without changing the existing bytes
  or length.

These properties do not prove the entire optimizer, the instructions
represented by emitted bytes, ownership of the supplied buffers, or the
semantics of external/JIT calls. In particular, proving the SIMD interval
arithmetic does not prove that the *caller’s guest span* is mapped.
The annotations add no runtime code.

## Integer folds and store widths

`tools/prove_integer_width.sh` runs Frama-C/WP on the integer fold
helpers and CBMC (with Bitwuzla) on their exact C implementations. Set
`CBMC` to the executable if it is not on PATH. With an isolated Why3
configuration, run:

```sh
WHY3CONFIG=/tmp/air-why3.conf tools/prove_integer_width.sh
```

The bit-precise checks cover the observable low bits of add, subtract,
multiply, AND, OR and XOR at byte, word and doubleword stores. They
also cover dropping a sign or zero extension when the store is no wider
than the source. They do not prove the frontend's sole-use check or the
target's instruction encoding.
