#ifndef NO_WIDE
#include <immintrin.h>
#endif
#include <stdint.h>
#include <stdio.h>
#define NI __attribute__((noinline))
NI uint64_t add(uint64_t a,uint64_t b){asm("addq %1,%0":"+r"(a):"r"(b):"cc");return a;}
NI uint64_t early(uint64_t a,uint64_t b){uint64_t t;asm("movq %1,%0; addq %2,%0":"=&r"(t):"r"(a),"r"(b):"cc");return t;}
NI uint64_t load(uint64_t *p){uint64_t t;asm("movq (%1),%0":"=r"(t):"r"(p):"memory");return t;}
NI uint64_t store(uint64_t *p,uint64_t t){asm("movq %1,(%0)"::"r"(p),"r"(t):"memory");return *p;}
NI uint64_t opaque(uint64_t a,uint64_t b){asm volatile("addq %1,%0":"+r"(a):"r"(b):"cc");return a;}
NI uint64_t carry(uint64_t a){asm("testq %0,%0; adcq $3,%0":"+r"(a)::"cc");return a;}
NI uint64_t clobber(uint64_t a){asm("movq %0,%%rax; addq $3,%%rax; movq %%rax,%0":"+r"(a)::"rax","cc");return a;}
NI uint64_t alias(uint64_t *p,uint64_t a){uint64_t old=*p;asm("addq $1,%0":"+r"(a)::"memory");return *p+old+a;}
#ifndef NO_WIDE
NI void wide_contract(float*out,const float*a,const float*b,uint64_t*z,uint64_t x,uint64_t y){
  __m256 v=_mm256_add_ps(_mm256_loadu_ps(a),_mm256_loadu_ps(b));
  asm("addq %1,%0":"+r"(x):"r"(y):"cc","memory");
  _mm256_storeu_ps(out,_mm256_mul_ps(v,_mm256_set1_ps(2.0f)));*z=x;
}
NI void wide_opaque(float*out,const float*a,const float*b,uint64_t*z,uint64_t x,uint64_t y){
  __m256 v=_mm256_add_ps(_mm256_loadu_ps(a),_mm256_loadu_ps(b));
  asm volatile("addq %1,%0":"+r"(x):"r"(y):"cc","memory");
  _mm256_storeu_ps(out,_mm256_mul_ps(v,_mm256_set1_ps(2.0f)));*z=x;
}
#endif
/* Compile-only negative controls. Hidden accesses are not executed. */
NI uint64_t hidden_memory(uint64_t *p){uint64_t t;asm("movq (%1),%0":"=r"(t):"r"(p));return t;}
NI uint64_t hidden_flags(uint64_t a){asm("adcq $1,%0":"+r"(a));return a;}
NI uint64_t hidden_reg(uint64_t a){asm("addq %%rax,%0":"+r"(a));return a;}
NI uint64_t directive(uint64_t a){asm(".byte 0x90; addq $1,%0":"+r"(a)::"cc");return a;}
NI uint64_t xfpr(uint64_t a){asm("addq $1,%0":"+r"(a)::"cc","xmm0");return a;}
NI uint64_t explicit_mem(uint64_t *p){uint64_t t;asm("movq %1,%0":"=r"(t):"m"(*p));return t;}
NI uint64_t explicit_cc(uint64_t a){uint64_t t;asm("movq %1,%0":"=r"(t):"r"(a):"cc");return t;}
NI uint64_t omitted_cc(uint64_t a){asm("addq $1,%0":"+r"(a));return a;}
NI uint64_t guard(uint64_t a){asm("":"+r"(a));return a;}
NI uint64_t guard_memory(uint64_t a){asm("":"+r"(a)::"cc","memory");return a;}
NI uint64_t empty_write_only(void){uint64_t t;asm("":"=r"(t));return t;}
int main(void){
 uint64_t h=1;
 for(unsigned i=0;i<8192;i++){
   h=h*UINT64_C(6364136223846793005)+1;uint64_t x=h,y=h^UINT64_C(0xa872af5411823241),z=5,p=x;
   if(guard(x)!=x||guard_memory(x)!=x||explicit_mem(&p)!=x||explicit_cc(x)!=x||omitted_cc(x)!=x+1||add(x,y)!=x+y||early(x,y)!=x+y||load(&p)!=x||store(&p,y)!=y||opaque(x,y)!=x+y||carry(x)!=x+3||clobber(x)!=x+3||alias(&p,x)!=y+y+x+1)return 1;
   #ifndef NO_WIDE
   float a[8],b[8],o[8],q[8];for(unsigned j=0;j<8;j++){a[j]=(float)(i+j);b[j]=(float)(j*31+1);}
   wide_contract(o,a,b,&z,x,y);if(z!=x+y)return 2;
   wide_opaque(q,a,b,&z,x,y);if(z!=x+y)return 3;
   for(unsigned j=0;j<8;j++)if(o[j]!=2*(a[j]+b[j])||q[j]!=o[j])return 4;
   #endif
 }
 puts("8192 scalar and optional mixed YMM cases PASS");
 return 0;
}
