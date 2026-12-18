/* A referenced private body whose only caller went away must not leave
   an undefined platform hook. Data, alias, asm and explicitly retained
   roots remain available even when no ordinary C call names them. */
extern int missing_platform_hook(void);
static int private_orphan(void) { return missing_platform_hook(); }
static int through_pointer(void) { return 7; }
int (*published_pointer)(void) = through_pointer;
static int private_alias_target(void) { return 8; }
int public_alias(void) __attribute__((alias("private_alias_target")));
static int external_asm_target(void) { return 9; }
__asm__(".globl external_asm_call\n.set external_asm_call,external_asm_target");
extern int external_asm_call(void);
static __attribute__((used)) int explicit_retained(void) { return 11; }
int main(void) {
    if (0) return private_orphan() + explicit_retained() + external_asm_target();
    return published_pointer()!=7 || public_alias()!=8 || external_asm_call()!=9;
}
