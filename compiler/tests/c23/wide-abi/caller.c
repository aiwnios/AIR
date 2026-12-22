#include "case.h"
#define W(hi,lo) (((u128)(hi) << 64) | (lo))

static u65 plus(u65 v, unsigned long n) { return v+n; }

int main(void){
    if(pair65((u65)W(1,0xfffffffffffffffful),2)!=1)return 1;
    if(signed97(-((i97)1<<91)-91,4)!=-((i97)1<<89)-22)return 2;
    u128 x=W(0xaabbccddeeul,0x1122334455667788ul);
    u128 y=W(0x17171717ul,0x18281828ul);
    if(just_fits(1,2,3,x,4,y)!=(x^y^W(10,0)))return 3;
    if(spills_pair(1,2,3,4,5,x,6)!=(x^W(21,0)))return 4;
    if(spills_both(1,2,3,4,5,6,7,x,8)!=(x^W(36ul<<9,0)))return 5;
    if(interleave_fp(2.5,17,x,3.5,-9,4.0f)!=(x^W(17ul<<11,0)^(u128)-9^10))return 6;
    if(callback65(plus,(u65)W(1,19),9)!=(u65)W(1,39))return 7;
    return 0;
}
