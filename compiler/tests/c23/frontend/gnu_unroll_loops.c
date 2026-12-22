#include <limits.h>
#include <setjmp.h>
#include <stdatomic.h>
/* Some system headers mask this extension when the driver has not been
   asked to impersonate GCC. Exercise the language feature, not that macro. */
#ifdef __attribute__
#undef __attribute__
#endif

int exact(void){
  int acc=0;
  for(int i=1;i<5;i++) acc=acc*9+i;
  return acc;
}
int descending_exact(int acc){
  for(int i=5;i>=2;--i) acc=acc*3+i;
  return acc;
}
unsigned indexed(const unsigned *p,unsigned acc){
  for(int i=0;i<4;i++) acc=acc*31u+p[i];
  return acc;
}
int near_upper(void){
  int x=0;
  for(int i=INT_MAX-4;i<INT_MAX;++i) x+=i&3;
  return x;
}
int near_lower(void){
  int x=0;
  for(int i=INT_MIN+4;i>INT_MIN;--i) x+=i&3;
  return x;
}
int escape(void){
  int value=0;
  for(int i=0;i<5;i++) {int *p=&i; *p+=1; value+=i;}
  return value;
}
int dynamic(int n){
  int x=0;for(int i=0;i<n;++i)x+=i;return x;
}
static volatile unsigned io;
unsigned volatile_loop(void){
  for(int i=0;i<4;++i) io+=i;
  return io;
}
static _Atomic unsigned atomic_value;
unsigned atomic_loop(void){
  for(int i=0;i<4;++i) atomic_value+=i;
  return atomic_value;
}
int side_exit(int n){
  int x=0;
  for(int i=0;i<4;++i) { if(i==n) break; x+=i; }
  return x;
}
static __attribute__((noinline)) void count_call(unsigned *p,int i){*p+=i;}
unsigned calls_loop(void){
  unsigned r=0;
  for(int i=0;i<4;++i) count_call(&r,i);
  return r;
}
int asm_loop(void){
  int r=0;
  for(int i=0;i<4;++i) {
    __asm__ volatile ("" : "+r"(r));
    r+=i;
  }
  return r;
}
int returns_twice(void){
  jmp_buf memory;
  if(setjmp(memory)) return -1;
  int r=0;
  for(int i=0;i<4;++i) r+=i;
  return r;
}
static void finish(int *p){io+=(unsigned)*p;}
unsigned cleanup_loop(void){
  io=0;
  {
    int last __attribute__((cleanup(finish)))=0;
    for(int i=1;i<=4;++i) last=i;
  }
  return io;
}
int overflow_shape(void){
  int x=0;
  for(int i=INT_MAX-2;i<=INT_MAX;++i) x+=i&3;
  return x;
}
int too_big(void){
  int x=0;
  /* Past the documented trip cap (8), so the loop must remain. */
  for(int i=0;i<9;++i) x+=i;
  return x;
}
#define FORCE static inline __attribute__((always_inline))
FORCE int add_four(const int *p,int x){
  for(int i=0;i<4;i++) x+=p[i];
  return x;
}
int copied(const int *p,int x){return add_four(p,x);}
FORCE int twice(const int *p,int x){
  x=add_four(p,x);
  return add_four(p,x);
}
int shared(const int *p,int x){
  x=twice(p,x);
  x=add_four(p,x);
  for(int i=0;i<4;i++) x+=p[i];
  for(int i=0;i<2;i++) x=x+i;
  return x;
}
static __attribute__((noinline)) int pinned(const int *p,int x){
  for(int i=0;i<4;i++) x+=p[i];
  return x;
}
int keep_call(const int *p,int x){return pinned(p,x);}
FORCE int until(const int *p,int stop){
  int x=0;
  for(int i=0;i<4;i++){
    if(i==stop)return x;
    x+=p[i];
  }
  return add_four(p,x);
}
int live(const int *p,int n){
  int x=0;
  for(int i=0;i<n;++i){
    if(i==1)continue;
    x+=until(p,i);
    if(i==4)break;
    x+=i;
  }
  return x;
}
/* Exercise the nonlocal-call name filter on each side of an inline site. */
static __attribute__((noinline)) int setjmp_marker(int x){return x+1;}
FORCE int guarded(const int *p,int x){
  x=setjmp_marker(x);
  return add_four(p,x);
}
int resume(const int *p,int x){
  x=guarded(p,x);
  return add_four(p,x);
}
int blocked(const int *p,int x){
  x=setjmp_marker(x);
  return add_four(p,x);
}
int main(void){
  const int p[]={1,2,3,4};
  if(copied(p,5)!=15||shared(p,5)!=46||keep_call(p,5)!=15||
     live(p,7)!=34||resume(p,5)!=26||blocked(p,5)!=16)return 1;
  const unsigned arr[]={9,4,7,3};
  int e=0;for(int k=1;k<5;k++)e=e*9+k;
  int descending=e;for(int k=5;k>=2;--k)descending=descending*3+k;
  unsigned f=17;for(int k=0;k<4;k++)f=f*31u+arr[k];
  return exact()!=e||descending_exact(e)!=descending||indexed(arr,17)!=f||near_upper()!=6||near_lower()!=6||
      escape()!=9||dynamic(8)!=28||
      volatile_loop()!=6||atomic_loop()!=6||side_exit(3)!=3||calls_loop()!=6||asm_loop()!=6||
      returns_twice()!=6||cleanup_loop()!=4||too_big()!=36;
}
