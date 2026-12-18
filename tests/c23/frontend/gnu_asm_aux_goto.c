/* A fixed-length near jump into executable auxiliary code, which has no
   hidden C edges: both successors use the extended asm-goto contract. */
static unsigned char feature_bytes[3];
#ifndef MODEL_SECTION
#define MODEL_SECTION ".air_aux_goto"
#endif

static __attribute__((noinline)) int read_feature(unsigned mode) {
    if (mode==0) return 7;
    __asm__ goto(
        "jmp 6f\n"
        ".pushsection " MODEL_SECTION ",\"ax\"\n"
        "6: testb %[mask], %a[byte]\n"
        "jnz %l[enabled]\n"
        "jmp %l[disabled]\n"
        ".popsection\n"
        : : [mask] "i"(0x10), [byte] "i"(feature_bytes+2)
        : "cc", "memory" : enabled, disabled);
    return -1;
enabled:
    return 9;
disabled:
    return 11;
}

static __attribute__((noinline,section(".air_second_goto"))) int always_side(void) {
    __asm__ goto(
        ".pushsection " MODEL_SECTION ",\"ax\"\n"
        "7: jmp %l[success]\n"
        ".popsection\n"
        "jmp 7b\n"
        : : : : success);
    return -1;
success:
    return 23;
}

int main(void) {
    for(unsigned x=0;x<256;++x){
        feature_bytes[2]=(unsigned char)x;
        if(read_feature(x)!=(!x?7:x&0x10?9:11)||always_side()!=23)return 1;
    }
    return 0;
}
