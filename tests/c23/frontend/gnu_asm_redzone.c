/* Exercise actual use of all 128 red-zone bytes alongside compiler-owned
   local storage, then check the spelling retained for extended vs basic asm. */
__attribute__((noinline)) static long frame_survives(long seed) {
    volatile long homes[16];
    for (int i=0;i<16;i++) homes[i]=seed+i;
    __asm__ volatile(
        "{ leaq -128(%%rsp),%%r11; movq %%rsp,%%rax; "
        "1: movq $0,(%%r11); addq $8,%%r11; cmpq %%rax,%%r11; jne 1b"
        " | discarded %99; .pushsection .air_unused }"
        : : : "rax", "r11", "cc", "redzone");
    long total=0;
    for (int i=0;i<16;i++) total+=homes[i];
    int answer;
    __asm__ volatile("{movl $17,%0 | invalid %99}" : "=r"(answer));
    __asm__ volatile(".pushsection .air_att_escape,\"a\"\n"
                     ".ascii \"%{%|%}\"\n.popsection" : : :);
    __asm__ volatile(".pushsection .air_basic_escape,\"a\"\n"
                     ".ascii \"%{%|%}\"\n.popsection");
    return total+answer;
}
int main(void) {
    return frame_survives(3)!=185;
}
