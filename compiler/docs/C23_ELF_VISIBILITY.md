# ELF visibility and position-independent addresses

GNU declaration visibility is carried by the typed C module, separately
from C type identity. Native assembly emits the appropriate ELF symbol
directive for definitions and actual relocatable uses. An unused hidden
external declaration does not create an undefined ELF dependency.

In the x86-64 small PIC model, a required hidden or internal symbol cannot
be resolved to a preempting definition in a different ELF image. Its
address is emitted directly as a RIP-relative LEA with a PC32 relocation.
A default-visible address can still be preempted. Hidden undefined weak
symbols can still resolve to the absolute null address, so they also
retain the ordinary address-slot path. Taking an address at run time is
distinct from storing a pointer in a static object: a real static pointer
initializer still has an absolute ELF data relocation.

This distinction is essential for x86 Linux's vDSO. Its VVAR page symbols
are declared hidden and assigned by the linker script at fixed displacements
from the vDSO, so the code must form their addresses relative to RIP.
Absolute address slots for these symbols can make GNU ld emit placeholder
relocations and a `DT_RELA` tag even when no live relocation remains.
The kernel's final `vdso2c` generator rejects such a dynamic relocation
table. The address uses must be corrected before linking, not stripped
afterward. Separately, genuinely unused block-scope static data is not
emitted; reachable pointer-containing objects still retain their required
relocations.

The native smoke tests inspect both PC32 and preserved absolute relocation
forms and run a shared-object interposition control at `-O0` and `-O2`.
The control overrides a default-visible variable while leaving hidden,
internal, and protected definitions and an absent hidden weak reference
unchanged.
