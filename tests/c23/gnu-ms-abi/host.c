typedef long __attribute__((ms_abi)) (*firmware_t)(long,long,long,long,long,long);
struct services { firmware_t call; };
__attribute__((ms_abi,noinline)) long firmware(long a,long b,long c,long d,long e,long f) {
    return a+2*b+4*c+8*d+16*e+32*f;
}
__attribute__((ms_abi,noinline)) signed char narrow(void){return -17;}
__attribute__((ms_abi,noinline)) void void_call(long *x){*x+=5;}
long via_table(const struct services *,long,long,long,long,long,long);
long via_name(long,long,long,long,long,long);
long via_grouped(firmware_t,long,long,long,long,long,long);
long narrow_result(void);
long void_result(void);
int main(void) {
    struct services table={firmware};
    return via_table(&table,1,2,3,4,5,6)!=120 || via_name(1,2,3,4,5,6)!=120 ||
           via_grouped(firmware,1,2,3,4,5,6)!=120 || narrow_result()!=-17 || void_result()!=9;
}
