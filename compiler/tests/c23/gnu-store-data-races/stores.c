void conditional(unsigned char *dst, int enabled) {
    if (enabled) *dst=7;
}
void strided(unsigned char *dst, const unsigned char *src, unsigned n, int enabled) {
    if (enabled)
        for(unsigned i=0;i<n;++i) dst[2*i]=src[i];
}
void bit(unsigned char *dst, int enabled) {
    struct pair { unsigned char prefix; unsigned char live:1; };
    if (enabled) ((struct pair *)dst)->live=1;
}
