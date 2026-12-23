/* %z prints only the opcode suffix for the operand mode. */
#include <stdio.h>
int main(void){
  int xi=0x12345678; int oi=0;
  __asm__ volatile("mov%z1 %1, %0" : "=r"(oi) : "r"(xi));
  printf("int %x\n",oi);
  short xs=-2; short os=0;
  __asm__ volatile("mov%z1 %1, %0" : "=r"(os) : "r"(xs));
  printf("short %x\n",os);
  char xc=0x7f; char oc=0;
  __asm__ volatile("mov%z1 %1, %0" : "=r"(oc) : "r"(xc));
  printf("char %x\n",oc);
  long xl=0x1122334455667788L; long ol=0;
  __asm__ volatile("mov%z1 %1, %0" : "=r"(ol) : "r"(xl));
  printf("long %lx\n",ol);
  int xm=0x55aa55aa; int om=0;
  __asm__ volatile("mov%z1 %1, %0" : "=r"(om) : "m"(xm));
  printf("mem %x\n",om);
  return 0;
}
