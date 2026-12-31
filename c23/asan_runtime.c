/* GNU libasan v8 native fixed-stack ABI. This companion is deliberately
 * uninstrumented; it initializes shadow bytes before user accesses. */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

extern int __asan_option_detect_stack_use_after_return;
extern void __asan_get_shadow_mapping(size_t *scale,size_t *offset);
#define STACK_HOOK(n) extern uintptr_t __asan_stack_malloc_##n(size_t); \
                      extern void __asan_stack_free_##n(uintptr_t,size_t)
STACK_HOOK(0); STACK_HOOK(1); STACK_HOOK(2); STACK_HOOK(3); STACK_HOOK(4);
STACK_HOOK(5); STACK_HOOK(6); STACK_HOOK(7); STACK_HOOK(8); STACK_HOOK(9); STACK_HOOK(10);
#undef STACK_HOOK
static unsigned stack_class(size_t size){unsigned k=0;size_t cap=64;while(k<11&&size>cap){++k;cap*=2;}return k;}
static uintptr_t fake_alloc(unsigned k,size_t bytes){
  switch(k){
#define CASE(n) case n:return __asan_stack_malloc_##n(bytes)
  CASE(0);CASE(1);CASE(2);CASE(3);CASE(4);CASE(5);CASE(6);CASE(7);CASE(8);CASE(9);CASE(10);
#undef CASE
  default:return 0;}
}
static void fake_free(unsigned k,uintptr_t base,size_t bytes){
  switch(k){
#define CASE(n) case n:__asan_stack_free_##n(base,bytes);return
  CASE(0);CASE(1);CASE(2);CASE(3);CASE(4);CASE(5);CASE(6);CASE(7);CASE(8);CASE(9);CASE(10);
#undef CASE
  default:abort();}
}
static volatile unsigned char *shadow(uintptr_t base){
  size_t scale,offset;__asan_get_shadow_mapping(&scale,&offset);
  /* The current x86-64 ABI is one shadow byte per eight user bytes. */
  if(scale!=3)abort();
  return (volatile unsigned char *)((base>>scale)+offset);
}
uintptr_t __air_asan_stack_acquire(uintptr_t real,size_t total,size_t left,size_t size,const char *description,uintptr_t pc){
  uintptr_t chosen=0;unsigned k=stack_class(total);
  if(__asan_option_detect_stack_use_after_return&&k<=10)chosen=fake_alloc(k,total);
  if(!chosen)chosen=real;
  uintptr_t *header=(uintptr_t *)chosen;
  header[0]=UINT64_C(0x41b58ab3);header[1]=(uintptr_t)description;header[2]=pc;
  volatile unsigned char *s=shadow(chosen);
  for(size_t n=0;n<total/8;++n){size_t off=n*8;
    if(off<left)s[n]=0xf1;
    else if(off>=left+size)s[n]=0xf3;
    else if(left+size-off<8)s[n]=(unsigned char)(left+size-off);
    else s[n]=0;
  }
  return chosen;
}
void __air_asan_stack_release(uintptr_t real,uintptr_t chosen,size_t total){
  if(chosen!=real){*(uintptr_t *)chosen=UINT64_C(0x45e0360e);fake_free(stack_class(total),chosen,total);}
  else{volatile unsigned char *s=shadow(real);for(size_t n=0;n<total/8;++n)s[n]=0;}
}

void __air_asan_scope_begin(uintptr_t object,size_t bytes){
  volatile unsigned char *s=shadow(object);
  for(size_t n=0;n<(bytes+7)/8;++n){size_t rem=bytes-n*8;s[n]=rem>=8?0:(unsigned char)rem;}
}
void __air_asan_scope_end(uintptr_t object,size_t bytes){
  volatile unsigned char *s=shadow(object);
  for(size_t n=0;n<(bytes+7)/8;++n)s[n]=0xf8;
}
