# Cross-statement GNU x86 assembly compatibility boundary

AIR compiles an inline assembly template as a measured, opaque fragment.
Operands and clobbers are explicit, and control edges are explicit with
`asm goto`. This preserves C optimizer and register-allocation invariants
and permits a single template to carry labels, nearby branches, balanced
side sections, and validated relocations.

TinyCC 79ba990875c3c316f8cd06672896063e38f40887's `tests/tcctest.c`
also tests assembler state *between* C inline-asm statements. GCC 16.2.1 at
the upstream reference flags emits these examples in one assembler stream;
the AIR standalone measurements do not inherit that state:

- `asm_dot_test` at line 3748 changes sections, reassigns symbols holding
  the assembler location counter, and jumps from several asm fragments
  into another fragment's `p0` label. The source uses `%eax` as an
  undeclared live value across the hidden edge.
- GCC's resulting `p0` stores directly into an RBP-relative C local.
  AIR generally sets up a register holding the output object's address
  *before* emitting its assembly. A raw jump to the authored label
  would skip that setup; merely accepting the directive or relocation
  would produce incorrect machine code.
- `asm_pcrel_test` at line 3789 also uses forward/backward numeric labels
  and implicit register values across separate asm statements. Renaming
  labels by fragment would lose these references; preserving only numeric
  label spelling without preserving assembly layout is also insufficient.

## Safe implementation direction

A compatibility extension would require a function-scoped assembler-symbol
and fragment-placement plan, with explicit code/data section mapping. It
would need a stable ordering for position-sensitive arithmetic and symbol
reassignment, and verified final lengths or fixed-width cross-fragment
encodings before AIR resolves the surrounding native addresses.

A raw transfer across fragments must be represented in the C CFG, or
supported only in an explicitly closed region with its own control and
register state. To enter another fragment through the C CFG, capture
authored live-outs into typed homes, take the normal edge and target
operand setup, then restore authored live-ins without overwriting pinned
inputs. An implementation cannot assume only one GPR is live; flags,
floating-point state, ABI clobbers, and stack or VLA lifetime changes
would each require a supported contract. Names that cannot be resolved
uniquely, arbitrary re-entry inside templates, or use of unspecified
registers should remain diagnosed until their semantics are modeled.
Default `asm` behavior must not silently substitute bare linker jumps
for these CFG edges.

For portable GNU C, use a single template for local assembler-label
relations, and `asm goto` plus explicit outputs/ties for a transfer to
another C block. That form already lowers with native AIR and requires
no implicit machine state.

## Isolated bridge model

```sh
sh tests/c23/experiments/asm-island/run.sh /absolute/path/to/aircc
```

The original, standalone GAS model verifies fixed-size `E9 rel32`
cross-fragment transfers and whole-function label differences with padding
of 0, 127, 128, and 511 bytes. A positive model captures an authored EAX
output, runs C-style target address setup, then restores EAX before the
consumer. A negative control jumps directly to the authored target and
writes to a sentinel instead of the intended destination. The C driver,
compiled with native AIR at `-O0` and `-O2`, verifies both outcomes for
257 inputs in each mode and checks an equivalent explicit `asm goto` edge.
This is a model, not production lowering of cross-statement asm.

## Separate project gates

With self-built AIR at revision cd7eb41917d41aac98b80a086de003c5fbf72962
(stage 2 and 3 artifact digests identical), all audited TinyCC product
translation units built with AIR. The strict all-AIR upstream `make test`
stopped compiling `test.ref` at the cross-statement asm above.

In a separate build copy, the same AIR-built TinyCC and libtcc ran the
unchanged upstream test recipe's `_all` target after a stock clean and the
creation of an independent GCC 16.2.1 reference. This passed the actual
TinyCC suite, including `test3`, bound tests, 137 `tests2` cases, and 24
preprocessor cases. Only the reference arm ran GCC's C frontend; the test
arm used native AIR where a host C compiler was requested and otherwise
the already AIR-built TinyCC, with GNU toolchain use for assembly/linking.
Product hashes were unchanged. Neither result means that AIR can compile
the cross-statement asm oracle directly.

