/* Source-level module assembly has no C type, but still emits valid ELF. */
__asm__(".pushsection .rodata\n"
        ".balign 8\n"
        "gnu_module_test_value:\n"
        ".quad 123\n"
        ".popsection");
extern const unsigned long gnu_module_test_value;
int main(void) { return gnu_module_test_value != 123; }
