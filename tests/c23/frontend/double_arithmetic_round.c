/* Binary64 exact results just to either side of a rounding midpoint.
 * Constant evaluation must agree with the corresponding runtime operation,
 * not first round in host extended precision and round a second time. */
#define A 0x1.0000000000001p-53
#define B 0x1.0000000000001p-54
#define M1 0x1.d7dfad8000e0ep+0
#define M2 0x1.422ea55216a77p+0
#define D1 0x1.36b1e1a32e386p+0
#define D2 0x1.dd5020ecf788fp+0
static const double f[]={1.0+A,1.0-B,M1*M2,D1/D2};
static volatile double one=1.0,a=A,b=B,m1=M1,m2=M2,d1=D1,d2=D2;
int main(void){
    if(f[0]!=0x1.0000000000001p+0||f[0]!=one+a)return 1;
    if(f[1]!=0x1.fffffffffffffp-1||f[1]!=one-b)return 2;
    if(f[2]!=0x1.28eea993542afp+1||f[2]!=m1*m2)return 3;
    if(f[3]!=0x1.4d46026ebf747p-1||f[3]!=d1/d2)return 4;
    return 0;
}
