#include <stdbit.h>
int main(void) {
    volatile unsigned x = 0x80u;
    return stdc_count_ones(x | 7u) != 4 || stdc_trailing_zeros(x) != 7 ||
           stdc_bit_width(x) != 8 || stdc_bit_floor(x + 7u) != 128;
}
