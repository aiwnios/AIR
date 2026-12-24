/* All arithmetic unsigned except explicit byte promotion and comparison. */
void map_add(unsigned *restrict out, const unsigned *restrict a, const unsigned *restrict b,
             unsigned long n) {
  unsigned long i;
  for (i = 0; i < n; ++i)
    out[i] = a[i] + b[i];
}
void map_mix(unsigned *restrict out, const unsigned *restrict a, const unsigned *restrict b,
             unsigned long n) {
  unsigned long i;
  for (i = 0; i < n; ++i) {
    unsigned x = a[i] * 1664525u + b[i];
    out[i] = (x >> 5) | (x << 27);
  }
}
unsigned reduce_sum(const unsigned *a, unsigned long n) {
  unsigned long i;
  unsigned s = 0;
  for (i = 0; i < n; ++i)
    s += a[i];
  return s;
}
unsigned reduce_dot(const unsigned *a, const unsigned *b, unsigned long n) {
  unsigned long i;
  unsigned s = 0;
  for (i = 0; i < n; ++i)
    s += a[i] * b[i];
  return s;
}
unsigned byte_count(const unsigned char *a, unsigned long n, int key) {
  unsigned long i;
  unsigned s = 0;
  for (i = 0; i < n; ++i)
    s += (a[i] == key);
  return s;
}
unsigned recur(const unsigned *a, unsigned long n) {
  unsigned long i;
  unsigned s = 0;
  for (i = 0; i < n; ++i)
    s = (s ^ a[i]) * 16777619u;
  return s;
}
unsigned branch_fold(const unsigned *a, unsigned long n) {
  unsigned long i;
  unsigned s = 0;
  for (i = 0; i < n; ++i) {
    unsigned x = a[i];
    if (x & 1u)
      s += (x >> 3);
    else
      s ^= (x >> 4);
  }
  return s;
}
