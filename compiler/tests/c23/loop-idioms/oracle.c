/* Independent runtime oracle for idioms.c. The same source is linked with
 * host gcc, stock AIRcc and AIRcc with --air-loop-idioms; all outputs must
 * agree byte for byte. */
#include <stdio.h>
#include <string.h>

void fill8(unsigned char *d);
void fill17(unsigned char *d);
void fill128(unsigned char *d);
void fill32(unsigned char *d);
void fill64(unsigned char *d);
unsigned local_copy(void);
unsigned local_word_copy(void);
void overlap(unsigned char *d, unsigned char *s);
void fill_dynamic(unsigned char *d, unsigned n);
void fill_volatile(volatile unsigned char *d);
void fill_wide(unsigned char *d);
void fill129(unsigned char *d);
unsigned live_index(unsigned char *d);
int eq8(const unsigned char *a, const unsigned char *b);
int eq64(const unsigned char *a, const unsigned char *b);
int eqw(const unsigned *a, const unsigned *b);
int ne8(const unsigned char *a, const unsigned char *b);
int eqv(volatile const unsigned char *a, volatile const unsigned char *b);
void dw_fill(unsigned char *d);
void ptr_fill(unsigned char *d);
unsigned dw_local_copy(void);
void ptr_copy(unsigned char *d, const unsigned char *s);
void rfill(unsigned char *d);
unsigned rlocal_copy(void);
void rcopy_args(unsigned char *d, const unsigned char *s);
void ufill2(unsigned char *d);
void ufill2_odd(unsigned char *d);
unsigned ulocal_copy(void);
void ucopy2_args(unsigned char *d, const unsigned char *s);
void ufill2_gap(unsigned char *d);
unsigned char *find2(unsigned char *p, unsigned char c, unsigned n);
unsigned char *find_bad(unsigned char *p, unsigned char c, unsigned n);
unsigned slen(const unsigned char *p);
void *findb(unsigned char *p, int c, unsigned n);
int diffzero(const unsigned char *a, const unsigned char *b);
int diffnonzero(const unsigned char *a, const unsigned char *b);
unsigned diffraw(const unsigned char *a, const unsigned char *b);
unsigned slen_bad(const unsigned char *p);

enum { N = 512 };

static void dump(const char *tag, const unsigned char *p, unsigned n) {
  printf("%s:", tag);
  for (unsigned i = 0; i < n; i++) printf("%02x", p[i]);
  putchar('\n');
}

int main(void) {
  unsigned char a[N], b[N];
  memset(a, 0xee, sizeof a);
  memset(b, 0x11, sizeof b);
  fill8(a + 8);
  fill17(a + 32);
  fill128(a + 64);
  fill32(a + 230);
  fill64(a + 262);
  dump("fills", a, 256);
  printf("local:%u,%u\n", local_copy(), local_word_copy());
  overlap(a + 300, b + 300);
  dump("overlap", a + 300, 16);
  fill_dynamic(a + 400, 16);
  dump("dynamic", a + 400, 16);
  fill_volatile(a + 420);
  dump("volatile", a + 420, 16);
  fill_wide(a + 440);
  dump("wide", a + 440, 64);
  fill129(a + 200);
  dump("fill129", a + 200, 130);
  printf("live:%u\n", live_index(b));
  printf("cmp:%d,%d,%d,%d,%d\n", eq8(a + 300, b + 300), eq64(a + 300, b + 300),
         eqw((const unsigned *)(a + 320), (const unsigned *)(b + 320)),
         ne8(a + 300, b + 300), eqv(a + 300, b + 300));
  b[310] ^= 1u;
  dw_fill(b + 340);
  ptr_fill(b + 360);
  ptr_copy(b + 380, a + 380);
  printf("shapes:%u,%u,%u\n", dw_local_copy(), rlocal_copy(), ulocal_copy());
  printf("findb:%ld,%ld\n",
         findb(b + 300, b[310], 16) ? (long)((unsigned char *)findb(b + 300, b[310], 16) - (b + 300)) : -1L,
         findb(b + 300, 0xfe, 16) ? 1L : -1L);
  printf("diff:%d,%d,%u,%d,%d,%u\n", diffzero(a + 300, b + 300),
         diffnonzero(a + 300, b + 300), diffraw(a + 300, b + 300),
         diffzero(a + 320, b + 320), diffnonzero(a + 320, b + 320),
         diffraw(a + 320, b + 320));
  printf("slen:%u,%u,%u,%u\n", slen((const unsigned char *)""),
         slen((const unsigned char *)"hello"), slen_bad((const unsigned char *)"hello"),
         slen((const unsigned char *)"0123456789012345678901234567890123456789"));
  printf("find:%ld,%ld,%ld,%ld\n",
         find2(b + 300, b[310], 16) ? (long)(find2(b + 300, b[310], 16) - (b + 300)) : -1L,
         find2(b + 300, (unsigned char)0xfe, 16) ? 1L : -1L,
         find_bad(b + 300, b[310], 16) ? (long)(find_bad(b + 300, b[310], 16) - (b + 300)) : -1L,
         find_bad(b + 300, (unsigned char)0xfe, 16) ? 1L : -1L);
  ufill2(b + 460);
  ufill2_odd(b + 480);
  ucopy2_args(b + 100, a + 100);
  ufill2_gap(b + 200);
  rfill(b + 420);
  rcopy_args(b + 440, a + 440);
  dump("rev", b + 420, 36);
  dump("dwptr", b + 340, 56);
  printf("cmp2:%d,%d,%d,%d,%d\n", eq8(a + 300, b + 300), eq64(a + 300, b + 300),
         eqw((const unsigned *)(a + 320), (const unsigned *)(b + 320)),
         ne8(a + 300, b + 300), eqv(a + 300, b + 300));
  return 0;
}
