#include <stdarg.h>

static int unnamed(...)
{
    va_list ap;
    va_start(ap);
    int value = va_arg(ap, int);
    va_end(ap);
    return value;
}

static int named(__attribute__((unused)) int head, ...)
{
    va_list ap;
    va_start(ap, head);
    int value = va_arg(ap, int);
    va_end(ap);
    return head + value;
}

static int dispatch(int callback(__attribute__((unused)) int, ...))
{
    return callback(3, 5);
}

int main(void)
{
    return unnamed(7) != 7 || dispatch(named) != 8;
}