## Native C IR handoff

The frontend can now model a bounded authored transfer: a final literal
`jmp name` to another fragment's initial `name=.` or `.set name,.` in the same function.
The entry fragment must have only validated straight-line authored
instructions, no externally named uses, no dynamic stack lifetime, and at
most one original fixed local memory output. The source must definitely
define every authored register value read at the destination. A separate
rule recognizes equally proven register handoff between adjacent asm
statements without an intervening C statement or label.

The frontend removes admitted hidden jumps, captures only necessary
registers into typed homes, and emits ordinary C IR jumps. A distinct entry
fragment restores physical inputs through typed fixed constraints before
running the target asm; ordinary C execution still uses the original
variant. Fragments receive fresh assembler IDs. Flags, arbitrary direct
or indirect control transfers, raw stack/frame mutation, and unproved
register inputs are outside this subset. Separate verified assembler
layout is still required for numeric labels and cross-fragment symbols.

## Production bounded placement

The experimental model above does not assemble production output. Native
CIR now exposes recognized hidden C transfers and their live GPR values
as ordinary typed CIR edges. After that pass, x86 AIR collects remaining
assembler symbol facts per function, in the fragments' source serial
order. It recognizes scoped numeric labels, simple names assigned the
location counter, and aliases of an existing local snapshot. A use before
a later assignment keeps the earlier snapshot. Normal ELF linkage
directives, including a weak alias to a global C definition, still follow
the independent ordinary path.

Primary `.text` markers are identity operations only in the actual primary
text section. A fragment's paired `.data` and `.previous` become balanced
section directives without introducing implicit state in later fragments.
For recognized cross-fragment RIP-relative data/address operands, the first
measurement uses an equal-width zero displacement. For a same-section
difference in `mov` to an explicit 32-bit register, it uses an imm32 zero.
These are layout occupancies, not code emitted to the user. Final syntax
retains unique real labels and their address differences; it is rendered
with the same typed operand bindings and then reassembled in the full
translation unit. Local ELF begin/end symbols must describe each measured
span at exactly the expected length in its executable section, even for
`-S`. Only this verified assembly is returned. A test that adds a byte
at the final measurement stage must fail instead of silently moving
native code.

This is intentionally not an arbitrary assembler interpreter. It rejects
nonlocal C control edges that lack the CFG/live-state proof, unpaired
section switches and attempts to expose function-local assembler
snapshots as external labels. Debug or unwind modes still need an
independent proof for opaque inline stack effects.

## Verified all-AIR TinyCC gate

Frozen AIR `416884f83ad2781a37b756cd4b96ea91fab99834` built itself; stages
2 and 3 matched byte-for-byte. Its stage 3 built `tcc`, `libtcc.a`, and
unaltered `tcctest.c` from TinyCC `79ba990875c3c316f8cd06672896063e38f40887`.
The original upstream `make test` ended with `ALL TESTS PASSED`.
The process audit recorded 22 target invocations, zero host C invocations,
zero forbidden frontend invocations, and zero wrong-stage invocations.
GNU assembly/link tools are used; no other C frontend builds the reference
or any target object. Independently, the AIR and GCC 16.2.1 reference
executables produced identical 1,068-line stdout under the same environment.

From the AIR checkout (use fresh directories and a local pinned TinyCC Git
checkout):

```sh
python3 tests/c23/realbuild/self_host_gate.py \
  --repo "$PWD" --rev 416884f83ad2781a37b756cd4b96ea91fab99834 \
  --out /tmp/air-tiny-bootstrap -j6
python3 /tmp/air-tiny-bootstrap/source/tests/c23/realbuild/clean_project_gate.py \
  tinycc --repo /path/to/tinycc --cc /tmp/air-tiny-bootstrap/stage3/aircc \
  --bootstrap-proof /tmp/air-tiny-bootstrap/report.json \
  --cc-arg=-fgnuc-version=5.1.0 --out /tmp/air-tiny-evidence -j4
```
