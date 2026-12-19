#include <stdint.h>
#include <stdatomic.h>

#ifdef __AIRCC__
#if !__has_builtin(__atomic_load_n) || !__has_builtin(__atomic_store_n) || \
    !__has_builtin(__atomic_exchange_n) || !__has_builtin(__atomic_compare_exchange_n)
#error missing GNU scalar atomic builtin advertisement
#endif
#endif

#define TEST_WIDTH(T, BEFORE, AFTER, ERROR) do { \
    struct { unsigned char left; T v; unsigned char right; } value = {37, 0, 93}; \
    __atomic_store_n(&value.v, (T)(BEFORE), __ATOMIC_RELEASE); \
    if (__atomic_load_n(&value.v, __ATOMIC_CONSUME) != (T)(BEFORE)) return (ERROR); \
    if (__atomic_exchange_n(&value.v, (T)(AFTER), __ATOMIC_ACQ_REL) != (T)(BEFORE)) return (ERROR)+1; \
    T expected = (T)(BEFORE); \
    if (__atomic_compare_exchange_n(&value.v,&expected,(T)(BEFORE),0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED) || \
        expected != (T)(AFTER)) return (ERROR)+2; \
    if (!__atomic_compare_exchange_n(&value.v,&expected,(T)(BEFORE),0,__ATOMIC_RELEASE,__ATOMIC_ACQUIRE) || \
        expected != (T)(AFTER) || __atomic_load_n(&value.v,__ATOMIC_SEQ_CST) != (T)(BEFORE) || \
        value.left != 37 || value.right != 93) return (ERROR)+3; \
} while (0)

#define TEST_CORRESPONDING(T, E, HIGH_T, HIGH_E, ERROR) do { \
    struct { unsigned char left; _Atomic(T) v; unsigned char right; } value={9,(T)(HIGH_T),43}; \
    struct { unsigned char left; E v; unsigned char right; } expected={27,1,71}; \
    if (__atomic_compare_exchange_n(&value.v,&expected.v,(T)7,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED) || \
        expected.v!=(E)(HIGH_E) || __atomic_load_n(&value.v,__ATOMIC_RELAXED)!=(T)(HIGH_T)) \
        return (ERROR); \
    if (!__atomic_compare_exchange_n(&value.v,&expected.v,(T)7,0,__ATOMIC_RELEASE,__ATOMIC_RELAXED) || \
        expected.v!=(E)(HIGH_E) || __atomic_load_n(&value.v,__ATOMIC_RELAXED)!=(T)7 || \
        value.left!=9 || value.right!=43 || expected.left!=27 || expected.right!=71) \
        return (ERROR)+1; \
} while (0)

static unsigned calls[6];
static int target = 41, observed = 31;
static int *target_address(void) { ++calls[0]; return &target; }
static int *expected_address(void) { ++calls[1]; return &observed; }
static int replacement(void) { ++calls[2]; return 47; }
static _Bool weak(void) { ++calls[3]; return 1; }
static int success_order(void) { ++calls[4]; return __ATOMIC_RELEASE; }
static int failure_order(void) { ++calls[5]; return __ATOMIC_ACQUIRE; }
static const unsigned long read_only = 0x1234feed98765432ul;

struct TaggedNode { unsigned long payload[2]; };
_Alignas(16) static struct TaggedNode tagged_nodes[2];
static unsigned desired_calls;
static uintptr_t tagged_desired(void){
    ++desired_calls;
    return (uintptr_t)&tagged_nodes[1] | 0xa500000000000005ul;
}

static int check_tagged_cas(void){
    struct TaggedNode *volatile slot=&tagged_nodes[0];
    struct TaggedNode *expected=&tagged_nodes[1];
    if(__atomic_compare_exchange_n(&slot,&expected,tagged_desired(),0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE) ||
       expected!=&tagged_nodes[0] || __atomic_load_n(&slot,__ATOMIC_RELAXED)!=&tagged_nodes[0] ||
       desired_calls!=1)return 90;
    if(!__atomic_compare_exchange_n(&slot,&expected,tagged_desired(),0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE) ||
       expected!=&tagged_nodes[0] || desired_calls!=2)return 91;
    uintptr_t raw=(uintptr_t)__atomic_load_n(&slot,__ATOMIC_RELAXED);
    if(raw!=((uintptr_t)&tagged_nodes[1]|0xa500000000000005ul) ||
       (raw&0x00fffffffffffff0ul)!=(uintptr_t)&tagged_nodes[1])return 92;

    /* Preserve pointee const and the full signed integer representation. */
    _Atomic(const struct TaggedNode *) qualified=&tagged_nodes[1];
    const struct TaggedNode *qexpected=&tagged_nodes[1];
    long signed_bits=(long)((uintptr_t)&tagged_nodes[0]|0x8000000000000000ul);
    if(!__atomic_compare_exchange_n(&qualified,&qexpected,signed_bits,0,__ATOMIC_RELEASE,__ATOMIC_RELAXED) ||
       qexpected!=&tagged_nodes[1] ||
       (uintptr_t)__atomic_load_n(&qualified,__ATOMIC_RELAXED)!=(uintptr_t)signed_bits)return 93;
    return 0;
}

