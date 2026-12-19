/* Included as independently compiled GCC/AIR definitions. */
#include <stdarg.h>
#define L64_CAT0(a,b) a##b
#define L64_CAT(a,b) L64_CAT0(a,b)
#define F(a) L64_CAT(L64_PREFIX,a)

long double F(_direct)(float x,double y,long double z) {
    return (long double)x + (long double)y * z;
}
struct l64_pair F(_pair)(struct l64_pair pair,struct l64_mixed mixed) {
    return (struct l64_pair){pair.x + mixed.tag, pair.y + mixed.x};
}
struct l64_mixed F(_mixed)(struct l64_mixed mixed) {
    return (struct l64_mixed){mixed.tag + 2, mixed.x - 0.125L};
}
struct l64_large F(_large)(struct l64_large box) {
    box.x[2] += box.x[0] + box.x[1];
    return box;
}
l64_complex F(_complex)(l64_complex value) {
    return __builtin_complex(__builtin_creall(value)+2.0L,
                             __builtin_cimagl(value)-3.0L);
}
long double F(_var)(int count,...) {
    va_list ap, replay;
    va_start(ap,count);
    va_copy(replay,ap);
    long double total=0.0L;
    for(int i=1;i<=count;++i)total+=i*va_arg(ap,long double);
    double d=va_arg(ap,double);
    struct l64_pair pair=va_arg(ap,struct l64_pair);
    struct l64_mixed mixed=va_arg(ap,struct l64_mixed);
    total+=d+pair.x*10.0L+pair.y*100.0L+mixed.tag+mixed.x;
    total+=va_arg(replay,long double)/2.0L;
    va_end(replay);
    va_end(ap);
    return total;
}
#undef F
#undef L64_CAT
#undef L64_CAT0
