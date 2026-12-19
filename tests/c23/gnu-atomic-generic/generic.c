#include <stdint.h>

#if !__has_builtin(__atomic_load) || !__has_builtin(__atomic_store) || \
    !__has_builtin(__atomic_exchange) || !__has_builtin(__atomic_compare_exchange)
#error generic atomic interfaces must be advertised
#endif

typedef struct { uint64_t n, check, tag; } Record;
typedef struct { unsigned char bytes[3]; } Odd;
static Record payload={1,~UINT64_C(1),5};
static Record contended={0,UINT64_MAX,42};
static Odd bytes={{1,2,3}};
static unsigned calls;
static _Bool weak_once(void){++calls;return 1;}

int generic_tests(void) {
    Record out;
    __atomic_load(&payload,&out,__ATOMIC_ACQUIRE);
    if(out.n!=1||out.check!=~UINT64_C(1)||out.tag!=5)return 1;
    const Record set={2,~UINT64_C(2),6};
    __atomic_store(&payload,&set,__ATOMIC_RELEASE);
    const Record newer={3,~UINT64_C(3),7};
    __atomic_exchange(&payload,&newer,&out,__ATOMIC_ACQ_REL);
    if(out.n!=2||out.check!=~UINT64_C(2)||out.tag!=6)return 2;
    if(__atomic_compare_exchange(&payload,&out,&set,weak_once(),__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
        return 3;
    if(out.n!=3||out.check!=~UINT64_C(3)||out.tag!=7)return 4;
    if(!__atomic_compare_exchange(&payload,&out,&set,0,__ATOMIC_SEQ_CST,__ATOMIC_RELAXED))
        return 5;
    __atomic_load(&payload,&out,__ATOMIC_SEQ_CST);
    if(out.n!=2||out.check!=~UINT64_C(2)||out.tag!=6)return 6;
#ifdef AIR_CHECK_WEAK_SIDE_EFFECT
    if(calls!=1)return 7;
#endif

    Odd got,odd={{8,9,10}};
    __atomic_exchange(&bytes,&odd,&got,__ATOMIC_RELAXED);
    if(got.bytes[0]!=1||got.bytes[1]!=2||got.bytes[2]!=3)return 8;
    __atomic_load(&bytes,&got,__ATOMIC_RELAXED);
    if(got.bytes[0]!=8||got.bytes[1]!=9||got.bytes[2]!=10)return 9;
    return 0;
}

void *count_record(void *unused) {
    (void)unused;
    for(unsigned i=0;i<4000;++i){
        Record old;
        __atomic_load(&contended,&old,__ATOMIC_RELAXED);
        for(;;){
            if(old.check!=~old.n||old.tag!=42)return (void*)1;
            Record next={old.n+1,~(old.n+1),42};
            if(__atomic_compare_exchange(&contended,&old,&next,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
                break;
        }
    }
    return 0;
}
unsigned count_record_after(void) {
    Record old;
    __atomic_load(&contended,&old,__ATOMIC_RELAXED);
    if(old.check!=~old.n||old.tag!=42)return 0;
    return (unsigned)old.n;
}
