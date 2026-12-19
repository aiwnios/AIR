#include <limits.h>
#include <stdint.h>

#if !__has_builtin(__atomic_add_fetch) || !__has_builtin(__atomic_sub_fetch) || \
    !__has_builtin(__atomic_and_fetch) || !__has_builtin(__atomic_or_fetch) || \
    !__has_builtin(__atomic_xor_fetch) || !__has_builtin(__atomic_nand_fetch) || \
    !__has_builtin(__atomic_fetch_nand) || __has_builtin(__atomic_mul_fetch)
#error incorrect GNU fetch builtin capability
#endif

int fetch_cases(void) {
    volatile unsigned char ch=255;
    if(__atomic_add_fetch(&ch,2,__ATOMIC_RELAXED)!=1||ch!=1)return 1;
    if(__atomic_sub_fetch(&ch,2,__ATOMIC_RELAXED)!=255||ch!=255)return 2;
    if(__atomic_and_fetch(&ch,0x33,__ATOMIC_ACQ_REL)!=0x33||ch!=0x33)return 3;
    if(__atomic_or_fetch(&ch,0x80,__ATOMIC_ACQ_REL)!=0xb3||ch!=0xb3)return 4;
    if(__atomic_xor_fetch(&ch,0x92,__ATOMIC_SEQ_CST)!=0x21||ch!=0x21)return 5;
    if(__atomic_fetch_nand(&ch,0x20,__ATOMIC_SEQ_CST)!=0x21||ch!=0xdf)return 6;
    if(__atomic_nand_fetch(&ch,0xff,__ATOMIC_SEQ_CST)!=0x20||ch!=0x20)return 7;

    volatile signed short sh=SHRT_MIN;
    if(__atomic_sub_fetch(&sh,1,__ATOMIC_RELAXED)!=SHRT_MAX||sh!=SHRT_MAX)return 8;
    volatile int i=INT_MAX;
    if(__atomic_add_fetch(&i,1,__ATOMIC_RELAXED)!=INT_MIN||i!=INT_MIN)return 9;
    volatile uint64_t word=UINT64_MAX;
    if(__atomic_add_fetch(&word,UINT64_C(3),__ATOMIC_RELAXED)!=2||word!=2)return 10;
    if(__atomic_nand_fetch(&word,UINT64_MAX,__ATOMIC_ACQ_REL)!=(UINT64_MAX-2))return 11;

    _Alignas(8) unsigned char storage[32];
    uintptr_t base=(uintptr_t)storage;
    int *p=(int *)storage;
    if((uintptr_t)__atomic_fetch_add(&p,3,__ATOMIC_SEQ_CST)!=base||(uintptr_t)p!=base+3)return 12;
    if((uintptr_t)__atomic_sub_fetch(&p,2,__ATOMIC_SEQ_CST)!=base+1||(uintptr_t)p!=base+1)return 13;
    if((uintptr_t)__atomic_or_fetch(&p,2,__ATOMIC_SEQ_CST)!=base+3)return 14;
    if((uintptr_t)__atomic_and_fetch(&p,~(uintptr_t)7,__ATOMIC_SEQ_CST)!=base)return 15;
    return 0;
}

static unsigned evaluations, side_obj=1;
static unsigned *address(void){++evaluations;return &side_obj;}
static unsigned operand(void){++evaluations;return 3;}
static int order(void){++evaluations;return __ATOMIC_ACQ_REL;}
int fetch_side(void) {
    unsigned result=__atomic_nand_fetch(address(),operand(),order());
    return evaluations==3&&result==~1u&&side_obj==~1u;
}

static unsigned counter;
unsigned take_number(void) {
    return __atomic_add_fetch(&counter,1,__ATOMIC_RELAXED);
}
