#include <immintrin.h>
#include <stdint.h>
#define FUNCTIONS(W,SET,TY) \
__m256i add##W(__m256i a,__m256i b){return _mm256_add_epi##W(a,b);} \
__m256i sub##W(__m256i a,__m256i b){return _mm256_sub_epi##W(a,b);} \
__m256i eq##W(__m256i a,__m256i b){return _mm256_cmpeq_epi##W(a,b);} \
__m256i gt##W(__m256i a,__m256i b){return _mm256_cmpgt_epi##W(a,b);} \
__m256i splat##W(TY a){return SET(a);}
FUNCTIONS(8,_mm256_set1_epi8,char)
FUNCTIONS(16,_mm256_set1_epi16,short)
FUNCTIONS(32,_mm256_set1_epi32,int)
FUNCTIONS(64,_mm256_set1_epi64x,long long)
__m256i band(__m256i a,__m256i b){return _mm256_and_si256(a,b);}
__m256i bor(__m256i a,__m256i b){return _mm256_or_si256(a,b);}
__m256i bxor(__m256i a,__m256i b){return _mm256_xor_si256(a,b);}
__m256i bandnot(__m256i a,__m256i b){return _mm256_andnot_si256(a,b);}
unsigned mask(__m256i a){return (unsigned)_mm256_movemask_epi8(a);}
__m256i pipeline(__m256i a, __m256i b){return _mm256_or_si256(_mm256_cmpgt_epi8(a,b),_mm256_cmpeq_epi16(_mm256_add_epi16(a,b),_mm256_set1_epi16(-1)));}

unsigned wide_mask(const char *p) {
 __m256i x=_mm256_loadu_si256((const __m256i_u *)p);
 __m256i folded=_mm256_or_si256(x,_mm256_set1_epi8(32));
 __m256i alpha=_mm256_cmpgt_epi8(_mm256_set1_epi8(-102),_mm256_sub_epi8(folded,_mm256_set1_epi8(-31)));
 __m256i digit=_mm256_cmpgt_epi8(_mm256_set1_epi8(-118),_mm256_sub_epi8(x,_mm256_set1_epi8(-80)));
 return (unsigned)_mm256_movemask_epi8(_mm256_or_si256(_mm256_or_si256(alpha,digit),_mm256_cmpeq_epi8(x,_mm256_set1_epi8('_'))));
}