int check_scalars(void) {
    TEST_WIDTH(signed char,-15,-19,10);
    TEST_WIDTH(unsigned short,0xa723,40000,20);
    TEST_WIDTH(unsigned int,0xf0000012u,0xa555001eu,30);
    TEST_WIDTH(long long,-0x120003ff40102ll,0x709786543210cba1ll,40);
    TEST_CORRESPONDING(unsigned char,signed char,0x81u,-127,70);
    TEST_CORRESPONDING(signed char,unsigned char,-127,0x81u,72);
    TEST_CORRESPONDING(unsigned short,short,0x8001u,-32767,74);
    TEST_CORRESPONDING(short,unsigned short,-32767,0x8001u,76);
    TEST_CORRESPONDING(unsigned,int,0x80000001u,-2147483647,78);
    TEST_CORRESPONDING(int,unsigned,-2147483647,0x80000001u,80);
    TEST_CORRESPONDING(unsigned long,long,0x8000000000000001ul,-9223372036854775807l,82);
    TEST_CORRESPONDING(long,unsigned long,-9223372036854775807l,0x8000000000000001ul,84);
    if (__atomic_load_n(&read_only,__ATOMIC_ACQUIRE) != 0x1234feed98765432ul) return 50;

    int values[3];
    int *volatile pointer_slot = 0;
    int *expected = values;
    __atomic_store_n(&pointer_slot,values,__ATOMIC_RELAXED);
    if (__atomic_exchange_n(&pointer_slot,values+1,__ATOMIC_SEQ_CST) != values) return 51;
    if (__atomic_compare_exchange_n(&pointer_slot,&expected,values+2,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE) || expected!=values+1) return 52;
    if (!__atomic_compare_exchange_n(&pointer_slot,&expected,values+2,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE) ||
        __atomic_load_n(&pointer_slot,__ATOMIC_RELAXED)!=values+2 || expected!=values+1) return 53;

    _Bool b = 0, old = 1;
    _Static_assert(_Generic(__atomic_load_n(&b,__ATOMIC_RELAXED), _Bool:1, default:0), "bool return type");
    if (__atomic_exchange_n(&b,1,__ATOMIC_ACQUIRE) || !__atomic_load_n(&b,__ATOMIC_RELAXED)) return 54;
    if (!__atomic_compare_exchange_n(&b,&old,0,0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST) || b || !old) return 55;

    if (__atomic_compare_exchange_n(target_address(),expected_address(),replacement(),weak(),success_order(),failure_order()) ||
        observed!=41 || target!=41) return 56;
    for (unsigned j=0;j<6;j++) if (calls[j]!=1) return 57;
    if (__atomic_load_n(target_address(),failure_order())!=41 || calls[0]!=2 || calls[5]!=2) return 58;
    __atomic_store_n(target_address(),replacement(),success_order());
    if (target!=47 || calls[0]!=3 || calls[2]!=2 || calls[4]!=2) return 59;
    if (__atomic_exchange_n(target_address(),42,success_order())!=47 || target!=42 ||
        calls[0]!=4 || calls[4]!=3) return 61;

    atomic_int standard = 13;
    int std_expected = 12;
    if (atomic_compare_exchange_strong(&standard,&std_expected,14) || std_expected!=13 ||
        atomic_load(&standard)!=13 || atomic_exchange(&standard,17)!=13) return 60;
    return check_tagged_cas();
}

static unsigned long counter;
void increment_many(unsigned n) {
    for (unsigned i=0;i<n;++i) {
        unsigned long old = __atomic_load_n(&counter,__ATOMIC_RELAXED);
        while (!__atomic_compare_exchange_n(&counter,&old,old+1,1,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) { }
    }
}
unsigned long read_counter(void) { return __atomic_load_n(&counter,__ATOMIC_SEQ_CST); }
