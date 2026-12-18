#include <string.h>
void clear15(_BitInt(15) *,unsigned *);
void clear42(volatile _BitInt(42) *);
void clear115(_BitInt(115) *);
void clear128(unsigned _BitInt(128) *,unsigned *);
_BitInt(115) air_wide(_BitInt(115),_BitInt(115));
_BitInt(115) bridge(_BitInt(115),_BitInt(115));
_BitInt(115) reference(_BitInt(115) a,_BitInt(115) b){return a-b;}
static int same(void *p,unsigned n,unsigned bits){
    unsigned char *b=p;
    for(unsigned j=0;j<n;j++){
        unsigned remain=bits>8*j?bits-8*j:0;
        unsigned expect=remain>=8?255:(1u<<remain)-1;
        if(b[j]!=expect)return 0;
    }
    return 1;
}
int main(void){
    struct { _BitInt(15) a; unsigned char guard; } a;
    volatile _BitInt(42) b;
    _BitInt(115) c;
    unsigned _BitInt(128) d;
    unsigned calls=0;
    memset(&a,255,sizeof a); memset((void*)&b,255,sizeof b);
    memset(&c,255,sizeof c); memset(&d,255,sizeof d);
    clear15(&a.a,&calls);clear42(&b);clear115(&c);clear128(&d,&calls);
    if(calls!=2||a.guard!=255||!same(&a.a,sizeof a.a,15)||!same((void*)&b,sizeof b,42)||
       !same(&c,sizeof c,115)||!same(&d,sizeof d,128))return 1;
    _BitInt(115) x=-((_BitInt(115))1<<103)+7,y=(_BitInt(115))1<<82;
    return air_wide(x,y)!=x-y||bridge(x,y)!=x-y;
}
