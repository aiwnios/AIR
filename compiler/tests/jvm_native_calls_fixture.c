#include <stdint.h>

double air_test_mix(int64_t a, float b, int64_t c) {
    return (double)(a % 1024) + (double)b * 2.0 - (double)(c % 256);
}

int64_t air_test_integer(int64_t a, float b, double c) {
    return (a ^ (int64_t)(b * 16)) + (int64_t)(c * 32);
}

float air_test_float(float a, double b) {
    return a + (float)b;
}

double air_test_noargs(void) {
    return -0.0;
}
