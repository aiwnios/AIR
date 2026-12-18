enum A { ABIAS=(-1U<<31), ANEXT, A_SMALL=3 };
enum B { B_NEG=-1, B_BIG=0x80000000U };
enum C { C_FIRST=1, C_BIG=1UL<<32 };
enum __attribute__((packed)) P { P_SMALL=1, P_BIG=255 };
#define IS(x,t) __builtin_types_compatible_p(__typeof__(x),t)
_Static_assert(IS(ABIAS,unsigned int)&&IS(ANEXT,unsigned int)&&IS(A_SMALL,unsigned int),"unsigned int enum constants");
_Static_assert(IS(B_NEG,long)&&IS(B_BIG,long),"mixed signed range");
_Static_assert(IS(C_FIRST,unsigned long)&&IS(C_BIG,unsigned long),"nonnegative wide enum");
_Static_assert(IS(P_SMALL,int)&&IS(P_BIG,int)&&sizeof(enum P)==1,"packed storage, int constants");
static int signed_bias(void){return (int)(-1U<<31);}
int main(void){return signed_bias()!=ABIAS;}
