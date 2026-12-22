#if !__has_builtin(__builtin_ctz) || !__has_builtin(__builtin_clzll) || \
    !__has_builtin(__builtin_popcountl) || !__has_builtin(__builtin_bswap64) || \
    !__has_builtin(__builtin_ffs) || !__has_builtin(__builtin_parityll) || !__has_builtin(__builtin_clrsb)
#error Missing implemented bit builtins
#endif
#if __has_builtin(__builtin_ctz_imaginary)
#error Unknown builtin reported as available
#endif

/* Static and dynamic paths should agree after the builtin's fixed-width
   unsigned argument conversion. Never call clz/ctz on converted zero. */
static_assert(__builtin_ctz(8) == 3);
static_assert(__builtin_clz((unsigned int)((1UL << 45) | 2)) == 30);
static_assert(__builtin_clzll(1) == 63);
static_assert(__builtin_popcount(-1) == 32);
static_assert(__builtin_popcountll(-1) == 64);
static_assert(__builtin_bswap16((unsigned short)0x10A12) == 0x120A);
static_assert(__builtin_bswap32(-65536) == 65535);
static_assert(__builtin_bswap64(0x0123456789ABCDEFUL) == 0xEFCDAB8967452301UL);
static_assert(_Generic(__builtin_bswap16(1), unsigned short: 1, default: 0));
static_assert(_Generic(__builtin_bswap32(1), unsigned int: 1, default: 0));
static_assert(_Generic(__builtin_bswap64(1), unsigned long: 1, default: 0));
static_assert(_Generic(__builtin_ctzll(1), int: 1, default: 0));
static_assert(__builtin_constant_p(__builtin_popcount(0x1234)));
static_assert(__builtin_ffs(0) == 0);
static_assert(__builtin_ffs((int)(1UL << 40)) == 0);
static_assert(__builtin_ffs((int)0x80000000U) == 32);
static_assert(__builtin_ffsll((long long)0x8000000000000000ULL) == 64);
static_assert(__builtin_parity(0) == 0 && __builtin_parity(-1) == 0);
static_assert(__builtin_parityll(0x8000000000000000ULL) == 1);
static_assert(__builtin_clrsb(-1) == 31 && __builtin_clrsbl(0L) == 63);
static_assert(__builtin_clrsb(-2) == 30 && __builtin_clrsbll((long long)0x8000000000000000ULL) == 0);

static int ctz(unsigned long x) {
  int n = 0;
  while ((x & 1) == 0) { n++; x >>= 1; }
  return n;
}
static int clz(unsigned long x, unsigned width) {
  int n = width - 1;
  while ((x >>= 1) != 0) n--;
  return n;
}
static int popcnt(unsigned long x) {
  int n = 0;
  while (x) { n += x & 1; x >>= 1; }
  return n;
}
static unsigned long swap(unsigned long x, unsigned bytes) {
  unsigned long out = 0;
  for (unsigned i = 0; i < bytes; ++i) {
    out = (out << 8) | (x & 255);
    x >>= 8;
  }
  return out;
}
static int redundant(unsigned long x, unsigned width) {
  unsigned long mask = ~0UL >> (64-width);
  if ((x >> (width-1)) & 1) x ^= mask;
  x &= mask;
  return x ? clz(x, width)-1 : width-1;
}
static int check(unsigned long x) {
  unsigned low = x;
  if (low && (__builtin_ctz(x) != ctz(low) || __builtin_clz(x) != clz(low, 32))) return 1;
  if (x && (__builtin_ctzl(x) != ctz(x) || __builtin_ctzll(x) != ctz(x))) return 2;
  if (x && (__builtin_clzl(x) != clz(x, 64) || __builtin_clzll(x) != clz(x, 64))) return 3;
  if (__builtin_popcount(x) != popcnt(low)) return 4;
  if (__builtin_popcountl(x) != popcnt(x) || __builtin_popcountll(x) != popcnt(x)) return 5;
  if (__builtin_bswap16(x) != swap(x, 2)) return 6;
  if (__builtin_bswap32(x) != swap(x, 4)) return 7;
  if (__builtin_bswap64(x) != swap(x, 8)) return 8;
  if (__builtin_ffs(low) != (low ? ctz(low)+1 : 0) ||
      __builtin_ffsl(x) != (x ? ctz(x)+1 : 0) ||
      __builtin_ffsll(x) != (x ? ctz(x)+1 : 0)) return 9;
  if (__builtin_parity(x) != (popcnt(low)&1) ||
      __builtin_parityl(x) != (popcnt(x)&1) ||
      __builtin_parityll(x) != (popcnt(x)&1)) return 10;
  if (__builtin_clrsb(x) != redundant(low,32) ||
      __builtin_clrsbl(x) != redundant(x,64) ||
      __builtin_clrsbll(x) != redundant(x,64)) return 11;
  return 0;
}
#if !__has_builtin(__builtin_stdc_first_leading_one)
#error Width-preserving leading one did not register
#endif
#define LEAD(x) __builtin_stdc_first_leading_one(x)
static_assert(_Generic(LEAD(1u), unsigned int: 1, default: 0));
static_assert(LEAD((unsigned char)1) == 8);
static_assert(LEAD(0uwb) == 0);
static_assert(LEAD((unsigned _BitInt(70))1 << 64) == 6);

volatile unsigned char small = 1;
volatile unsigned _BitInt(70) wide;
static int check_leading(void) {
  if (LEAD(small++) != 8 || small != 2 || LEAD(small++) != 7 || small != 3)
    return 40;
  if (LEAD(wide) != 0) return 41;
  wide = (unsigned _BitInt(70))1 << 69;
  if (LEAD(wide) != 1) return 42;
  wide = (unsigned _BitInt(70))1 << 64;
  if (LEAD(wide) != 6) return 43;
  wide >>= 1;
  if (LEAD(wide) != 7) return 44;
  wide = 1;
  if (LEAD(wide) != 70) return 45;
  return 0;
}
int main(void) {
  unsigned long state = 0xAF517123659ADC8EUL;
  if (check(0) || check(~0UL)) return 10;
  for (unsigned i = 0; i < 64; ++i) {
    unsigned long x = 1UL << i;
    if (check(x) || check(~x) || check(x - 1)) return 11;
  }
  for (unsigned i = 0; i < 2048; ++i) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    int bad = check(state);
    if (bad) return bad + 20;
  }
  int x = 16, hint = 9;
  if (__builtin_ctz(x++) != 4 || x != 17) return 30;
  if (__builtin_constant_p(x++) || x != 17) return 31;
  if (__builtin_expect(x++, hint++) != 17 || x != 18 || hint != 10) return 32;
  if (__builtin_expect(42, hint++) != 42 || hint != 10) return 33;
  x = 0;
  if (__builtin_ffs(x++) != 0 || x != 1) return 34;
  volatile unsigned long long ffs_arg = 1ULL << 63;
  if (__builtin_ffs(ffs_arg) != 0 || __builtin_ffsl(ffs_arg) != 64 ||
      __builtin_ffsll(ffs_arg >> 1) != 63) return 37;
  ffs_arg = 0;
  if (__builtin_ffsl(ffs_arg++) != 0 || ffs_arg != 1 ||
      __builtin_ffsll(ffs_arg++) != 1 || ffs_arg != 2) return 38;
  if (__builtin_parity(x++) != 1 || x != 2) return 35;
  if (__builtin_clrsb(x++) != 29 || x != 3) return 36;
  return check_leading();
}
