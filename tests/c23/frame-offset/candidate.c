#include <stdint.h>
#include <stdatomic.h>
#include <stddef.h>

struct Work { uint64_t lead; uint32_t first; volatile uint16_t status; unsigned short data[5]; _Atomic unsigned seq; };
extern void mutate(unsigned short *);
uint64_t frame_probe(uint64_t x,unsigned n,unsigned escaped){
    struct Work w={x,0x78123456,0,{2,5,11,23,41},0};
    w.status=(uint16_t)x;
    unsigned short fromvolatile=w.status;
    atomic_store_explicit(&w.seq,(unsigned)x,memory_order_relaxed);
    unsigned short *ptr=&w.data[3];
    if(escaped)mutate(ptr);
    ptr[-1]+=(unsigned short)n;
    unsigned nmod=n%5;
    return w.lead+w.first+fromvolatile+atomic_load_explicit(&w.seq,memory_order_relaxed)
          +w.data[nmod]+(uint64_t)(ptr-&w.data[0])*13;
}
