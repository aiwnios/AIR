extern unsigned long host_probe(long,long,long,long,long,long,long,__int128,long);
unsigned long bridge(long a,long b,long c,long d,long e,long f,long seventh,long n) {
#ifdef DYNAMIC

    _Alignas(32) volatile unsigned char storage[n];
#else
    _Alignas(32) volatile unsigned char storage[9];
#endif
    storage[0]=33;
    if ((unsigned long)storage%32 || seventh!=7 || n!=9) return 199;
    return storage[0]+host_probe(a,b,c,d,e,f,seventh,((__int128)88<<64)+77,n);
}
