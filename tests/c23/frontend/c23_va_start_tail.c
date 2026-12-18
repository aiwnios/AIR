#include <stdarg.h>

static int untouched;
static int take(int prototype_name, ...);
static int take(int last, ...) {
    va_list ap;
    va_start(ap, last);
    int first = va_arg(ap, int);
    va_end(ap);
    {
        int last = 0;
        va_start(ap, last); /* shadow, not the formal */
        va_end(ap);
    }
    va_start(ap, ++untouched, (not valid C), ]}});
    int second = va_arg(ap, int);
    va_end(ap);
    return first + second;
}

static int reg(register int last, ...) {
    va_list ap;
    va_start(ap, last);
    int value = va_arg(ap, int);
    va_end(ap);
    return value;
}

int main(void) {
    return take(0, 7) != 14 || reg(0, 3) != 3 || untouched != 0;
}
