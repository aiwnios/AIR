# AIR and Aiwnios: consolidation checkpoints

The migration has two independent axes: repository layout and runtime
semantics. Moving files into one repository should not change how an existing
Aiwnios binary boots. Switching the compiler, import ABI or HCRT format should
be a separate, measurable change.

## Repository layout and the first compiler slice

Start by importing the exact AIR tree already referenced by Aiwnios as regular
files at `compiler`. Bring that AIR commit into the merge ancestry. CMake,
Bazel, the JVM runtime and scripts keep their source paths. Replace the submodule
checkout check with an in-tree source check. Upgrade to the newer AIR compiler
only once a no-submodule clone builds the pinned baseline, and keep the original
repositories and their default branches unchanged while qualifying the pilot.

AIR owns instruction encoding, typed target operations, runtime-independent
intrinsics, register allocation and optimization rules. C and HolyC own
parsing, name lookup, language types, diagnostics and the lowering of language
semantics. Start with one target operation shared by both frontends, then
remove duplicate lowering only where machine code and effects agree.

The canonical [optimizer.airrule](../src/rules/optimizer.airrule) holds
the scheduler identities and annihilators as typed declarative rules.
Generated C uses bounded switch dispatch at compile time. The bootstrap
can use checked-in outputs without an additional runtime dependency.
See [scalar scheduler rewrite tables](scalar-rewrite-rules.md) for rule eligibility and tests.
Rules do not introduce new transformations. Keep type, effect and cost
preconditions explicit before extending the rule language toward ISLE or
`match.pd`-style patterns. Maintain C-only bootstrap and test baseline
optimization output before changing cost heuristics.

## Assemblair and inline assembly

Give dialect parsers a typed instruction/operand contract, backed by AIR's
emitter. Keep object writing and relocations behind target-specific sinks,
so parsing an inline block does not require an ELF round trip. GAS-style
and HolyC-style statements must converge on the same instruction model,
not on a shared textual translation. A first parity gate should compare
emitted bytes, instruction sizes, relocations and errors for register, SIB
and symbolic memory forms against both existing implementations.

Model register, flags, memory, control and stack effects separately from
syntax. Legacy HolyC asm stays volatile and conservative. Extended HolyC
and GNU-style asm may declare operands, memory effects and clobbers, with
unknown cases retaining barriers. Hold scheduling or register-allocation
changes until differential tests cover clobbers, calls, labels, stack
symbols, `reg`/`noreg` assignments and real HCRT startup.

## HCRT, runtime, entry points and formats

Before removing any symbol import mechanism, inventory the host exports and
imports used by early boot, dynamically loaded code and older `.BIN` images.
Linking HCRT through AIR bitcode does not make the guest symbol table or
external plugins disappear. First define a versioned host/guest ABI and a
bootstrap manifest; run the new lookup path alongside the legacy symbol
import and compare the results. Only remove the old default once normal,
standalone and legacy boot paths agree.

Split scheduler, timers, futexes and platform I/O from the host UI and math
layers at existing runtime boundaries. Start with one backend and real
lifecycle tests. Keep the existing Aiwnios runtime and C23 CLI intact while
adding a genuine `aircc -std=holyc --jit` entry. The eventual `aiwnios`
wrapper translates old flags; it does not invent a second compiler driver.
Produce one working native AIR-LTO HCRT artifact first, then qualify
`.so`, `.a`, Windows import/static libraries and DLLs, legacy `.BIN`, and
Wasm against the same export manifest. A future libtempleos sits above
that runtime boundary, not inside the AIR compiler.

## Later language, VM and debugger work

An AIR bytecode interpreter needs a versioned portable instruction and
memory model, host-call ABI, verifier, and semantics shared with the JIT.
The current AIR LTO object payload is not that portable VM contract.
Interpret on a host without a JIT; compare against native JIT and Wasm
on the same program and imports. Build AIRcc for Wasm as its own target,
rather than inferring that it works because HCRT is portable.

Preserve reflection metadata explicitly between parsing, linking and
debug records. Put shared stepping, breakpoints, source mapping and
register views in AIR-facing debugger APIs, using the existing target
debug primitives. Airdb can use those primitives without making a debugger
dependency part of normal compilation. Add HolyC F32 and posit types only
after specifying conversions, ABI classification, layout, representation
and rounding, and test the agreement of C, HolyC, JIT, VM and AOT separately.
