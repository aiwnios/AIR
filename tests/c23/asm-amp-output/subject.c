/* GCC accepts the & modifier before = or + ("&=r", "&+r", "&=&r"). */
#include <stdio.h>
int main(void){
  int x=41,o=0;
  __asm__ volatile("movl %1, %0" : "&=r"(o) : "r"(x));
  printf("amp-eq %d\n",o);
  int y=5;
  __asm__ volatile("addl $1, %0" : "&+r"(y));
  printf("amp-plus %d\n",y);
  int z=9,w=0;
  __asm__ volatile("movl %1, %0" : "&=&r"(w) : "r"(z));
  printf("amp-double %d\n",w);
  return 0;
}
