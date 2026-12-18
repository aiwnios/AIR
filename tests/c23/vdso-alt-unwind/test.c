__attribute__((noinline)) unsigned vdso_example(void) {
    unsigned result;
    asm volatile(
        "771: movl $17,%%eax\n"
        "772: .skip -(((775f-774f)-(772b-771b)) > 0) * ((775f-774f)-(772b-771b)),0x90\n"
        "773: .pushsection .altinstructions,\"a\"\n"
        ".long 771b-.\n.long 774f-.\n.4byte 534\n.byte 773b-771b\n.byte 775f-774f\n"
        ".popsection\n"
        ".pushsection .altinstr_replacement,\"ax\"\n"
        "774: .byte 0xf3,0x0f,0xc7,0xf8\n"
        "775: .popsection\n"
        : "=a"(result));
    return result;
}
int main(void){return vdso_example()!=17;}
