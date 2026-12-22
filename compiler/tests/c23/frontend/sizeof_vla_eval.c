#include <stddef.h>

static int simple(int n) {
    int a[2][n];
    int (*p)[n] = a;
    size_t s = sizeof *p++;
    return s != (size_t)n * sizeof(int) || p != a + 1;
}
static int nested(int n) {
    int a[2][3][n];
    int (*p)[3][n] = a;
    size_t s = sizeof(*p++);
    return s != 3 * (size_t)n * sizeof(int) || p != a + 1;
}
static int fixed_pointer(int n) {
    int a[2][n];
    int (*p)[n] = a;
    size_t s = sizeof(p++);
    return s != sizeof(p) || p != a;
}
static void *called(int *count, void *p) {
    ++*count;
    return p;
}
static int effects_once(int n) {
    int bound = n;
    typedef int Row[bound++];
    Row rows[2];
    int i = 0, calls = 0;
    size_t s = sizeof rows[i++];
    size_t t = sizeof *(Row *)called(&calls, rows);
    size_t u = sizeof(Row);
    return bound != n + 1 || i != 1 || calls != 1
        || s != (size_t)n * sizeof(int) || s != t || s != u;
}
static int typeof_writes_live_value(void) {
    char object[5];
    int i = 0;
    size_t s = sizeof(__typeof__(*(++i, (char (*)[i])object)));
    return i != 1 || s != 1;
}
int main(void) {
    return simple(5) ? 1 : nested(4) ? 2 : fixed_pointer(9) ? 3
        : effects_once(7) ? 4 : typeof_writes_live_value() ? 5 : 0;
}
