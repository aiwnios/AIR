# x86-64 native inline assembly relocations

The C frontend preserves a symbolic `"i"` input as a CIR symbol and signed
addend only when its address is statically known without truncating it.
A symbolic operand may be used only in a scalar data directive in a
balanced side section. It does not generate a C load or register input.
The assembler resolves those side-section records in the ordinary ELF
link; changing their targets does not change the function's measured text.

A nonzero relocation targeting the primary code section is rejected
except for the explicitly verified forms below. A direct `call`
or `callq` to a literal symbol may optionally use `@PLT`.
Zero-byte markers are inserted before
matching instructions only during the isolated GNU assembler measurement.
Every accepted relocation must match its marked instruction and symbol,
the five-byte x86-64 E8 encoding, zero displacement bytes, and
`R_X86_64_PLT32` addend -4. The final assembly replays the original authored
call. The near direct encoding has no shorter variant to change the
placement of subsequent AIR machine code.

AIR treats raw fragments as memory and caller-save register barriers and
gives functions containing them a real aligned stack frame. The asm author
is still responsible for the ABI at the actual call, including argument
registers and any stack adjustment in the template. A callee-save GPR
named by a clobber or a fixed operand is reserved from C allocation and
saved once in the function's ordinary pin homes. Inputs and outputs are
copied between disjoint scratch and fixed homes without modifying that
incoming save. A pure callee-save clobber, such as the x86 Linux user-copy
call's EBX, uses no scratch register. This keeps a call from ever finding
the ABI save in an unrelated volatile register. If a fixed register also
appears in the clobber list, that conflict is still rejected.
An explicit asm-goto statement can also jump to a numeric label in one
verified executable auxiliary block. The primary branch must be an E9
rel32 and its measured PC32 relocation must point exactly to that
block's marked entry. An auxiliary block is either an unconditional
exit to a generated asm-goto successor or a typed RIP-relative byte
test with a conditional and an unconditional exit to such successors.
The verifier checks the complete auxiliary instruction extent, the
expected relocations, section flags, and the actual successor stub
offsets; it does not allow hidden exits, a fallthrough, or an external
branch. Moving the auxiliary section at link time cannot shorten those
cross-section instructions.

Cross-statement assembler labels, arbitrary relocated text, and general
section or layout manipulations are not supported by this path.

`tests/c23/native_smoke.py` checks PIE linking and runtime behavior at both
optimization levels, including a direct call whose callee checks stack
alignment and overwrites caller-saved GPRs. It compares exact primary code
bytes when only relocation destinations change and checks the ELF
relocation records separately. `tests/c23/direct/asm_side_sections.sh`
independently checks balanced side-section emission.

## Fixed-address weak movabs

For explicitly non-PIC code, a complete two-statement fragment may name
a literal weak symbol and load its eventual address into a 64-bit
`"=r"` output with `movabs`. It can also add one literal `"i"` operand,
as in Cosmopolitan's `GetStaticStackAddr`. The standalone GAS object
must contain exactly one 10-byte MOVABS to the allocated register, with
one `R_X86_64_64` relocation at the zeroed eight-byte immediate. The
relocation must reference that exact undefined weak symbol and addend.
No labels, other instructions, or data emitters are part of this form.

PIC and PIE code generation reject it. This does not make the resulting
non-PIC object appropriate for dynamic position-independent linking:
the fixed-address linker resolves the symbol as a link-time constant.
Use a strict linker policy such as `-z text` when testing dynamic links
to reject text relocations; the compiler's linker policy is unchanged.

## Small record register inputs

The x86-64 native frontend accepts ordinary struct and union inputs of 1,
2, 4, or 8 bytes with GPR-only constraints such as `"r"`, `"q"` and
`"a"`. The operand carries the object's raw bits, not its address or a
conversion of any member. The exact-width load also works on packed
records, and applies even when the template doesn't print the operand.
Aggregate register outputs and new volatile, atomic, or named-address-space
record register operands are not supported. Existing memory constraints
and tied operands retain their previous rules.

## In-place code alignment

On x86-64, the native backend supports inline `.align`, `.balign` and
`.p2align` with literal power-of-two alignments up to 4 KiB, the GAS
default NOP fill or literal `0x90`, and the optional literal maximum
skip. Arbitrary fill bytes and layout expressions are rejected. Existing
balanced side sections use their independent assembly rules.

Measuring at section offset zero is incorrect: real GCC-style templates can
interleave instructions, forward branches and aligned labels. We select the
largest in-place alignment as a floor on function entry alignment. AIR then
resolves each such fragment before emitting it, at the actual native
function-relative offset after the prologue and operand setup. The GAS
measurement starts with a synthetic prefix equal to that offset modulo
the fragment's maximum alignment. The prefix never reaches the output;
the measured width, including any actual NOP pads, participates in normal
AIR label/branch/CFI offset computation.

