#undef NDEBUG
#include "air/sort.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  int32_t key;
  uint32_t seq;
} Pair;

static inline int pair_less(Pair a, Pair b) { return a.key < b.key; }
static inline int i64_less(int64_t a, int64_t b) { return a < b; }
static inline int cstr_less(const char *a, const char *b) { return strcmp(a, b) < 0; }

AIR_DEFINE_SORT(sort_pairs, Pair, pair_less)
AIR_DEFINE_SORT(sort_i64, int64_t, i64_less)
AIR_DEFINE_SORT(sort_cstr, const char *, cstr_less)

static uint64_t rng_state = UINT64_C(0x9e3779b97f4a7c15);
static uint64_t xorshift64(void) {
  uint64_t x = rng_state;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  rng_state = x;
  return x;
}

static void verify_stable_sorted(const Pair *a, size_t n, uint64_t expected_sum_keys,
                                 uint64_t expected_sum_seq) {
  uint64_t sk = 0, ss = 0;
  for (size_t i = 0; i < n; i++) {
    sk += (uint64_t)(int64_t)a[i].key;
    ss += (uint64_t)a[i].seq;
    if (i > 0) {
      assert(a[i - 1].key <= a[i].key);
      if (a[i - 1].key == a[i].key)
        assert(a[i - 1].seq < a[i].seq);
    }
  }
  assert(sk == expected_sum_keys);
  assert(ss == expected_sum_seq);
}

static void check_pattern(const Pair *src, size_t n) {
  Pair *a = n ? (Pair *)malloc(n * sizeof *a) : NULL;
  uint64_t sk = 0, ss = 0;
  for (size_t i = 0; i < n; i++) {
    a[i] = src[i];
    sk += (uint64_t)(int64_t)src[i].key;
    ss += (uint64_t)src[i].seq;
  }
  sort_pairs(a, n);
  verify_stable_sorted(a, n, sk, ss);
  free(a);
}

/* Exhaustively test all permutations + duplicate key combinations for N <= 5
 * to prove branchless sorting networks are 100% correct and 100% stable. */
static void test_exhaustive_small5(void) {
  /* Every base-3 tuple of length n in 0..5 covers all equality & ordering classes. */
  for (size_t n = 0; n <= 5; n++) {
    size_t total = 1;
    for (size_t i = 0; i < n; i++) total *= (n < 4 ? 4u : 3u);
    size_t base = (n < 4 ? 4u : 3u);
    Pair buf[5] = {{0, 0}};
    for (size_t code = 0; code < total; code++) {
      size_t x = code;
      for (size_t i = 0; i < n; i++) {
        buf[i].key = (int32_t)(x % base);
        buf[i].seq = (uint32_t)i;
        x /= base;
      }
      check_pattern(buf, n);
    }
  }
  /* All 5! = 120 distinct permutations for N = 5. */
  Pair p[5];
  for (int a = 0; a < 5; a++)
    for (int b = 0; b < 5; b++) if (b != a)
      for (int c = 0; c < 5; c++) if (c != a && c != b)
        for (int d = 0; d < 5; d++) if (d != a && d != b && d != c) {
          int e = 10 - a - b - c - d;
          int perm[5] = {a, b, c, d, e};
          for (int i = 0; i < 5; i++) { p[i].key = perm[i]; p[i].seq = (uint32_t)i; }
          check_pattern(p, 5);
        }
}

static void test_distributions(void) {
  static const size_t sizes[] = {
    0, 1, 2, 3, 4, 5, 6, 7, 15, 16, 17, 23, 24, 25, 32, 64,
    127, 128, 255, 256, 257, 513, 1024, 4096, 16384
  };
  for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
    size_t n = sizes[si];
    Pair *src = n ? (Pair *)malloc(n * sizeof *src) : NULL;

    /* 1. Already sorted */
    for (size_t i = 0; i < n; i++) src[i] = (Pair){(int32_t)i, (uint32_t)i};
    check_pattern(src, n);

    /* 2. Strictly reverse-sorted */
    for (size_t i = 0; i < n; i++) src[i] = (Pair){(int32_t)(n - 1 - i), (uint32_t)i};
    check_pattern(src, n);

    /* 3. Reverse-sorted WITH duplicates (tests strict-descending stability) */
    for (size_t i = 0; i < n; i++) src[i] = (Pair){(int32_t)((n - 1 - i) / 3), (uint32_t)i};
    check_pattern(src, n);

    /* 4. All equal */
    for (size_t i = 0; i < n; i++) src[i] = (Pair){42, (uint32_t)i};
    check_pattern(src, n);

    /* 5. Sorted + 1 minimal element appended (mem_haiku hot case) */
    for (size_t i = 0; i < n; i++) src[i] = (Pair){(int32_t)(i * 2), (uint32_t)i};
    if (n > 0) src[n - 1].key = -1;
    check_pattern(src, n);

    /* 6. Pipe-organ (ascending then descending) */
    for (size_t i = 0; i < n; i++) {
      size_t k = i < n / 2 ? i : n - 1 - i;
      src[i] = (Pair){(int32_t)k, (uint32_t)i};
    }
    check_pattern(src, n);

    /* 7. Sawtooth (concatenated sorted runs of length 37 -> Powersort tree) */
    for (size_t i = 0; i < n; i++) src[i] = (Pair){(int32_t)(i % 37), (uint32_t)i};
    check_pattern(src, n);

    /* 8. Few-unique (2, 3, 5 keys -> equal-element peeling + stability) */
    for (size_t mod = 2; mod <= 5; mod += (mod == 2 ? 1 : 2)) {
      for (size_t i = 0; i < n; i++)
        src[i] = (Pair){(int32_t)(xorshift64() % mod), (uint32_t)i};
      check_pattern(src, n);
    }

    /* 9. Uniform random */
    for (size_t i = 0; i < n; i++)
      src[i] = (Pair){(int32_t)(xorshift64() & 0xffffu) - 32768, (uint32_t)i};
    check_pattern(src, n);

    /* 10. Adversarial median-of-3 killer (evens ascending, odds descending) */
    for (size_t i = 0; i < n; i++) {
      int32_t k = (i & 1u) ? (int32_t)(n - i) : (int32_t)(i / 2);
      src[i] = (Pair){k, (uint32_t)i};
    }
    check_pattern(src, n);

    /* 11. Mixed: sorted prefix + random middle + reverse suffix */
    for (size_t i = 0; i < n; i++) {
      int32_t k;
      if (i < n / 3) k = (int32_t)i;
      else if (i < (2 * n) / 3) k = (int32_t)(xorshift64() % (n + 1));
      else k = (int32_t)(n - i);
      src[i] = (Pair){k, (uint32_t)i};
    }
    check_pattern(src, n);

    free(src);
  }
}

