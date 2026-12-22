#include <stdarg.h>

_Bool dirty_false(void);
_Bool dirty_true(void);
int check_gpr_bool(void);
int check_stack_bool(void);

/* Foreign callers can leave bits 8..63 undefined, but AL/DIL or
   the low argument stack byte contains a valid bool representation. */
int read_bool(_Bool b) { return b; }
int read_bool7(int a, int b, int c, int d, int e, int f, _Bool value)
{
    return a+b+c+d+e+f+value;
}

static int digits(int unused, ...)
{
    va_list ap;
    va_start(ap, unused);
    int a=va_arg(ap,int);
    int b=va_arg(ap,int);
    va_end(ap);
    return a*10+b;
}

int main(void)
{
    _Bool (*volatile f)(void)=dirty_false;
    if (dirty_false() || !dirty_true()) return 1;
    if (digits(0, f(), dirty_true())!=1) return 2;
    if (check_gpr_bool()!=0) return 3;
    if (check_stack_bool()!=0) return 4;
    if (!(_Bool)0x100) return 5; /* ordinary integer truth uses all bits */
    return 0;
}
