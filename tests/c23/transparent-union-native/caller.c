#include "u.h"
static int calls;
static float once(void) { ++calls; return -0.0f; }
int main(void) {
 int a=19; U u={.i=&a};
 int (*fp)(U,int)=f;
 /* Clang's implicit float-to-transparent-union conversion chooses the
    first numeric member. As a cross-compiler caller, give Clang the union
    explicitly: this still tests which registers carry it into AIRcc. */
#if defined(__clang__)
 union F v={.f=once()}; union D w={.d=-2.5};
 unsigned fbits=fb(v); unsigned long dbits=db(w);
#else
 unsigned fbits=fb(once()); unsigned long dbits=db(-2.5);
#endif
 return f(&a,2)!=21 || f((const void *)&a,3)!=22 ||
        fbits!=0x80000000u || calls!=1 ||
        dbits!=0xc004000000000000ul || bb((_Bool)1)!=1 ||
        hi(((unsigned __int128)0xabcdu)<<92)!=0xabcd0000000ul ||
        fp((char*)&a,4)!=23 || f(u,5)!=24 || f(0,6)!=6 || g(42U)!=42;
}
