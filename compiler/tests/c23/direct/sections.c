#define PLACE(s) __attribute__((section(s)))
struct S { int member; };
extern struct S PLACE(".c23.data") placed;
struct S placed={17};
extern int probe(void) PLACE(".c23.text") __attribute__((aligned(32)));
int probe(void){return placed.member+5;}
/* Kernel constant-offset extraction reads this literal from -S output;
   ordinary executables never invoke this marker-only function. */
PLACE(".c23.offsets") static void offsets(void){
 __asm__ volatile(".ascii \"->AIR_TEST %c0\"" : : "i"(sizeof(struct S)));
}
static int result PLACE(".bss.c23");
static const int ro PLACE(".c23.ro")=61;
static _Thread_local int tls_var PLACE(".c23.tdata")=3;
static void setup(void){result=19;}
static void (*const ctor)(void) PLACE(".init_array.00500")=setup;
extern char __test_code_start[],__test_code_end[],__test_data_start[],__test_data_end[];
int main(void){
 static int local PLACE(".c23.data")=98;
 if((char *)probe<__test_code_start || (char *)probe>=__test_code_end ||
    (char *)&placed<__test_data_start || (char *)&placed>=__test_data_end)return 1;
 return ((unsigned long)(void *)probe%32)||probe()!=22||ro!=61||result!=19||local!=98||tls_var!=3;
}
