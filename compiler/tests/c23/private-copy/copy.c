typedef unsigned char B;

#define VARIANT(N, name, COPY) \
unsigned name(unsigned seed) { \
    B src[(N)+2], dst[(N)+2]; \
    for (unsigned j=0;j<(N)+2;++j) src[j]=(B)(seed+j*17); \
    dst[(N)]=(B)(seed^0x39u); dst[(N)+1]=(B)(seed^0xc7u); \
    COPY(N); \
    unsigned out=0; \
    for(unsigned j=0;j<(N)+2;++j) out=out*33u+dst[j]+(unsigned)src[j]*3u; \
    return out; \
}
#define LOOP(N) for(unsigned i=0;i<(N);++i)dst[i]=src[i]
#define BUILTIN(N) __builtin_memcpy(dst,src,N)
VARIANT(1, loop1, LOOP)
VARIANT(17, loop17, LOOP)
VARIANT(128, loop128, LOOP)
VARIANT(129, loop129, LOOP)
VARIANT(17, builtin17, BUILTIN)

void escaped0(B *dst,const B *src) {
    for(unsigned i=0;i<0u;++i)dst[i]=src[i];
}
void escaped17(B *dst,const B *src) {
    for(unsigned i=0;i<17;++i)dst[i]=src[i];
}
unsigned overlap17(unsigned seed) {
    B a[19];
    for(unsigned j=0;j<19;++j)a[j]=(B)(seed+j*17u);
    for(unsigned i=0;i<17;++i)a[i+1]=a[i];
    unsigned out=0;
    for(unsigned j=0;j<19;++j)out=out*33u+a[j];
    return out;
}
unsigned live_index(unsigned seed) {
    B src[17],dst[17];
    for(unsigned j=0;j<17;++j)src[j]=(B)(seed+j);
    unsigned i=0;
    for(;i<17;++i)dst[i]=src[i];
    return i+(unsigned)dst[16]*3;
}
unsigned volatile17(unsigned seed) {
    volatile B src[17],dst[17];
    for(unsigned j=0;j<17;++j)src[j]=(B)(seed+j);
    for(unsigned i=0;i<17;++i)dst[i]=src[i];
    return dst[16];
}
unsigned dynamic(unsigned seed,unsigned count) {
    B src[17],dst[17];
    if(count>17)count=17;
    for(unsigned j=0;j<17;++j){src[j]=(B)(seed+j);dst[j]=77;}
    for(unsigned i=0;i<count;++i)dst[i]=src[i];
    return dst[16];
}
unsigned reversed(unsigned seed) {
    B src[17],dst[17];
    for(unsigned j=0;j<17;++j)src[j]=(B)(seed+j);
    for(unsigned i=17;i>0;--i)dst[i-1]=src[i-1];
    return dst[16];
}
unsigned early_exit(unsigned seed,unsigned stop) {
    B src[17],dst[17];
    for(unsigned j=0;j<17;++j){src[j]=(B)(seed+j);dst[j]=77;}
    for(unsigned i=0;i<17;++i) {
        if(i==stop)break;
        dst[i]=src[i];
    }
    return dst[16];
}
unsigned loop_effect(unsigned seed) {
    B src[17],dst[17]; unsigned effects=0;
    for(unsigned j=0;j<17;++j)src[j]=(B)(seed+j);
    for(unsigned i=0;i<17;++i){dst[i]=src[i];effects+=i;}
    return effects+(unsigned)dst[16];
}
