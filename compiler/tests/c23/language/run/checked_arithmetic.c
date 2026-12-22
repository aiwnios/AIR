#include <stdckdint.h>
#include <limits.h>
int main(void) {
    volatile int n = INT_MAX;
    int out;
    if (!ckd_add(&out, n, 1)) return 1;
    if (!ckd_sub(&out, INT_MIN, 1)) return 2;
    return ckd_mul(&out, n, 0) || out != 0;
}
