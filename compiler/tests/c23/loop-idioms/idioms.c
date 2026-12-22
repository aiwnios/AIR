/* Real C fixtures for the opt-in AIR counted-loop memory idioms.
 * Positives must change code; every named control must stay byte-identical. */

void fill8(unsigned char *d) { for (unsigned i = 0; i < 8; i++) d[i] = 0; }
void fill17(unsigned char *d) { for (unsigned i = 0; i < 17; i++) d[i] = 0x5a; }
void fill128(unsigned char *d) { for (unsigned i = 0; i < 128; i++) d[i] = 0xa5; }
void fill32(unsigned char *d) { for (unsigned i = 0; i < 32; i++) d[i] = 0x11; }
void fill64(unsigned char *d) { for (unsigned i = 0; i < 64; i++) d[i] = 0x77; }

/* Two distinct frame objects: -64 < -32 proves the forward copy exact. */
unsigned local_copy(void) {
  unsigned char s[32], d[32];
  for (unsigned i = 0; i < 32; i++) s[i] = (unsigned char)(i * 7 + 1);
  for (unsigned i = 0; i < 32; i++) d[i] = s[i];
  unsigned sum = 0;
  for (unsigned i = 0; i < 32; i++) sum += d[i];
  return sum;
}

/* Word elements: stride 4 with 4-byte accesses. */
unsigned local_word_copy(void) {
  unsigned s[8], d[8];
  for (unsigned i = 0; i < 8; i++) s[i] = i * 9 + 3;
  for (unsigned i = 0; i < 8; i++) d[i] = s[i];
  unsigned sum = 0;
  for (unsigned i = 0; i < 8; i++) sum += d[i];
  return sum;
}

/* Compare loops: early mismatch returns 0, full scan returns 1. */
int eq8(const unsigned char *a, const unsigned char *b) {
  for (unsigned i = 0; i < 8; i++) if (a[i] != b[i]) return 0;
  return 1;
}
int eq64(const unsigned char *a, const unsigned char *b) {
  for (unsigned i = 0; i < 64; i++) if (a[i] != b[i]) return 0;
  return 1;
}
int eqw(const unsigned *a, const unsigned *b) {
  for (unsigned i = 0; i < 4; i++) if (a[i] != b[i]) return 0;
  return 1;
}

/* Bottom-tested and pointer-increment shapes with a literal trip count. */
void dw_fill(unsigned char *d) { unsigned i = 0; do { d[i] = 9; i++; } while (i < 16); }
void ptr_fill(unsigned char *d) { unsigned n = 16; while (n--) *d++ = 3; }
unsigned dw_local_copy(void) {
  unsigned char s[16], d[16];
  for (unsigned i = 0; i < 16; i++) s[i] = (unsigned char)(i + 2);
  unsigned i = 0;
  do { d[i] = s[i]; i++; } while (i < 16);
  unsigned sum = 0;
  for (i = 0; i < 16; i++) sum += d[i];
  return sum;
}

/* Reverse traversal: the body visits [0, 16) high to low. */
void rfill(unsigned char *d) { for (unsigned i = 16; i-- > 0;) d[i] = 5; }
unsigned rlocal_copy(void) {
  unsigned char s[16], d[16];
  for (unsigned i = 0; i < 16; i++) s[i] = (unsigned char)(i * 5 + 1);
  for (unsigned i = 16; i-- > 0;) d[i] = s[i];
  unsigned sum = 0;
  for (unsigned i = 0; i < 16; i++) sum += d[i];
  return sum;
}

/* Two elements per trip: the covered range is 2 * ceil(N / 2). */
void ufill2(unsigned char *d) {
  for (unsigned i = 0; i < 16; i += 2) { d[i] = 3; d[i+1] = 3; }
}
void ufill2_odd(unsigned char *d) {
  for (unsigned i = 0; i < 15; i += 2) { d[i] = 4; d[i+1] = 4; }
}
unsigned ulocal_copy(void) {
  unsigned char s[16], d[16];
  for (unsigned i = 0; i < 16; i++) s[i] = (unsigned char)(i + 1);
  for (unsigned i = 0; i < 16; i += 2) { d[i] = s[i]; d[i+1] = s[i+1]; }
  unsigned sum = 0;
  for (unsigned i = 0; i < 16; i++) sum += d[i];
  return sum;
}

