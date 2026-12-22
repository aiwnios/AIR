/* Compile with the real production Posit implementation; see README.md. */
#include <inttypes.h>
#include <stdio.h>
#include "air/posit.h"

int main(void) {
    unsigned width;
    char op;
    uint64_t a, b, expected, actual;
    unsigned long count = 0, failures = 0;
    int parsed;
    while ((parsed = scanf("%u %c %" SCNx64 " %" SCNx64 " %" SCNx64,
                           &width, &op, &a, &b, &expected)) == 5) {
        if (width != 32 && width != 64) return 2;
        if (width == 32) {
            uint32_t x = (uint32_t)a, y = (uint32_t)b;
            switch (op) {
            case '+': actual = air_posit32_add(x, y); break;
            case '-': actual = air_posit32_sub(x, y); break;
            case '*': actual = air_posit32_mul(x, y); break;
#ifndef AIR_POSIT_PROBE_NO_DIV
            case '/': actual = air_posit32_div(x, y); break;
#endif
            default: return 2;
            }
        } else {
            switch (op) {
            case '+': actual = air_posit64_add(a, b); break;
            case '-': actual = air_posit64_sub(a, b); break;
            case '*': actual = air_posit64_mul(a, b); break;
#ifndef AIR_POSIT_PROBE_NO_DIV
            case '/': actual = air_posit64_div(a, b); break;
#endif
            default: return 2;
            }
        }
        if (actual != expected) {
            if (++failures <= 24) {
                printf("FAIL p%u %016" PRIx64 " %c %016" PRIx64 ": expected %016" PRIx64
                       ", got %016" PRIx64 "\n", width, a, op, b, expected, actual);
            }
        }
        ++count;
    }
    printf("Ran %lu checks, %lu failed\n", count, failures);
    return count == 0 || parsed != EOF || !feof(stdin) || ferror(stdin) ? 2 : failures != 0;
}
