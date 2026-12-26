#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>
extern __m256 ysum(__m256,float,__m256,double,__m256,int);
struct W{__m256 v;};union U{__m256 v;float x;};extern struct W wrap(struct W);extern union U uni(union U);extern __m256 prove(__m256);static int bad;
void consume(const void*p){if((uintptr_t)p%32)bad++;}
int main(void){for(int k=0;k<200;k++){float x[8],y[8],z[8],res[8],rr[8];for(int j=0;j<8;j++){x[j]=k+j;y[j]=k-j;z[j]=k+j+2;rr[j]=(x[j]*y[j])+(z[j]-(float)(1.5+3.75+k));}__m256 X=_mm256_loadu_ps(x),Y=_mm256_loadu_ps(y),Z=_mm256_loadu_ps(z);
__m256 A=ysum(X,1.5f,Y,3.75,Z,k);_mm256_storeu_ps(res,A);for(int j=0;j<8;j++)if(res[j]!=rr[j])return 10;
struct W w=wrap((struct W){X});_mm256_storeu_ps(res,w.v);for(int j=0;j<8;j++)if(res[j]!=x[j]-3)return 11;
union U u=uni((union U){.v=X});_mm256_storeu_ps(res,u.v);for(int j=0;j<8;j++)if(res[j]!=x[j]*4)return 12;
A=prove(X);_mm256_storeu_ps(res,A);for(int j=0;j<8;j++)if(res[j]!=x[j])return 13;
}printf("alignment failures=%d\n",bad);return bad!=0;}
