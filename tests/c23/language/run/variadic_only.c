#include <stdarg.h>
static int get(...) {
    va_list ap; va_start(ap);
    int x = va_arg(ap, int);
    int y = va_arg(ap, int);
    va_end(ap); return x - y;
}
int main(void) { volatile int n = 9; return get(n, 4) != 5; }
