/* The explicit caller section must hold the forwarding call itself. */
extern int combine(int,int,int);
static inline int duplicate(int a,int unused){return combine(a,7,a);}
static inline __attribute__((noinline)) int wrapped(int a){return combine(a,4,a);}
__attribute__((section(".ref.text"))) int resident(int *p,int *q){
  return duplicate((*p)++,(*q)++)+wrapped(3);
}
