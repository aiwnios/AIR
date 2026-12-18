#include <stddef.h>

static int row[3] = {7, 8, 9};

static int type_only(int n) {
    int (*nested(void))[n] { return 0; }
    typeof((n++, nested)) unused;
    return n;
}

static int invoke(int n) {
    int calls = 0;
    int (*nested(void))[++n] {
        ++calls;
        return (void *)row;
    }
    /* The type is established at the declaration, not recomputed at a call. */
    if (n != 3) return 1;
    n += 5;
    size_t size = sizeof *nested();
    if (calls != 1 || size != sizeof row) return 2;
    typeof((n++, nested)) unused;
    return n != 9;
}

int main(void) {
    return type_only(1) != 2 || invoke(2);
}
