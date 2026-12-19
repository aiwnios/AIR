#include <stdint.h>
#if !__has_builtin(__sync_fetch_and_add) || !__has_builtin(__sync_nand_and_fetch) || \
    !__has_builtin(__sync_bool_compare_and_swap) || !__has_builtin(__sync_val_compare_and_swap) || \
    !__has_builtin(__sync_lock_test_and_set) || !__has_builtin(__sync_lock_release) || \
    !__has_builtin(__sync_synchronize) || __has_builtin(__sync_fetch_and_mul)
#error incorrect legacy builtin advertisement
#endif

int fetch_cases(void) {
    volatile unsigned char value=255;
    if(__sync_fetch_and_add(&value,2)!=255||value!=1)return 1;
    if(__sync_add_and_fetch(&value,3)!=4||value!=4)return 2;
    if(__sync_fetch_and_sub(&value,2)!=4||value!=2)return 3;
    if(__sync_sub_and_fetch(&value,3)!=255||value!=255)return 4;
    if(__sync_fetch_and_and(&value,0x33)!=255||value!=0x33)return 5;
    if(__sync_and_and_fetch(&value,0x10)!=0x10||value!=0x10)return 6;
    if(__sync_fetch_and_or(&value,0x7)!=0x10||value!=0x17)return 7;
    if(__sync_or_and_fetch(&value,0x3)!=0x17||value!=0x17)return 8;
    if(__sync_fetch_and_xor(&value,0x43)!=0x17||value!=0x54)return 9;
    if(__sync_xor_and_fetch(&value,0x14)!=0x40||value!=0x40)return 10;
    if(__sync_fetch_and_nand(&value,0x40)!=0x40||value!=0xbf)return 11;
    if(__sync_nand_and_fetch(&value,0xff)!=0x40||value!=0x40)return 12;
    if(__sync_val_compare_and_swap(&value,0x40,0x80)!=0x40||value!=0x80)return 13;
    if(__sync_val_compare_and_swap(&value,0x40,0x50)!=0x80||value!=0x80)return 14;
    if(!__sync_bool_compare_and_swap(&value,0x80,0x50)||value!=0x50)return 15;
    if(__sync_bool_compare_and_swap(&value,0x20,0xff)||value!=0x50)return 16;

    volatile uint32_t lock=0xdeadff00;
    if(__sync_lock_test_and_set(&lock,0x88776655)!=0xdeadff00||lock!=0x88776655)return 17;
    __sync_lock_release(&lock);
    if(lock)return 18;
    __sync_synchronize();

    _Alignas(8) unsigned char storage[24];
    uintptr_t base=(uintptr_t)storage;
    int *p=(int *)storage;
    if((uintptr_t)__sync_fetch_and_add(&p,3)!=base||(uintptr_t)p!=base+3)return 19;
    if((uintptr_t)__sync_sub_and_fetch(&p,2)!=base+1||(uintptr_t)p!=base+1)return 20;
    if((uintptr_t)__sync_or_and_fetch(&p,2)!=base+3||(uintptr_t)p!=base+3)return 21;
    return 0;
}

static unsigned evaluations, optional, side_obj=1;
static unsigned *address(void){++evaluations;return &side_obj;}
static unsigned operand(void){++evaluations;return 3;}
static unsigned *ignored(void){++optional;return &side_obj;}
int fetch_side(void) {
    unsigned result=__sync_nand_and_fetch(address(),operand(),ignored());
    if(evaluations!=2||optional||result!=~1u||side_obj!=~1u)return 0;
    if(!__sync_bool_compare_and_swap(address(),~1u,7,ignored()))return 0;
    return evaluations==3&&!optional&&side_obj==7;
}

static unsigned counter;
unsigned take_number(void) {
    return __sync_add_and_fetch(&counter,1);
}
