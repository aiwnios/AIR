# AIR–Aiwnios consolidation

This is a migration plan, not a feature list for today's release. Baselines
for the first stage: AIR 34966bc and Aiwnios 44cdac77. Keep both projects,
drivers, and the existing HCRT buildable while each stage lands separately.

## Assemblair

Flow: GAS-style AT&T, legacy HolyC, or extended HolyC parser -> typed
instruction and symbolic fixups -> target encoder -> section layout and
object writer. A dialect controls grammar, register spelling, operand order,
and source diagnostics. It does not own opcode encodings or object formats.
A target controls registers, widths, addressing modes, fixups, and feature
checks. A writer controls ELF, COFF, or another container independently.

Prove byte and relocation parity on a small x86-64 subset first. The initial
adapter may call the existing AIR integrated assembler, but must not copy
its opcode table. If it temporarily renders canonical assembly, keep that
bridge private and replace it with a typed encoder entry before routing new
frontends by default. Implement additional GAS directives and documented
HolyC grammar independently. Expand to other Aiwnios targets only when
the typed interface can represent their register and relocation semantics.

For inline assembly, distinguish the frontend contract from instruction
effects. The former covers operand ties, read/write operands, early clobbers,
register and memory clobbers, labels and possible successors. The target may
supply implicit register, flags, and memory effects only for known encodings.
Legacy HolyC should initially be opaque and volatile; keep it ordered and
preserve compatibility rather than reasoning from a partial parse. GNU C asm
keeps its existing constraints and qualifiers. Opt-in extended HolyC exposes
those effects explicitly. Volatile is not a substitute for a memory or
register effect, and unknown effects must prevent speculative motion.

Gates: equivalent typed records and bytes across dialects; relocation and
symbol parity; observable memory and flags; ties and early clobbers under
register pressure; branches, unknown effects and volatile ordering. Keep
reg/noreg differential tests until both lower through the shared model.

## Shared backend and optimization rules

Move instruction selection and intrinsic lowering into shared target APIs
in vertical slices; keep language type checking and diagnostics in the
frontend. Model operand types, semantic effects, target features and fallback
rules. Start with one target instruction family and one intrinsic family
used by both C and HolyC, then port a second target before claiming portability.

Prototype a few declarative rewrites inspired by ISLE or match.pd. Specify
guards for width, overflow, floating-point, flags, aliasing and constant
ranges where relevant. Require deterministic generation and differential
checks; leave complicated analyses and scheduling outside the first DSL.

## Shared CIR and calling conventions

Use one driver and retain separate C and HolyC grammars. Lower both into a
new typed in-memory CIR built around compact indexed records and measured
Apter-style locality. Today's CIR v3 sections in native LTO objects are a
versioned file format, not a mandate for the in-memory layout. Keep a
versioned writer/reader with compatibility fixtures separate from the
shared frontend-to-backend API.

Add an explicit x86-64 TempleOS ABI alongside existing System V and
Microsoft modes. Preserve hosted native defaults in aircc and the Aiwnios
wrapper. A validated target ABI description owns argument/result locations,
caller/callee cleanup, stack alignment, saved-register sets, varargs,
unwind and segment roles. Separate frontend type rules from this description.
Reject unsupported signatures and contradictory description settings before
emitting code. Do not silently link artifacts that disagree on their ABI.

For HolyC on x86-64, keep calling convention and the Fs/Gs access model
independent. The working selector name for the latter is
-mholytls-model=. Agree on these compatibility cases before exposing flags:

| Preset | Calls | Fs/Gs access |
| --- | --- | --- |
| Native Aiwnios (default) | Current host ABI plus Aiwnios vararg metadata | Current hosted runtime slots |
| Legacy interop | Classic TempleOS stack convention | Current hosted runtime slots |
| Freestanding TempleOS | Classic stack convention | Real FS:0 current task and GS:0 current CPU |

Preserve ordinary C and non-x64 defaults. E2K keeps its existing dedicated
profile. On the current native x64 SysV path, AH carries the Aiwnios
variadic count metadata and AL remains the standard XMM register count.
Test the full argc/argv pair independently of the eight-bit AH field. The
existing x64 emitter masks that field to one byte; treat 255, 256, and the
current dynamic count path as compatibility cases before selecting a policy.

