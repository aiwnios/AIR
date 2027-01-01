/* A strict same-width unsigned guard proves only the executed unit step
 * cannot wrap. Inclusive/mixed guards and body mutation may wrap legally. */
typedef unsigned long long U;
typedef struct { U a,b,c; } Cell;
#define UMAX (~0u)

U guarded_stride(Cell *p,unsigned n,U seed) {
    U sum=seed;
    for (unsigned i=0;i<n;++i) {
        sum+=p[i].b;
        p[i].c=sum;
    }
    return sum;
}

U strict_limit(Cell *p,unsigned n,U seed) {
    unsigned start=UMAX-n;
    U sum=seed;
    for (unsigned i=start;i<UMAX;++i) {
        sum+=p[i-start].b;
        p[i-start].c=sum;
    }
    return sum;
}

U wrapping_limit(unsigned n,U seed) {
    unsigned start=UMAX-n;
    U sum=seed;
    for (unsigned i=start;i<=UMAX;++i) {
        sum+=i;
        if (i==0) break;
    }
    return sum;
}

U mutating_step(unsigned n,U seed) {
    U sum=seed;
    unsigned k=0;
    for (unsigned i=UMAX-n;i<UMAX;++i) {
        sum+=i;
        if (k++==n) break;
        i=UMAX;
    }
    return sum;
}

int main(void) {
    Cell p[32];
    U seed=0x9e3779b97f4a7c15ull;
    for (unsigned n=0;n<32;++n) {
        U ref=seed;
        for (unsigned j=0;j<32;++j) {
            p[j].a=j;
            p[j].b=j*13+1;
            p[j].c=0;
        }
        if (guarded_stride(n?p:0,n,seed)!=
            seed+(U)n*(13u*(n?n-1:0)+2u)/2u) return 1;
        for (unsigned j=0;j<n;++j) {
            ref+=p[j].b;
            if (p[j].c!=ref) return 2;
            p[j].c=0;
        }
        ref=seed;
        if (strict_limit(n?p:0,n,seed)!=
            seed+(U)n*(13u*(n?n-1:0)+2u)/2u) return 3;
        for (unsigned j=0;j<n;++j) {
            ref+=p[j].b;
            if (p[j].c!=ref) return 4;
        }
        if(wrapping_limit(n,seed)!=seed+(U)(n+1)*UMAX-(U)n*(n+1)/2u)
            return 5;
        if(mutating_step(n,seed)!=seed+(n?UMAX-n:0)) return 6;
        seed=seed*0x100000001b3ull+17;
    }
    return 0;
}
