#include <stddef.h>

static int evaluated(void) {
    int i = 0;
    int row[2] = { 7, 42 };
    void *p = row;
    int (*q)[2] = (int (*)[++i + 1]){ p };
    (void)(int (*)[++i]){ p };
    return i != 2 || (*q)[1] != 42;
}
static int pointer_size(void) {
    int i = 1;
    int row[2] = { 7, 42 };
    void *p = row;
    size_t s = sizeof((int (*)[++i]){ p });
    return i != 1 || s != sizeof(p);
}
static int array_size(void) {
    int i = 1;
    int row[2] = { 7, 42 };
    void *p = row;
    size_t s = sizeof *((int (*)[++i]){ p });
    return i != 2 || s != sizeof row;
}
static int from_typeof(void) {
    int i = 0;
    int row[1] = { 42 };
    int (**p)[1] = &(__typeof__(++i, (int (*)[i])row)){ &row };
    return i != 1 || (**p)[0] != 42;
}
int main(void) {
    return evaluated() ? 1 : pointer_size() ? 2 : array_size() ? 3 : from_typeof() ? 4 : 0;
}
