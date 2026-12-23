#include <stdio.h>
#include <stdint.h>
#include <string.h>
typedef __bf16 B;typedef _Float16 H;typedef __float128 Q;
extern B add_b(B,B),sub_b(B,B),mul_b(B,B),div_b(B,B),neg_b(B),f_to_b(float),q_to_b(Q),h_to_b(H);
extern int cmp_b(B,B); extern float b_to_f(B);extern H b_to_h(B);extern Q b_to_q(B);
extern const B midpoint_b,negzero,high_int;extern const H midpoint_h,subnormal;
static uint16_t bit(B b){uint16_t x;memcpy(&x,&b,2);return x;}
static uint16_t hit(H h){uint16_t x;memcpy(&x,&h,2);return x;}
static B from(uint16_t x){B a;memcpy(&a,&x,2);return a;}
#define CK(x) do{if(!(x)){printf("line %d, i=%u\n",__LINE__,i);return 1;}}while(0)
int main(void){unsigned i=0;CK(bit(midpoint_b)==0x3f81);CK(hit(midpoint_h)==0x3c00);CK(bit(negzero)==0x8000);CK(bit(high_int)==0x7e81);CK(hit(subnormal)==1);
for(i=0;i<65536;i++){B a=from(i);uint16_t j=(uint16_t)(i*15107u+451u);B b=from(j);
CK(bit(neg_b(a))==(i^0x8000));Q q=b_to_q(a);float f=b_to_f(a);if((i&0x7fff)>0x7f80){CK(q!=q&&f!=f);continue;}
CK(q==(Q)a&&f==(float)a);CK(bit(f_to_b(f))==i&&bit(q_to_b(q))==i);
CK(hit(b_to_h(a))==hit((H)a)); H h;uint16_t w=i;memcpy(&h,&w,2);if((i&0x7fff)<=0x7c00)CK(bit(h_to_b(h))==bit((B)h));
if((j&0x7fff)>=0x7f80||(i&0x7fff)>=0x7f80)continue;
CK(cmp_b(a,b)==((a<b)|((a==b)<<1)|((a>b)<<2)|((a!=b)<<3)));
CK(bit(add_b(a,b))==bit(a+b));CK(bit(sub_b(a,b))==bit(a-b));CK(bit(mul_b(a,b))==bit(a*b));if(b)CK(bit(div_b(a,b))==bit(a/b));}puts("bfloat16 oracle ok");}