/* Search loop: first match address or zero, dynamic count. */
unsigned char *find2(unsigned char *p, unsigned char c, unsigned n) {
  for (unsigned i = 0; i < n; i++) if (p[i] == c) return p + i;
  return 0;
}

/* strlen loop: exit returns the index at the first NUL. */
unsigned slen(const unsigned char *p) { unsigned n = 0; while (p[n]) n++; return n; }

/* The frontend's cmemsearch shape (extra induction-copy slot). */
void *findb(unsigned char *p, int c, unsigned n) { return __builtin_memchr(p, c, n); }

/* Difference reduction: the accumulator is only tested for zero. */
int diffzero(const unsigned char *a, const unsigned char *b) {
  unsigned diff = 0;
  for (unsigned i = 0; i < 64; i++) diff |= (unsigned)(a[i] ^ b[i]);
  return diff == 0;
}
int diffnonzero(const unsigned char *a, const unsigned char *b) {
  unsigned diff = 0;
  for (unsigned i = 0; i < 32; i++) diff |= (unsigned)(a[i] ^ b[i]);
  return diff != 0;
}

/* Control: the raw accumulator escapes, so it cannot become a 0/1 memcmp. */
unsigned diffraw(const unsigned char *a, const unsigned char *b) {
  unsigned diff = 0;
  for (unsigned i = 0; i < 32; i++) diff |= (unsigned)(a[i] ^ b[i]);
  return diff;
}

/* Control: the exit returns one past the index, so it is not strlen. */
unsigned slen_bad(const unsigned char *p) { unsigned n = 0; while (p[n]) n++; return n + 1; }

/* Control: the found exit returns the base, not the matching address. */
unsigned char *find_bad(unsigned char *p, unsigned char c, unsigned n) {
  for (unsigned i = 0; i < n; i++) if (p[i] == c) return p;
  return 0;
}

/* Control: unrolled copy between two argument bases has unproven direction. */
void ucopy2_args(unsigned char *d, const unsigned char *s) {
  for (unsigned i = 0; i < 16; i += 2) { d[i] = s[i]; d[i+1] = s[i+1]; }
}

/* Control: the second element is not adjacent (offsets 0 and 2). */
void ufill2_gap(unsigned char *d) {
  for (unsigned i = 0; i < 16; i += 2) { d[i] = 6; d[i+2] = 6; }
}

/* Control: reverse copy between two argument bases has unproven direction. */
void rcopy_args(unsigned char *d, const unsigned char *s) {
  for (unsigned i = 16; i-- > 0;) d[i] = s[i];
}

/* Control: pointer copy between two argument bases has unproven direction. */
void ptr_copy(unsigned char *d, const unsigned char *s) {
  unsigned n = 8;
  while (n--) *d++ = *s++;
}

/* Control: inverted result convention is not memcmp equality. */
int ne8(const unsigned char *a, const unsigned char *b) {
  for (unsigned i = 0; i < 8; i++) if (a[i] != b[i]) return 1;
  return 0;
}

/* Control: volatile compare accesses cannot become one bulk read. */
int eqv(volatile const unsigned char *a, volatile const unsigned char *b) {
  for (unsigned i = 0; i < 8; i++) if (a[i] != b[i]) return 0;
  return 1;
}

/* Control: two argument bases have no proven order or disjointness. */
void overlap(unsigned char *d, unsigned char *s) {
  for (unsigned i = 0; i < 16; i++) d[i] = s[i];
}

/* Control: the trip count is not a literal. */
void fill_dynamic(unsigned char *d, unsigned n) {
  for (unsigned i = 0; i < n; i++) d[i] = 1;
}

/* Control: volatile accesses are never bulk-lowered. */
void fill_volatile(volatile unsigned char *d) {
  for (unsigned i = 0; i < 16; i++) d[i] = 1;
}

/* Control: a 4-byte store of a non-repeated byte pattern is not a memset. */
void fill_wide(unsigned char *d) {
  for (unsigned i = 0; i < 16; i++) ((unsigned *)d)[i] = 0x11223344u;
}

/* Control: 129 bytes exceed the fixed intrinsic bound. */
void fill129(unsigned char *d) {
  for (unsigned i = 0; i < 129; i++) d[i] = 2;
}

/* Control: the induction variable is live after the loop. */
unsigned live_index(unsigned char *d) {
  unsigned i;
  for (i = 0; i < 16; i++) d[i] = 0;
  return i;
}
