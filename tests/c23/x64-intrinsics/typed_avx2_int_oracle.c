#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define DEFINE(W,TY) extern __m256i add##W(__m256i,__m256i),sub##W(__m256i,__m256i),eq##W(__m256i,__m256i),gt##W(__m256i,__m256i),splat##W(TY);
DEFINE(8,char) DEFINE(16,short) DEFINE(32,int) DEFINE(64,long long)
extern __m256i band(__m256i,__m256i),bor(__m256i,__m256i),bxor(__m256i,__m256i),bandnot(__m256i,__m256i),pipeline(__m256i,__m256i);
extern unsigned mask(__m256i);
static unsigned count;
extern unsigned wide_mask(const char *);
static unsigned reference_mask(const char *p) {
 unsigned m=0;
 for(unsigned i=0;i<32;i++) {unsigned c=(unsigned char)p[i];if((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_')m|=1u<<i;}
 return m;
}
static void check(__m256i actual,__m256i expected,char *name){if(memcmp(&actual,&expected,32)){fprintf(stderr,"mismatch %s after %u checks\n",name,count);exit(1);}count++;}
#define C(W,SET,TY) \
check(add##W(a,b),_mm256_add_epi##W(a,b),"add" #W); \
check(sub##W(a,b),_mm256_sub_epi##W(a,b),"sub" #W); \
check(eq##W(a,b),_mm256_cmpeq_epi##W(a,b),"eq" #W); \
check(gt##W(a,b),_mm256_cmpgt_epi##W(a,b),"gt" #W); \
check(splat##W((TY)r),SET((TY)r),"splat" #W);
int main(void){uint64_t r=0x5d89a542be917ef0ULL;uint64_t x[4],y[4];for(unsigned k=0;k<20000;k++) {for(unsigned i=0;i<4;i++){r^=r<<13;r^=r>>7;r^=r<<17;x[i]=r;r^=r<<13;r^=r>>7;r^=r<<17;y[i]=r;if(k%11==0)y[i]=x[i];if(k%13==0){x[i]=0x8080808080808080ULL;y[i]=0x7f7f7f7f7f7f7f7fULL;}if(k%19==0){x[i]=0x8000000000000000ULL;y[i]=0x7fffffffffffffffULL;}}
__m256i a=_mm256_loadu_si256((const __m256i*)x),b=_mm256_loadu_si256((const __m256i*)y);
C(8,_mm256_set1_epi8,char) C(16,_mm256_set1_epi16,short) C(32,_mm256_set1_epi32,int) C(64,_mm256_set1_epi64x,long long)
check(band(a,b),_mm256_and_si256(a,b),"and");check(bor(a,b),_mm256_or_si256(a,b),"or");check(bxor(a,b),_mm256_xor_si256(a,b),"xor");check(bandnot(a,b),_mm256_andnot_si256(a,b),"andnot");
check(pipeline(a,b),_mm256_or_si256(_mm256_cmpgt_epi8(a,b),_mm256_cmpeq_epi16(_mm256_add_epi16(a,b),_mm256_set1_epi16(-1))),"pipeline");if(mask(a)!=(unsigned)_mm256_movemask_epi8(a)){fprintf(stderr,"mask failure\n");return 2;}count++;}
char s[32];
for(unsigned i=0;i<32;i++)for(unsigned c=0;c<256;c++){memset(s,'a',32);s[i]=(char)c;if(wide_mask(s)!=reference_mask(s))return 3;count++;}
for(unsigned i=0;i<65536;i++){for(unsigned j=0;j<32;j++){r^=r<<13;r^=r>>17;r^=r<<5;s[j]=(char)r;}if(wide_mask(s)!=reference_mask(s))return 4;count++;}
printf("%u exact AVX2 packed operations, ABI and classifier checks\n",count);}