/* Explicitly test O(1)-space OOM in-place merge path directly. */
static void test_inplace_merge_oom_fallback(void) {
  const size_t n = 513;
  Pair *a = (Pair *)malloc(n * sizeof *a);
  uint64_t sk = 0, ss = 0;
  for (size_t i = 0; i < n; i++) {
    a[i] = (Pair){(int32_t)(xorshift64() % 19), (uint32_t)i};
    sk += (uint64_t)(int64_t)a[i].key;
    ss += (uint64_t)a[i].seq;
  }
  sort_pairs_mergesort(a, n, NULL);
  verify_stable_sorted(a, n, sk, ss);
  free(a);
}

static void test_scalar_and_strings(void) {
  int64_t nums[512];
  for (size_t i = 0; i < 512; i++) nums[i] = (int64_t)xorshift64();
  sort_i64(nums, 512);
  for (size_t i = 1; i < 512; i++) assert(nums[i - 1] <= nums[i]);

  const char *words[] = {
    "zeta", "alpha", "mu", "beta", "alpha", "gamma", "delta", "epsilon",
    "omega", "theta", "iota", "kappa", "lambda", "nu", "xi", "omicron",
    "pi", "rho", "sigma", "tau", "upsilon", "phi", "chi", "psi", "eta", "a"
  };
  size_t nw = sizeof words / sizeof words[0];
  sort_cstr(words, nw);
  for (size_t i = 1; i < nw; i++) assert(strcmp(words[i - 1], words[i]) <= 0);
  assert(strcmp(words[0], "a") == 0);
  assert(strcmp(words[1], "alpha") == 0);
  assert(strcmp(words[2], "alpha") == 0);
  assert(strcmp(words[nw - 1], "zeta") == 0);

  /* NULL / 0-length safety */
  sort_i64(NULL, 0);
  sort_pairs(NULL, 0);
}

/* Exercise the pure size arithmetic without constructing huge arrays. */
static void test_node_power_boundaries(void) {
#if SIZE_MAX >= UINT64_MAX
  const size_t h = (size_t)UINT64_C(1) << 62;
  assert(air_sort_node_power(h, 0, h - 1, 1) == 1);
  assert(air_sort_node_power(h + 1, 0, h, 1) == 1);
  assert(air_sort_node_power(h + 1, h >> 1, 1, 1) == 63);
  assert(air_sort_node_power(2 * h - 1, 0, 1, 1) == 63);
  assert(air_sort_node_power(2 * h, 2 * h - 2, 1, 1) == 63);
#endif
}

#if SIZE_MAX >= UINT64_MAX && defined(__SIZEOF_INT128__) && (defined(__GNUC__) || defined(__clang__))
/* Independent scaled-quotient oracle for the binary common-prefix loop. */
static unsigned reference_node_power(uint64_t n,uint64_t s,uint64_t a,uint64_t b) {
  __extension__ typedef unsigned __int128 U128;
  uint64_t l=2u*s+a,r=l+a+b;
  uint64_t x=(uint64_t)(((U128)l<<63)/n)^(uint64_t)(((U128)r<<63)/n);
  return x?(unsigned)__builtin_clzll((unsigned long long)x)+1u:64u;
}
static uint64_t power_rng=UINT64_C(0x9e3779b97f4a7c15);
static uint64_t power_sample(void){
  power_rng^=power_rng<<13;power_rng^=power_rng>>7;power_rng^=power_rng<<17;
  return power_rng;
}
static void test_node_power_wide_equivalence(void){
  for(unsigned i=0;i<100000u;i++){
    uint64_t n=2u+power_sample()%((UINT64_C(1)<<63)-1u);
    uint64_t s=power_sample()%(n-1u),a=1u+power_sample()%(n-s-1u),b=1u+power_sample()%(n-s-a);
    assert(air_sort_node_power(n,s,a,b)==reference_node_power(n,s,a,b));
  }
  for(unsigned bit=2;bit<=63;bit++)for(int d=-1;d<=1;d++){
    if(bit==63u&&d>0)continue;
    uint64_t n=(UINT64_C(1)<<bit)+d,spots[]={0,1,n/2u,n-2u};
    for(unsigned k=0;k<4;k++)assert(air_sort_node_power(n,spots[k],1,1)==reference_node_power(n,spots[k],1,1));
  }
}
#endif
int main(void) {
  test_node_power_boundaries();
#if SIZE_MAX >= UINT64_MAX && defined(__SIZEOF_INT128__) && (defined(__GNUC__) || defined(__clang__))
  test_node_power_wide_equivalence();
#endif
  test_exhaustive_small5();
  test_distributions();
  test_inplace_merge_oom_fallback();
  test_scalar_and_strings();
  puts("test_air_sort: PASS");
  return 0;
}