A scoped HolyC #exe directive may select defaults for subsequent
declarations. It must not relabel earlier declarations or function pointers.
Attach ABI identity to function types and enforce it on redeclarations,
assignments, pointer calls and object boundaries. Where an adapter is
needed, generate it explicitly. A small declarative ABI schema can cover
fixed register roles, stack slots, alignment and cleanup; retain target hooks
for classification, unwind, and segment/runtime behavior.

TempleOS compatibility starts with original compiler output and tests for
stack arguments, register preservation and return behavior. In its native
environment FS addresses the current task and GS addresses the current CPU;
these roles do not authorize a hosted program to change either segment
base. Treat module format, loader fixups, kernel entry and interrupt frames
as separate compatibility gates. A function-call test alone cannot establish
that AIR can build or boot TempleOS.

## Shared checkout, driver and runtime

First prove a single source graph can build both existing products with
unchanged targets, install paths, resources, and outputs. Preserve history,
license notices and third-party provenance. Keep the existing submodule and
out-of-tree build as controls until repository migration and downstream
repinning have a tested, reversible plan.

Add opt-in aircc -std=holyc --jit before routing the Aiwnios wrapper through it.
Test flag translation, exit status, startup, diagnostics, debugger behavior
and runtime compatibility. Put futexes, timers, math and display behind narrow
runtime interfaces. Validate stable PGO and tiering controls before changing
defaults or assuming profile interchange.

First prove an explicitly linked HCRT from AIR-native bitcode, controlling
against the present loader. Inventory host imports, initialization, callbacks,
visibility, TLS and relocations before removing AIWNIOS_IMPORT_SYMS. Add
outputs one ABI at a time: an executable with HCRT linked in; ELF .a and .so;
PE/COFF static library and DLL; then Wasm with explicit imports and exports.
Keep .BIN output/loading and test old consumers. libtempleos is a separate
compatibility API backed by HCRT, not a replacement for ABI tests. Replace STK_ thunks only after mixed native and legacy callers
pass two-way tests during the transition; keep compatibility adapters at
old load/call boundaries, not in new native HCRT objects.

## Portable execution, debugging, language work

Define a versioned validated AIR execution format with specified arithmetic,
memory and call behavior. Compare an interpreter with existing JITs before
expanding targets. Prove a minimal freestanding Wasm-hosted compiler and its
imports and memory behavior before claiming a complete Wasm-native toolchain.

Build airdb around reusable target, symbol, unwind and process interfaces.
Keep the Aiwnios GUI and HolyC command-line/TUI debugger as clients of these
interfaces rather than duplicating symbol and source-location handling.

For a native ELF HCRT build, make DWARF the default debug format. Keep the
existing compressed HCRT2.DBG.Z map for legacy .BIN consumers, with an option
to produce both when the build supports both consumers. The legacy map also
carries help and source-link information; don't replace its contents with
DWARF under the same filename. Keep format-independent source locations,
function and scope ranges, types, and variable locations upstream of format
writers. PE/COFF should target CodeView with PDB support; Mach-O uses DWARF,
which can be packaged in a dSYM. Treat JIT symbol registration and the
lifetime of tiered code as separate from native ELF debug sections.

First gate on x86-64 ELF with an unoptimized HolyC fixture and native HCRT
build: stock GDB must resolve and hit a file:line breakpoint, print a typed
local with a known value, and unwind through a known caller. Check the
linked image, not just the input object. Reuse AIR's final-PC source and
frame callbacks where suitable, and add local locations based on final
allocation. Verify the existing HCRT2.DBG.Z reader and verifier still work
for legacy builds. Verify optimized locations, stepping and unwinding per
target before switching debugger clients.

Add HolyC F32 and posit types only after specifying bit representation,
ABI, conversion and arithmetic. Share reflection through a type-query
interface rather than exposing a frontend's raw AST.

Before a default or repository switch, run both toolchains' native suites,
AIRcc and native/JVM/Wasm CI, relevant Aiwnios platforms, strict self-host,
and archive/shared-library interoperability. Track compile time, memory,
binary size and binary runtime separately, with same-machine controls.
