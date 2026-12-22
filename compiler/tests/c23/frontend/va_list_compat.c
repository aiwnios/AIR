#include <stdarg.h>

typedef __builtin_va_list va_list;
_Static_assert(__builtin_types_compatible_p(va_list,__builtin_va_list),
               "va_list and __builtin_va_list must have identical C type");

static int middle(__builtin_va_list src) {
    va_list dst;
    __builtin_va_copy(dst, src);
    int a = va_arg(dst,int);
    int b = __builtin_va_arg(src,int);
    int c = __builtin_va_arg(dst,int);
    __builtin_va_end(dst);
    return 100*a+10*b+c;
}

static int entry(int n, ...) {
    __builtin_va_list args;
    va_start(args,n);
    int r=middle(args);
    va_end(args);
    return r;
}

int main(void) {
    return entry(2,7,9)!=779;
}
