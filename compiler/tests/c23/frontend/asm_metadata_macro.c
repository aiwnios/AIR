void metadata(int reg) {
    asm volatile("nop\n"
                 ".pushsection metadata_note,\"a\"\n"
                 ".macro count_regs reg:req\n"
                 ".set .Lmetadata_i, 0\n"
                 ".irp r,ecx,edi,esi\n"
                 ".ifc \\reg, %%\\r\n"
                 ".long 0x11223300 + .Lmetadata_i\n"
                 ".endif\n"
                 ".set .Lmetadata_i, .Lmetadata_i+1\n"
                 ".endr\n"
                 ".endm\n"
                 "count_regs %0\n"
                 ".purgem count_regs\n"
                 ".popsection\n"
                 "nop"
                 :: "D"(reg));
}
