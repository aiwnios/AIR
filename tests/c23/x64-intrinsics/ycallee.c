#include <immintrin.h>
#include <stdint.h>
struct W{__m256 v;}; union U{__m256 v; float x;}; union M{__m256 v; int x;};
#define FN __attribute__((noinline))
FN __m256 ysum(__m256 a, float b, __m256 c, double d, __m256 e, int i){return _mm256_add_ps(_mm256_mul_ps(a,c),_mm256_sub_ps(e,_mm256_set1_ps(b+d+i)));}
FN struct W wrap(struct W w){return (struct W){_mm256_sub_ps(w.v,_mm256_set1_ps(3))};}
FN union U uni(union U u){return (union U){.v=_mm256_mul_ps(u.v,_mm256_set1_ps(4))};}
void consume(const void*);
FN __m256 prove(__m256 x){consume(&x);return x;}
