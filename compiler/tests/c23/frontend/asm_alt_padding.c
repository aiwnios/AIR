/* Same GNU-as shape as x86 alternative padding: both symbol differences
   are section-local, but the replacement size spans forward labels. */
int main(void) {
    unsigned pad = 0;
    __asm__ volatile (
        "771: nop\n"
        "772:\n"
        ".skip -(((775f-774f)-(772b-771b)) > 0) * "
        "((775f-774f)-(772b-771b)),0x90\n"
        "773:\n"
        ".pushsection .air_alt_replacement,\"ax\"\n"
        "774: .byte 0x90,0x90,0x90,0x90\n"
        "775:\n"
        ".popsection\n"
        "movl $(773b-771b), %k0\n"
        : "=r"(pad));
    return pad != 4;
}
