#define GNU_INLINE extern inline __attribute__((gnu_inline, always_inline))

GNU_INLINE unsigned char *inline_find(unsigned char *p, unsigned long n,
                                      unsigned char needle) {
  for (unsigned long i = 0; i < n; ++i) {
    unsigned char value = p[i];
    if (!value) continue;
    if (value == needle) return p + i;
    if (value == 254) break;
  }
  return 0;
}

GNU_INLINE void inline_add(int *p, int n) {
  while (n) {
    *p += n--;
  }
}

GNU_INLINE unsigned char inline_narrow(int n) {
  do {
    if (n > 0) return n;
  } while (++n < 0);
  return 9;
}

static volatile int calls;
static unsigned char *actual_pointer(unsigned char *p) { ++calls; return p; }
static unsigned long actual_count(unsigned long n) { ++calls; return n; }
static int actual_needle(int n) { ++calls; return n; }
static void count_cleanup(int *n) { calls += *n; }

int check_inline_cfg(void) {
  unsigned char data[] = {7, 0, 42, 254, 99};
  int result = 5;
  {
    int cleanup __attribute__((cleanup(count_cleanup))) = 16;
    unsigned char *found = inline_find(actual_pointer(data),
                                        actual_count(sizeof(data)),
                                        actual_needle(298));
    if (found != data + 2 || calls != 3) return 1;
    if (inline_find(data, sizeof(data), 99)) return 2;
    if (inline_find(data, 0, 7)) return 3;
    inline_add(&result, 3);
    if (result != 11 || calls != 3) return 4;
    if (inline_narrow(258) != 2 || inline_narrow(-2) != 9) return 5;
  }
  return calls != 19 ? 6 : 0;
}

#ifdef ADDRESS_TAKEN
typedef unsigned char *Find(unsigned char *, unsigned long, unsigned char);
Find *inline_address(void) { return inline_find; }
#endif
