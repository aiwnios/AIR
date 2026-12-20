# AIR CIR artifact v2 and v3

AIR's .air.full.cir payload is a private Linux/x86-64 SysV LP64 format,
not GCC GIMPLE or LLVM bitcode. A module consisting entirely of v1-shaped
functions is still written as v1. The reader accepts v1, v2, and v3, including mixtures
in one link. V2 can represent scalar integer and pointer functions with
conditional branches, jumps, return and unreachable terminators. This
covers common branches, joins, and loops without retaining their C sources.

A v2 function records its next value ID and block count as little-endian
32-bit integers. Each block contains a 32-bit instruction count followed by
its complete instruction records. Blocks retain their nonzero, one-based
identities; values may be sparse. New instruction tags are 28 for jump,
29 for conditional branch, and 30 for unreachable. A jump has one 32-bit
block operand; a conditional branch has two, in true/false order.

AIR verifies structure, edge ranges, definition uniqueness and dominance
before replay. A value from one branch cannot be used at a join it does
not dominate. A dead block can contain only the frontend's unreachable
placeholder, and branches cannot target the parameter-binding entry. A
module may contain up to 4,096 functions. Each v2 function admits up to
256 blocks, 8,192 instructions, and value IDs up to 8,192. All versions
are capped at 8 MiB per artifact, with at most 64 MiB for reader slabs.
Unsupported constructs are rejected for the whole module.

V2 does not add floating-point or aggregate function ABI support, switches,
computed goto, inline assembly, arbitrary linker inputs, or multi-block
cross-TU inlining. A replayed multi-block function can call eligible scalar
leaves imported by AIR's existing LTO passes. The host linker still sees
ordinary ELF machine code in the object's native fallback.

## Version 3: typed callback calls and small aggregate copies

V3 retains the v2 CFG rules and adds fixed-prototype, scalar SysV indirect
calls. At a call with no ELF symbol, the callee operand must be a defined,
dominating pointer value. Such a call cannot carry a direct-call, LTO
import, variadic, alternate ABI, or returns-twice flag. Older wire versions
still require a direct named callee. The compiler models indirect calls as
actual calls, not as candidates for importing a function body.

A new v3 tag, 31, represents a memory-only aggregate copy of 1–128 bytes.
Its layout records size, alignment, flags and ABI class in four bytes.
Size must be a multiple of the power-of-two alignment (at most 16), and
both addresses must be defined, dominating pointer values. The instruction
has no result. This does not add aggregate arguments or results, volatile
or atomic copies, or a call to a runtime memory helper.

In zlib 1.3.1 this allows persistent artifacts for deflate.c, which uses
indirect callbacks, and inftrees.c, which copies Huffman table entries.
inflate.c and infback.c still exceed the 256-block
limit (710 and 443 blocks respectively), and both use switches that this
format does not yet support.
