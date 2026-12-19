#include <stdint.h>
typedef struct {uint64_t value;} Word;
static volatile Word data={UINT64_C(0x7ff0000100001234)};
int native_generic_tests(void) {
    Word out, old={UINT64_C(0x7ff0000100001234)};
    Word update={UINT64_C(0x8000000000000000)};
    __atomic_load(&data,&out,__ATOMIC_ACQUIRE);
    if(out.value!=old.value)return 1;
    if(!__atomic_compare_exchange(&data,&old,&update,0,__ATOMIC_SEQ_CST,__ATOMIC_ACQUIRE))return 2;
    if(__atomic_compare_exchange(&data,&old,&out,0,__ATOMIC_SEQ_CST,__ATOMIC_RELAXED))return 3;
    if(old.value!=update.value)return 4;
    __atomic_exchange(&data,&out,&old,__ATOMIC_RELAXED);
    if(old.value!=update.value)return 5;
    __atomic_store(&data,&update,__ATOMIC_RELEASE);
    __atomic_load(&data,&out,__ATOMIC_SEQ_CST);
    if(out.value!=update.value)return 6;
    return 0;
}
