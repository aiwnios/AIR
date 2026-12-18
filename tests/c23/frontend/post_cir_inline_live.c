/* A live asm barrier makes pre-CIR discovery conservative. Its dead
   branch prunes away, so the two inline bodies must not introduce an
   ELF reference to this intentionally undefined symbol. */
extern int unused_dependency(void);
static inline int dead_leaf(void) { return unused_dependency(); }
static inline int dead_chain(void) { return dead_leaf(); }

static inline int data_leaf(void) { return 7; }
int (*volatile indirect)(void) = data_leaf;

static inline int asm_leaf(void) { return 8; }
__asm__(".globl from_asm\n.set from_asm, asm_leaf");
extern int from_asm(void);

static inline __attribute__((used)) int explicit_root(void) { return 9; }
static inline __attribute__((section(".kept.inline"))) int explicit_section(void) { return 10; }
static inline int decl_alias_leaf(void) { return 11; }
int from_decl_alias(void) __attribute__((alias("decl_alias_leaf")));

int main(void) {
    __asm__ volatile("" ::: "memory");
    if (0)
        return dead_chain() + explicit_section();
    return indirect() != 7 || from_asm() != 8 || from_decl_alias() != 11;
}
