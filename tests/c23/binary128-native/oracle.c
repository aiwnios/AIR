#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef __float128 Q;
extern Q precise(void),plus(Q,Q),minus(Q,Q),mul(Q,Q),divi(Q,Q),negate(Q),widenlong(long double),widenf(float),widenu(unsigned long),sump(Q,Q,Q,Q,Q,Q,Q,Q,Q); extern const Q global;
extern float narrowf(Q); extern long double bar(Q); extern unsigned long narrowu(Q); extern int cmp(Q,Q),truth(Q);
struct Box{Q x;};extern struct Box bx(struct Box);
#define CHECK(X) do{ if(!(X)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#X);return 1;}}while(0)
static int same(Q a,Q b){return !memcmp(&a,&b,16);}
int main(void){
Q values[]={0.0Q,-0.0Q,1.0Q,-13.5Q,0x1.0000000000000000000000000001p0Q,0x1p-16494Q,(Q)__builtin_inf(),(Q)__builtin_nan("")};
CHECK(same(precise(),values[4]));CHECK(same(global,values[4]));
for(int i=0;i<8;i++){Q a=values[i];CHECK(truth(a)==!!a);CHECK(same(negate(a),-a));for(int j=0;j<8;j++){Q b=values[j];int mask=((a==b)<<5)|((a!=b)<<4)|((a<b)<<3)|((a<=b)<<2)|((a>b)<<1)|(a>=b);CHECK(cmp(a,b)==mask);
if(i<6&&j<6){CHECK(same(plus(a,b),a+b));CHECK(same(minus(a,b),a-b));CHECK(same(mul(a,b),a*b));if(b)CHECK(same(divi(a,b),a/b));}}}
CHECK(same(widenlong(0x1.000000000000002p0L),(Q)0x1.000000000000002p0L));CHECK(bar(values[4])==(long double)values[4]);CHECK(widenf(-1.25f)==-1.25Q);CHECK(narrowf(values[4])==(float)values[4]);CHECK(widenu(~0UL)==(Q)~0UL);CHECK(narrowu((Q)~0UL)==~0UL);CHECK(sump(1,2,3,4,5,6,7,8,9)==45);CHECK(bx((struct Box){values[4]}).x==values[4]+1);puts("quad ABI ok");}
