#include "u.h"
int main(void) {
 int a=19; U u={.i=&a};
 int (*fp)(U,int)=f;
 return f(&a,2)!=21 || f((const void *)&a,3)!=22 ||
        fp((char*)&a,4)!=23 || f(u,5)!=24 || f(0,6)!=6 || g(42U)!=42;
}
