/* EDG emits explicitly sized GNU operations on erased-storage pointers.
   Checking the old value and the surrounding bytes catches wrong-width loads,
   adjacent overwrites, incorrectly re-scaled pointer arithmetic, and renewed
   loads for the fetch-after result. */
typedef unsigned char U1;
typedef unsigned short U2;
typedef unsigned U4;
typedef unsigned long U8;
typedef unsigned __int128 U16;
#define CAT_(a,b) a##b
#define CAT(a,b) CAT_(a,b)
#define AT(op,n) CAT(__atomic_##op##_,n)
#define SY(op,n) CAT(__sync_##op##_,n)
#define CHECK(x) do { if(!(x))return __LINE__; } while(0)
static unsigned order_calls, address_calls, arg_calls, weak_calls;
static int order(void){ ++order_calls; return __ATOMIC_SEQ_CST; }
static volatile void *addr(volatile void *p){ ++address_calls; return p; }
static unsigned one(void){++arg_calls;return 1;}
static _Bool once(void){++weak_calls;return 0;}
#define AT_CASE(n,T) static int CAT(check_,n)(void){ \
    T word[3]={(T)99,0,(T)171}, ex=3, high=(T)1<<(sizeof(T)*8-1); \
    volatile void *p=&word[1]; const volatile void *cp=p; \
    _Static_assert(__builtin_types_compatible_p(__typeof__(AT(load,n)(cp,0)),T),"fixed unsigned result type"); \
    AT(store,n)(addr(p),high+3,order()); \
    CHECK(AT(load,n)(cp,__ATOMIC_ACQUIRE)==high+3); \
    CHECK(AT(exchange,n)(p,(T)3,order())==high+3); \
    CHECK(AT(compare_exchange,n)(p,(void *)&ex,high,once(),order(),0)); \
    CHECK(!AT(compare_exchange,n)(p,(void *)&ex,3,0,order(),0)&&ex==high); \
    CHECK(AT(fetch_add,n)(addr(p),one(),order())==high); \
    CHECK(AT(sub_fetch,n)(p,one(),order())==high); \
    CHECK(AT(add_fetch,n)(p,3,0)==high+3); CHECK(AT(fetch_sub,n)(p,2,0)==high+3); \
    CHECK(AT(fetch_and,n)(p,15,0)==(T)(high+1)); CHECK(AT(and_fetch,n)(p,1,0)==1); \
    CHECK(AT(fetch_or,n)(p,4,0)==1); CHECK(AT(or_fetch,n)(p,8,0)==13); \
    CHECK(AT(fetch_xor,n)(p,1,0)==13); CHECK(AT(xor_fetch,n)(p,8,0)==4); \
    CHECK(AT(fetch_nand,n)(p,4,0)==4); CHECK(AT(nand_fetch,n)(p,(T)-1,0)==4); \
    CHECK(word[0]==99&&word[1]==4&&word[2]==171);return 0; }
#define SY_CASE(n,T) static int CAT(sync_,n)(void){ \
    T word[3]={99,7,171};volatile void *p=&word[1]; \
    _Static_assert(__builtin_types_compatible_p(__typeof__(SY(val_compare_and_swap,n)(p,0,0)),T),"fixed sync result type"); \
    CHECK(SY(fetch_and_add,n)(p,1)==7); CHECK(SY(sub_and_fetch,n)(p,5)==3); \
    CHECK(SY(add_and_fetch,n)(p,3)==6); CHECK(SY(fetch_and_sub,n)(p,2)==6); \
    CHECK(SY(fetch_and_and,n)(p,6)==4); CHECK(SY(and_and_fetch,n)(p,4)==4); \
    CHECK(SY(fetch_and_or,n)(p,1)==4); CHECK(SY(or_and_fetch,n)(p,8)==13); \
    CHECK(SY(fetch_and_xor,n)(p,1)==13); CHECK(SY(xor_and_fetch,n)(p,8)==4); \
    CHECK(SY(fetch_and_nand,n)(p,4)==4); CHECK(SY(nand_and_fetch,n)(p,(T)-1)==4); \
    CHECK(SY(val_compare_and_swap,n)(p,2,1)==4); CHECK(SY(bool_compare_and_swap,n)(p,4,7)); \
    CHECK(SY(lock_test_and_set,n)(p,9)==7); SY(lock_release,n)(p); \
    CHECK(word[0]==99&&word[1]==0&&word[2]==171);return 0; }
#if !__has_builtin(__atomic_load_4) || !__has_builtin(__atomic_fetch_or_16) || !__has_builtin(__sync_val_compare_and_swap_8)
#error expected sized builtin support
#endif
#if __has_builtin(__atomic_load_3) || __has_builtin(__atomic_load_n_4) || __has_builtin(__sync_synchronize_1)
#error falsely recognized sized builtin
#endif
AT_CASE(1,U1) AT_CASE(2,U2) AT_CASE(4,U4) AT_CASE(8,U8) AT_CASE(16,U16)
SY_CASE(1,U1) SY_CASE(2,U2) SY_CASE(4,U4) SY_CASE(8,U8)
int main(void){
   int r=check_1();if(r)return r;r=check_2();if(r)return r;r=check_4();if(r)return r;
   r=check_8();if(r)return r;r=check_16();if(r)return r;
   CHECK(order_calls==30&&address_calls==10&&arg_calls==10);
#ifdef AIR_CHECK_WEAK_SIDE_EFFECT
   CHECK(weak_calls==5);
#endif
   r=sync_1();if(r)return r;r=sync_2();if(r)return r;r=sync_4();if(r)return r;return sync_8();
}
