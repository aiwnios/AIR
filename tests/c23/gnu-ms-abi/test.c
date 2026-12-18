typedef long firmware_call_t(long,long,long,long,long,long);
struct services { firmware_call_t __attribute__((__ms_abi__)) *call; };
extern __attribute__((ms_abi)) long firmware(long,long,long,long,long,long);
extern __attribute__((ms_abi)) signed char narrow(void);
extern __attribute__((ms_abi)) void void_call(long *);
long via_table(const struct services *table,long a,long b,long c,long d,long e,long f) {
    return table->call(f,e,d,c,b,a);
}
long via_name(long a,long b,long c,long d,long e,long f) {
    return firmware(f,e,d,c,b,a);
}
long narrow_result(void) { return narrow(); }
long void_result(void) { long x=4; void_call(&x); return x; }
typedef long (__attribute__((ms_abi)) *grouped_fw_t)(long,long,long,long,long,long);
typedef grouped_fw_t group_factory_t(void);
typedef long (__attribute__((ms_abi)) *group_factory2_t(void))(long,long,long,long,long,long);
_Static_assert(__builtin_types_compatible_p(group_factory_t,group_factory2_t),
               "attribute in the grouped declarator describes the returned function pointer");
long via_grouped(long (__attribute__((ms_abi)) *fn)(long,long,long,long,long,long),
                 long a,long b,long c,long d,long e,long f) {
    return fn(f,e,d,c,b,a);
}
typedef void prototype_probe_t(__attribute__((unused)) int);
_Static_assert(__builtin_types_compatible_p(prototype_probe_t,void(int)),
               "GNU attributes may still start a parameter declaration");
