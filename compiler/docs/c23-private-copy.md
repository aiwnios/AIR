# Opt-in C23 private byte-loop copy rule

`aircc -O2 --air-c-private-copy-loop file.c` enables one experimental rule
on native Linux x86-64 source input. It is off by default; the later
`--no-air-c-private-copy-loop` flag restores the normal pipeline. The pilot
does not run with debug info, kernel code model, LLVM output, or LTO. It does
not change the HolyC compiler, normal C optimization policy, or CIR formats.

```
rule private_byte_loop_copy
  match cfg| byte_loop(head:block, src:local, dst:local, index:local)
  require private_copy(head, src, dst, index, range:copy_range)
  rewrite cfg| bulk_copy(head, range)
end
```

The build-time rule compiler generates the ordered match/prove/edit C
adapter. CIR supplies the facts; the adapter cannot infer a whole CFG or
prove disjointness from a source spelling. An accepted loop has one
reachable entry, one exit, an unsigned induction variable starting at
zero and advancing by one without wrapping, and a literal count from
1 through 128. It transfers one ordinary unsigned byte per iteration
between two distinct, sufficiently large entry-local objects. The proof
tracks both local addresses through indexed accesses, rejects escapes
and unsupported effects, and checks that neither the induction cell nor
the removed definitions are used outside the loop.

The rewrite leaves block IDs intact, replaces the entry store with
existing CIR `copy`, and retires only the three matched loop blocks.
The native emitter keeps responsibility for lowering the copy. A
nonmatching function follows the unchanged pipeline. The matcher scans
bounded functions only (64 blocks, 1024 IDs, 2048 instructions), and
commits at most one rewrite per function. It does not recognize pointer
arguments, overlapping ranges, volatile or atomic accesses, early exits,
nonliteral bounds, reverse traversal, or live induction variables.

Run the structural and native oracle gate with:

```sh
cmake -S compiler -B build/copy -G Ninja -DAIR_BUILD_C23=ON
cmake --build build/copy --target aircc
ctest --test-dir build/copy -R 'air_c23_private_copy_rule|air_rewrite_generator' --output-on-failure
```

The test confirms that 1-, 17-, and 128-byte loops become one copy and
that the rejected functions remain byte-identical in the CIR dump. It
runs stock and enabled AIRcc objects plus a host compiler control against
the same independent checksum and boundary oracle.
