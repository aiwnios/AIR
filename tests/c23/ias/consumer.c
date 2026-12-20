extern long from_library(long);
long exported = -11;
long from_host(long x) { return x * 3; }
#ifdef OVERRIDE
long choice(void) { return 37; }
long optional(long x) { return x + 2; }
#endif
int main(void) {
    static const long base[4] = {35, 53, 65, 89};
    for (long i = 0; i != 257; ++i) {
        long expected = base[i & 3];
#ifdef OVERRIDE
        expected += 32 + i;
#endif
        if (from_library(i) != expected) return 1;
    }
    return 0;
}
