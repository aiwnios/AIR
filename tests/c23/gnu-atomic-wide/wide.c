typedef unsigned __int128 U;
typedef __int128 S;
static volatile U word;
static volatile S signed_word;
static unsigned weak_calls;
static _Bool weak_once(void){++weak_calls;return 0;}

_Static_assert(!__atomic_always_lock_free(16, 0), "wide atomics need a runtime on this target");

int main(void) {
    U high=(U)1<<127;
    U x=high|15, y=((U)1<<64)|3;
    __atomic_store_n(&word,x,__ATOMIC_RELEASE);
    if(__atomic_load_n(&word,__ATOMIC_ACQUIRE)!=x)return 1;
    if(__atomic_exchange_n(&word,y,__ATOMIC_SEQ_CST)!=x)return 2;
    U expected=x;
    if(__atomic_compare_exchange_n(&word,&expected,x,weak_once(),__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
        return 3;
    if(expected!=y)return 4;
    if(!__atomic_compare_exchange_n(&word,&expected,x,0,__ATOMIC_SEQ_CST,__ATOMIC_RELAXED))
        return 5;
#ifdef AIR_CHECK_WEAK_SIDE_EFFECT
    if(weak_calls!=1)return 6;
#endif

    if(__atomic_fetch_add(&word,y,__ATOMIC_RELAXED)!=x)return 7;
    if(__atomic_sub_fetch(&word,y,__ATOMIC_RELAXED)!=x)return 8;
    if(__atomic_add_fetch(&word,y,__ATOMIC_RELAXED)!=x+y)return 9;
    if(__atomic_fetch_sub(&word,y,__ATOMIC_ACQ_REL)!=x+y)return 10;
    if(__atomic_fetch_and(&word,31,__ATOMIC_RELAXED)!=x)return 11;
    if(__atomic_and_fetch(&word,6,__ATOMIC_RELAXED)!=6)return 12;
    if(__atomic_fetch_or(&word,high,__ATOMIC_RELAXED)!=6)return 13;
    if(__atomic_or_fetch(&word,8,__ATOMIC_RELAXED)!=(high|14))return 14;
    if(__atomic_fetch_xor(&word,3,__ATOMIC_RELEASE)!=(high|14))return 15;
    if(__atomic_xor_fetch(&word,2,__ATOMIC_RELAXED)!=((high|13)^2))return 16;
    U before=(high|13)^2;
    if(__atomic_fetch_nand(&word,high,__ATOMIC_RELAXED)!=before)return 17;
    if(__atomic_nand_fetch(&word,~(U)0,__ATOMIC_RELAXED)!=high)return 18;

    __atomic_store_n(&signed_word,(S)(high-1),__ATOMIC_RELAXED);
    if((U)__atomic_add_fetch(&signed_word,1,__ATOMIC_RELAXED)!=high)return 19;
    if((U)__atomic_sub_fetch(&signed_word,1,__ATOMIC_RELAXED)!=high-1)return 20;
    return 0;
}
