#include <string.h>

static char path_name[] = "PATH";

static char *via_output(void) {
    char *value;
    /* GCC is free to place an unused r input in a write-only output.
       Exercise that compatible choice for an old inline asm pattern. */
    asm volatile("push %%rdi; push %%rdi; mov %0,%%rdi; call getenv@plt;"
                 "pop %%rdi; pop %%rdi"
                 : "=a"(value) : "r"(path_name));
    return value;
}

static int verify_restore(unsigned long sentinel) {
    char *value;
    unsigned long after;
    asm volatile("push %%rdi; push %%rdi; mov %2,%%rdi; call getenv@plt;"
                 "pop %%rdi; pop %%rdi; mov %%rdi,%1"
                 : "=a"(value), "=r"(after)
                 : "0"(path_name), "D"(sentinel)
                 : "cc", "memory", "rcx", "rdx");
    return !value || after != sentinel;
}
int main(void) {
    char *value = via_output();
    return !value || strcmp(value,"/usr/bin:/bin") || verify_restore(0x123456789abcul);
}
