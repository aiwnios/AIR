/* ELF PC-relative metadata with two typed C references and a raw local label.
   Changing only the metadata addend must not change the function's text. */
#ifndef SIDE_OFFSET
#define SIDE_OFFSET 2
#endif

extern const int symbol_test_metadata[];
static const char alphabet[] = "abcdef";

static __attribute__((noinline)) void build_metadata(void) {
    __asm__ volatile(
        "jmp 2f\n"
        "1: .long 0x5286a139\n"
        "2:\n"
        ".pushsection .air_symbol_test,\"a\"\n"
        ".globl symbol_test_metadata\n"
        "symbol_test_metadata:\n"
        "3: .long 1b - 3b, %c0 - 3b, %c1 - 3b\n"
        ".popsection"
        : : "i"("typed string"), "i"(alphabet + SIDE_OFFSET));
}

int main(void) {
    build_metadata();
    unsigned long base = (unsigned long)symbol_test_metadata;
    const unsigned char *code = (const unsigned char *)(base + symbol_test_metadata[0]);
    const char *literal = (const char *)(base + symbol_test_metadata[1]);
    const char *member = (const char *)(base + symbol_test_metadata[2]);
    return code[0] != 0x39 || code[3] != 0x52 || literal[6] != 's' ||
           member != alphabet + 2 || *member != 'c';
}
