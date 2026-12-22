#include <stdint.h>
#include <stdio.h>

__attribute__((noinline)) int64_t ScalarAdd(int64_t a, int64_t b) { return a + b; }
__attribute__((noinline)) int64_t ScalarSub(int64_t a, int64_t b) { return a - b; }
__attribute__((noinline)) int64_t ScalarMul(int64_t a, int64_t b) { return a * b; }
__attribute__((noinline)) int64_t ScalarAnd(int64_t a, int64_t b) { return a & b; }
__attribute__((noinline)) int64_t ScalarOr(int64_t a, int64_t b) { return a | b; }
__attribute__((noinline)) int64_t ScalarXor(int64_t a, int64_t b) { return a ^ b; }

__attribute__((noinline)) uint64_t UnsignedFallback(uint64_t a, uint64_t b) {
    return (a + b) ^ (a & b);
}

__attribute__((noinline)) int32_t NarrowFallback(int16_t a, int16_t b) {
    return a + b;
}

int main(void) {
    printf("scalar:Add:%lld\n", (long long)ScalarAdd(19, 5));
    printf("scalar:Sub:%lld\n", (long long)ScalarSub(-12, 10));
    printf("scalar:Mul:%lld\n", (long long)ScalarMul(-13, 10));
    printf("scalar:And:%lld\n", (long long)ScalarAnd(-1, 65536));
    printf("scalar:Or:%lld\n", (long long)ScalarOr(-8, 3));
    printf("scalar:Xor:%lld\n", (long long)ScalarXor(-7, 60));
    printf("unsigned:%lld\n", (long long)UnsignedFallback(19, 5));
    printf("narrow:%d\n", NarrowFallback(-32768, 32767));
    return 0;
}
