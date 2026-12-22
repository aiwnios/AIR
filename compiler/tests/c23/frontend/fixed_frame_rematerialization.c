/* A fixed local has one C address, even when its address is emitted in
   multiple blocks. Pass it to a callee to prevent value promotion. */
static long *saved;
static __attribute__((noinline)) void remember(long *p) { saved=p; }
static __attribute__((noinline)) long adjust(long *p, long delta) {
    if(p!=saved) return -999;
    return *p+=delta;
}
long fixed_frame_probe(long x, int sign, long (*callback)(long *, long)) {
    long v=x;
    remember(&v);
    if(sign) {
        if(callback(&v, 19)!=x+19) return -1;
    } else {
        if(callback(&v, -5)!=x-5) return -2;
    }
    return v;
}
long aligned_control(long x, int bytes) {
    _Alignas(32) long v=x;
    volatile char dyn[bytes];
    dyn[0]=4;
    remember(&v);
    if((unsigned long)&v%32) return -3;
    return adjust(&v,dyn[0]);
}
/* Runtime results alone cannot distinguish memory from register promotion.
   The native smoke test checks the emitted memory operations too. */
long volatile_frame_direct(int change) {
    volatile long v=10;
    if(change) v=20;
    return v;
}
long volatile_frame_cast(int change) {
    long v=10;
    if(change) *(volatile long *)&v=20;
    return *(volatile long *)&v;
}
struct VolatileMember { volatile long v; };
long volatile_frame_member(int change) {
    struct VolatileMember x={10};
    if(change) x.v=20;
    return x.v;
}
struct VolatileBitfield { volatile unsigned a : 3; volatile unsigned b : 5; };
long volatile_bitfield_pair(unsigned v) {
    struct VolatileBitfield x={v, 1};
    return (long)x.a + (long)x.a;
}
long volatile_ldouble_frame(int change) {
    volatile long double ld=1.5L;
    if(change) ld=2.5L;
    return ld==2.5L;
}
int main(void) {
    if(fixed_frame_probe(7,1,adjust)!=26) return 1;
    if(fixed_frame_probe(7,0,adjust)!=2) return 2;
    if(aligned_control(7,5)!=11) return 3;
    if(volatile_frame_direct(0)!=10 || volatile_frame_direct(1)!=20) return 4;
    if(volatile_frame_cast(0)!=10 || volatile_frame_cast(1)!=20) return 5;
    if(volatile_frame_member(0)!=10 || volatile_frame_member(1)!=20) return 6;
    if(volatile_bitfield_pair(5)!=10) return 7;
    if(volatile_ldouble_frame(0)!=0 || volatile_ldouble_frame(1)!=1) return 8;
    return 0;
}