Before publishing assembly, a second GAS invocation verifies the real
begin/end markers in the complete translation unit's ELF code section.
It checks the span, the ELF section's guaranteed alignment, and the
fragment's actual starting phase. Side-section/typed-symbol relocation
checks and the existing cross-fragment placement proof remain in force.
There is no extra GAS measurement per possible phase and no guessed
padding or C compiler fallback.

The native smoke test runs the GCC and AIR binaries at O0/O2 with CFI.
It covers real local forward/backward branches, multiple alignments in an
explicit code section, both applied and skipped max-padding cases, and an
aligned typed symbolic load. It also corrupts the full-TU measurement at
a point whose span stays the same and checks that a wrong starting phase
is rejected. An unmodified Linux v6.12 `arch/x86/lib/delay.c` Kbuild
receipt passes direct native `-c` and `-S` replay. The two local delay loop
targets are both 16-byte aligned, as in the separate GCC control (the
first padding width differs because the surrounding code differs).

## x86 flag outputs

An `=@ccX` output names a condition, not a substitution or an allocatable
GPR. The compiler appends one `SETcc` per output to compiler-owned frame
bytes before resuming normal code. A group of captures observes the same
FLAGS because `SETcc` does not change them. For explicit asm-goto edges,
the existing successor stubs use only MOV and JMP before reaching the
common capture point. The C addresses are evaluated once before the
statement. Its byte captures are zero-extended and written to the full
integer destination afterward. The implementation handles integer
outputs through 64 bits, rejects alternatives and direct template
references to flag outputs, and defines `__GCC_ASM_FLAG_OUTPUTS__` on x86-64.

Compiler-owned frame references use the final native frame displacement,
including when AIR legalizes integers into a temporary function copy. The
normal GAS verification pass checks the complete reassembled span before
output. Flag captures add no GPR pins, do not loosen authored CFI checks,
and do not require an external C compiler.

On pinned GCC `5115c7e447fc07457443df874bf57840e8316d5f`, the original
`gcc.target/i386/i386.exp` flags compile selection (cases 0, 1, 2, 3,
4, 5, and 7) went from 0 PASS, 13 FAIL, 26 UNRESOLVED to 23 PASS, 16
FAIL, 0 UNRESOLVED together with `-fno-ident` support. GCC 16.2.1 passed
39/39. Both unmodified SETcc scan cases (1 and 2) pass completely. Cases
3 and 4 check a GCC optimization that turns flag use into a direct
conditional branch; AIR materializes the value. Native smoke checks
GCC and AIR O0/O2 with CFI, condition aliases, several simultaneous
outputs and integer widths, read-write inputs, fixed registers, alignment,
and asm-goto edges.

Flag condition, alternatives and provably invalid output types are now
diagnosed during parsing, including under `-fsyntax-only`. Once an
operand is fully parsed the frontend can continue to later independent
errors, while suppressing all code generation. Both original diagnostic
cases 0 and 5 now pass in full. The same compile group is at 26 PASS and
13 FAIL, with only the direct-branch optimization scans remaining.

The original vetted runtime case `asm-flag-6.c` passes both DejaGnu
assertions after adding the explicit GNU `__builtin_abort()` spelling.
That builtin lowers to a nonreturning call to the actual target `abort`
symbol, not a replacement hardware trap. A freestanding object keeps
the external relocation for its runtime to supply. Hosted smoke runs
check normal execution on the untaken path and SIGABRT on the taken path.

## AT&T alternatives and the red zone

The native x86 C compiler uses GAS AT&T syntax. For an extended asm
template it selects the first arm of `{att|other}` before inspecting
operands, labels, or section effects. Escaped `%{`, `%|` and `%}` remain
literal after operand expansion. Basic asm has no template expansion.
Selected text still goes through normal GAS measurement and ELF checks.
This does not implement Intel mode or an assembly-text-only fallback
for instructions GAS cannot assemble.

The GNU `redzone` clobber is honored without adding per-fragment stack
adjustments. Any function containing AIR raw assembly has a real stack
frame. Compiler homes, spills, and call argument storage are allocated
inside it, never in the 128 bytes below the current RSP. The raw
statement remains a memory and scheduling barrier. This clobber does
not waive unwind checking for authored stack operations.

On pinned GCC `5115c7e447fc07457443df874bf57840e8316d5f`, the original
`gcc.dg/asm-redzone-1.c` gained its compile PASS and original
`gcc.target/i386/asm-redzone-1.c` gained both compile and runtime PASS
under genuine DejaGnu. Both match GCC 16.2.1. The runtime run was
sandboxed, with no alternative compiler. A separate GCC/AIR O0/O2
fixture overwrites all 128 red-zone bytes, checks C locals and dialect
selection, and verifies exact ELF bytes for escaped and basic literals.
