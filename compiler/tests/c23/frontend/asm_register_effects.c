#include "asm_registers.h"
#include <stdio.h>
#include <stdlib.h>

static void check(const char *text, bool ext, bool valid,
                  unsigned inputs,unsigned writes,bool flags){
  AsmRegisterEffects e={0};
  if(fe_asm_register_effects(text,ext,&e)!=valid ||
     (valid&&(e.inputs!=inputs||e.writes!=writes||e.writes_flags!=flags))){
    fprintf(stderr,"unexpected register effects for [%s]: in=%x writes=%x flags=%d\n",
            text,e.inputs,e.writes,e.writes_flags);
    exit(1);
  }
}
int main(void){
  check("2: lea 2b(%rip),%eax; lea 1b(%rip),%ecx; sub %ecx,%eax",
         false,true,0,3,true);
  check("lea dot_here(%rip),%eax; sub %ecx,%eax; .set dot_here, .",
         false,true,2,1,true);
  check(".set ., dot_here; mov %eax,%ecx",false,false,0,0,false);
  check(". = . + 4; mov %eax,%ecx",false,false,0,0,false);
  check("jmp .+6; .set dot_here, .; .int 123",false,false,0,0,false);
  check("mov %%eax,%0",true,true,1,0,false);
  check("movl %k[src],%%eax",true,true,0,1,false);
  check("mov %eax,(%rcx,%rdx,4)",false,true,7,0,false);
  check("lea (%rdi,%rax),%rcx",false,true,(1<<7)|1,2,false);
  check("movw $1,%ax; mov %eax,%ecx",false,true,1,3,false);
  check("movl $1,%eax; mov %rax,%rcx",false,true,0,3,false);
  check("movb $1,%ah",false,true,1,1,false);
  check("sub %eax,%ecx",false,true,3,2,true);
  check(".text; jmp .+6; .int 123; mov .-4(%rip),%eax",
         false,true,0,1,false);
  check(".pushsection \".data\"; Y=.; .int 999; X=Y; .int 456; X=.-4; .popsection",
         false,true,0,0,false);
  check("mov %%eax,%[dst]",true,true,1,0,false);
  check("mov %eax,()",false,false,0,0,false);
  check("mov %%eax,%0",false,false,0,0,false);
  check("mov %eax,%0",true,false,0,0,false);
  check("movl %eax,%ax",false,false,0,0,false);
  check("call foo",false,false,0,0,false);
  check("sub %eax,%eax; jnz 1f",false,false,0,0,false);
  check("sub %eax,%eax; adc %ecx,%eax",false,false,0,0,false);
  check("jmp .+6; .int 123,456",false,false,0,0,false);
  check("jmp .+6; .byte 1",false,false,0,0,false);
  check("jmp .+6; 1: .int 123",false,false,0,0,false);
  check(".int 123; mov (%rcx),%eax",false,false,0,0,false);
  check("mov (%rsp),%eax",false,false,0,0,false);
  check("mov %rax,%rbp",false,false,0,0,false);
  check("mov %cs,%ax",false,false,0,0,false);
}
