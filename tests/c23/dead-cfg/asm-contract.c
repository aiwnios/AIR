/* Basic asm may contain ELF-level contracts beyond reachable C control flow. */
void keep_contract(void) {
    return;
    asm(".pushsection .air_dead_metadata,\"a\"\n"
        ".globl air_dead_asm_value\n"
        "air_dead_asm_value:\n"
        ".byte 73\n"
        ".popsection");
}
/* A recognizable instruction prefix doesn't bless the following statements,
   even when this version of the asm is extended rather than basic. */
extern int unavailable_dead_component(void);
void keep_extended_contract(int value) {
    if (0) { unavailable_dead_component(); return; }
    return;
    asm volatile("movl %0,%0\n"
                 ".pushsection .air_dead_metadata,\"a\"\n"
                 ".globl air_dead_extended_value\n"
                 "air_dead_extended_value:\n"
                 ".byte 42\n"
                 ".popsection" : "+r"(value));
}

/* A trap as the first instruction cannot make following directives dead. */
void trap_and_contract(void) {
    if (0) {
        asm("int3; .pushsection .rodata.air_trap_payload,\"a\"\n"
            ".globl air_dead_trap_value\n"
            "air_dead_trap_value: .byte 29\n"
            ".popsection");
    }
}
