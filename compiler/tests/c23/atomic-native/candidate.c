#include <stdatomic.h>

static _Atomic unsigned long count;
static _Atomic unsigned long a, b;
static _Atomic(const char *) current;
static const _Atomic unsigned long readonly = 0x1234567887654321ul;

unsigned long atomic_readonly(void) {
    return atomic_load_explicit(&readonly,memory_order_acquire);
}

void atomic_reset(void) {
    atomic_store(&a,0);
    atomic_store(&b,0);
}
unsigned long atomic_litmus(unsigned id) {
    if(id) {
        b=1;
        return atomic_load(&a);
    }
    atomic_store(&a,1);
    return b;
}

void atomic_count(unsigned n) {
    for(unsigned i=0;i<n;++i){
        atomic_fetch_add_explicit(&count,1,memory_order_relaxed);
        count+=2;
        ++count;
        count--;
    }
}
unsigned long atomic_total(void) { return count; }

static unsigned calls;
static memory_order order(void){++calls;return memory_order_acquire;}
static unsigned rhs(void){++calls;return 3;}
static _Atomic unsigned long *where(void){++calls;return &count;}

int atomic_behavior(void) {
    _Atomic signed short a=-17;
    signed short old=9;
    if(atomic_compare_exchange_weak_explicit(&a,&old,-19,memory_order_acq_rel,order()) || old!=-17) return 1;
    if(!atomic_compare_exchange_strong(&a,&old,-23) || old!=-17 || a!=-23) return 2;
    if((a*=rhs())!=-69 || a++!=-69 || ++a!=-67 || calls!=2) return 3;
    if(atomic_exchange(&a,11)!=-67 || atomic_fetch_or(&a,16)!=11 || a!=27) return 4;
    _Atomic(unsigned short *) p=0;
    unsigned short items[8]={0};
    atomic_store(&p,items);
    if(atomic_fetch_add_explicit(&p,4,memory_order_acq_rel)!=items) return 5;
    if(atomic_load(&p)!=items+4 || atomic_fetch_sub(&p,1)!=items+4 || p!=items+3) return 6;
    if(p++!=items+3 || ++p!=items+5) return 7;
    const char first[]="first", second[]="second";
    const char *want=first;
    current=first;
    if(!atomic_compare_exchange_strong(&current,&want,second) || want!=first || current!=second) return 8;
    if(!atomic_is_lock_free(where()) || calls!=3) return 9;
    if(atomic_is_lock_free((_Atomic(unsigned _BitInt(97)) *)0)) return 10;
    atomic_int_least8_t tiny=21;
    atomic_uint_fast64_t huge=0xfffffffffffffffful;
    if(atomic_fetch_add(&tiny,-1)!=21 || tiny!=20 || atomic_fetch_add(&huge,1)!=0xfffffffffffffffful || huge) return 11;
    atomic_thread_fence(memory_order_seq_cst);
    atomic_signal_fence(memory_order_acq_rel);
    return 0;
}
