unsigned _BitInt(63) tick(volatile unsigned _BitInt(63)*p){
    return __atomic_fetch_add(p,1,__ATOMIC_RELAXED);
}
_BitInt(63) set_sign(_BitInt(63) *p, unsigned *calls){
    return __atomic_fetch_or((++*calls,p),(_BitInt(63))((unsigned _BitInt(63))1<<62),__ATOMIC_RELAXED);
}
_BitInt(7) toggle(_BitInt(7) *p){
    _BitInt(7) old=__atomic_fetch_xor(p,1,__ATOMIC_ACQ_REL);
    __atomic_fetch_and(p,7,__ATOMIC_SEQ_CST);
    __atomic_fetch_sub(p,2,__ATOMIC_RELAXED);
    return old;
}
