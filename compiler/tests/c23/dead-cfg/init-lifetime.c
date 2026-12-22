/* A discarded init section must never be reached via a surviving reference. */
#define INIT __attribute__((section(".init.text")))
extern int read_input(void);
static int leaf(void){return read_input();}
static int chain(void){return leaf();}
static int shared(void){return read_input();}
static int addressed(void){return read_input();}
int (*const table[])(void)={addressed};
static int __attribute__((section(".custom.text"))) placed(void){return read_input();}
static int __attribute__((used)) retained(void){return read_input();}
static int asm_named(void){return read_input();}
asm(".globl external_alias\n.set external_alias,asm_named");
static int alternate(void){asm volatile(".globl alternative_entry\nalternative_entry:");return read_input();}
int runtime(void){return shared();}
int INIT boot(void){return chain()+shared()+addressed()+placed()+retained()+asm_named()+alternate();}
