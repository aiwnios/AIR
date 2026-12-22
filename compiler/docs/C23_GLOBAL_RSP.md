# GNU file-scope stack pointer binding on x86-64

Linux's
[`arch/x86/include/asm/asm.h`](https://github.com/torvalds/linux/blob/adc218676eef25575469234709c2d87185ca223a/arch/x86/include/asm/asm.h#L215-L224)
declares a global register name for the hardware stack pointer. The C frontend
accepts this bounded GNU extension for canonical `asm("rsp")` and a full-width
unsigned integer or pointer. A C read samples the architectural register via
AIR's stack-save operation, which also preserves ordering across dynamic stack
allocation and restoration. It does not read an ELF global, a local object
home, or the address of the compiler's frame. No storage symbol is emitted.
Each translation unit that needs the name declares the same register; none
needs to define or reserve a separate common symbol at link time.

A direct inline asm operand accepts `"r"` input or `"+r"` for Linux's balanced
stack constraint. Templates see real `%rsp` with no allocation, swap, load, or
compiler writeback. The asm statement has a regular frame and existing AIR
register/memory barriers. As with GNU extended asm, the author must restore
the stack before reaching any C successor. This is not an analysis that
validates arbitrary authored stack-switching instructions.

C assignment, address-taking, initializers, conflicting external declarations
and other operand constraints diagnose. The extension does not support
`rbp` (which has an independent frame-pointer contract) or global bindings to
allocatable GPRs: those would need whole-program register/ABI rules. Ordinary
block-scope GNU local register operands remain separate.

The regression compares exact hardware reads before/inside/after VLAs, verifies
the SysV alignment seen by a real call instruction inside asm, uses independent
translation units, and checks that no ELF register storage was emitted:

```sh
sh tests/c23/global-rsp/run.sh build-c23/aircc gcc
```
