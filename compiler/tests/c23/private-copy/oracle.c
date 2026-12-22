#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef unsigned char B;
extern unsigned loop1(unsigned),loop17(unsigned),loop128(unsigned),loop129(unsigned);
extern unsigned builtin17(unsigned),overlap17(unsigned),live_index(unsigned);
extern unsigned volatile17(unsigned),dynamic(unsigned,unsigned),reversed(unsigned);
extern unsigned early_exit(unsigned,unsigned),loop_effect(unsigned);
extern void escaped0(B *,const B *),escaped17(B *,const B *);

static unsigned expected(unsigned seed,unsigned n) {
    unsigned out=0;
    for(unsigned j=0;j<n+2;++j) {
        B src=(B)(seed+j*17u), dst=j<n?src:(B)(seed^(j==n?0x39u:0xc7u));
        out=out*33u+dst+(unsigned)src*3u;
    }
    return out;
}

int main(void) {
    for(unsigned seed=0;seed<1024;++seed) {
        assert(loop1(seed)==expected(seed,1));
        assert(loop17(seed)==expected(seed,17));
        assert(loop128(seed)==expected(seed,128));
        assert(loop129(seed)==expected(seed,129));
        assert(builtin17(seed)==expected(seed,17));
        unsigned s=0;
        for(unsigned i=0;i<19;++i)s=s*33u+(B)(i==18?seed+18u*17u:seed);
        B tail=(B)(seed+16u);
        assert(overlap17(seed)==s);
        assert(live_index(seed)==17u+3u*tail);
        assert(volatile17(seed)==tail);
        assert(reversed(seed)==tail);
        assert(loop_effect(seed)==136u+tail);
        for(unsigned n=0;n<19;++n) {
            assert(dynamic(seed,n)==(n<17?77:tail));
            assert(early_exit(seed,n)==(n<17?77:tail));
        }
    }
    escaped0(NULL,NULL);
    B x[24], want[24];
    memset(x,0x33,sizeof x);x[1]=0x27;memcpy(want,x,sizeof x);
    for(unsigned j=0;j<17;++j)want[2+j]=want[1+j];
    escaped17(x+2,x+1);
    assert(!memcmp(x,want,sizeof x));
    puts("private byte loop copy: 1024 seeds and 19 dynamic/live-out controls");
}
