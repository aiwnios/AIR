#ifndef AIR_GLOBAL_REGISTER_TEST
#define AIR_GLOBAL_REGISTER_TEST
#define _ASM_SP "rsp"

/* Same declaration and read/write constraint as Linux v6.12. */
register unsigned long current_stack_pointer asm(_ASM_SP);
#define ASM_CALL_CONSTRAINT "+r" (current_stack_pointer)

int stack_samples(unsigned int);
int stack_across_asm_call(unsigned int);
int second_tu_sampler(void);
#endif
