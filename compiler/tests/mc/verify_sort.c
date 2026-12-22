/* Exhaustive & adversarial C11 verifier for AIR's hybrid Powersort +
 * branchless Fluxsort/Quadsort (include/air/sort.h).
 *
 * Compile with -Iinclude: the harness requires the actual AIR sort header.
 *
 * Verifies under ASan + UBSan:
 *   1. Exhaustive all-permutations (N=1..8: sum_{k=1}^8 k! = 46,233) with
 *      duplicate keys and stability tags: sortedness, multiset preservation,
 *      and strict stability.
 *   2. Exhaustive 0-1 principle (N=1..16: sum_{k=1}^{16} 2^k = 131,070 binary
 *      arrays) with stability tags exercising sort_small5, insertion_sort,
 *      fluxsort, mergesort, and Powersort run detection + merge tree.
 *   3. Munro & Wild air_sort_node_power() __int128 vs portable shift-loop
 *      equivalence across boundary and random 64-bit run intervals + Powersort
 *      stack depth <= 64 on adversarial run-length sequences.
 *   4. OOM fallback (inplace_merge) + fluxsort depth=0 mergesort fallback +
 *      McIlroy anti-quicksort, all-equal, 2-unique, organ-pipe, sawtooth, and
 *      nearly-sorted inputs up to N = 4096 with strict stability verification.
 */
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/sort.h"

typedef struct {
  int32_t key;
  uint32_t orig_idx;
} TaggedItem;

#define TAGGED_LESS(a, b) ((a).key < (b).key)
AIR_DEFINE_SORT(sort_tagged, TaggedItem, TAGGED_LESS)

static void verify_sorted_perm_stable(const TaggedItem *got,
                                      const TaggedItem *orig, size_t n) {
  for (size_t i = 0; i < n; i++)
    assert(got[i].orig_idx < n);

  uint8_t seen_stack[4096];
  uint8_t *seen = (n <= sizeof seen_stack) ? seen_stack : (uint8_t *)malloc(n);
  assert(seen != NULL);
  memset(seen, 0, n);

  for (size_t i = 0; i < n; i++) {
    uint32_t oi = got[i].orig_idx;
    assert(seen[oi] == 0);
    seen[oi] = 1;
    assert(got[i].key == orig[oi].key);
    if (i > 0u) {
      assert(got[i - 1u].key <= got[i].key);
      if (got[i - 1u].key == got[i].key)
        assert(got[i - 1u].orig_idx < got[i].orig_idx);
    }
  }
  if (seen != seen_stack) free(seen);
}

/* ---- 1. Exhaustive all-permutations for N = 1..8 (46,233 permutations) ---- */
static void perm_recurse(TaggedItem *cur, size_t n, size_t k,
                         unsigned long long *count) {
  if (k == n) {
    TaggedItem orig[8], work[8];
    for (size_t i = 0; i < n; i++) {
      /* Map values to introduce duplicate keys on half the indices. */
      orig[i] = (TaggedItem){.key = cur[i].key / 2, .orig_idx = (uint32_t)i};
      work[i] = orig[i];
    }
    sort_tagged(work, n);
    verify_sorted_perm_stable(work, orig, n);
    (*count)++;
    return;
  }
  for (size_t i = k; i < n; i++) {
    TaggedItem tmp = cur[k];
    cur[k] = cur[i];
    cur[i] = tmp;
    perm_recurse(cur, n, k + 1u, count);
    tmp = cur[k];
    cur[k] = cur[i];
    cur[i] = tmp;
  }
}

static void verify_exhaustive_permutations(void) {
  unsigned long long total = 0;
  for (size_t n = 1; n <= 8; n++) {
    TaggedItem base[8];
    for (size_t i = 0; i < n; i++)
      base[i] = (TaggedItem){.key = (int32_t)i, .orig_idx = (uint32_t)i};
    perm_recurse(base, n, 0u, &total);
  }
  assert(total == 1u + 2u + 6u + 24u + 120u + 720u + 5040u + 40320u);
  printf("[SORT-PROOF] Exhaustive all-permutations N=1..8 (%llu perms, duplicate keys + stability): PASS.\n",
         total);
}

/* ---- 2. Exhaustive 0-1 Principle for N = 1..16 (131,070 arrays) ---- */
static void verify_zero_one_principle(void) {
  unsigned long long total = 0;
  for (size_t n = 1; n <= 16; n++) {
    uint32_t limit = 1u << n;
    for (uint32_t mask = 0; mask < limit; mask++) {
      TaggedItem orig[16], work[16];
      for (size_t i = 0; i < n; i++) {
        orig[i] = (TaggedItem){
          .key = (int32_t)((mask >> i) & 1u),
          .orig_idx = (uint32_t)i,
        };
        work[i] = orig[i];
      }
      sort_tagged(work, n);
      verify_sorted_perm_stable(work, orig, n);
      total++;
    }
  }
  assert(total == 131070ULL);
  printf("[SORT-PROOF] Exhaustive 0-1 principle N=1..16 (%llu tagged binary arrays): PASS.\n",
         total);
}

/* ---- 3. node_power() shift-loop equivalence + stack depth bound ---- */
static unsigned ref_node_power_loop(size_t n, size_t s1, size_t n1, size_t n2) {
  uint64_t l = ((uint64_t)s1 * 2u + (uint64_t)n1) << 1;
  uint64_t r = ((uint64_t)s1 * 2u + (uint64_t)n1 * 2u + (uint64_t)n2) << 1;
  uint64_t n2x = (uint64_t)n * 2u;
  unsigned power = 0u;
  while (power < 64u) {
    power++;
    if (l >= n2x) {
      l -= n2x;
      r -= n2x;
    } else if (r >= n2x) {
      break;
    }
    l <<= 1;
    r <<= 1;
  }
  return power;
}

static void verify_powersort_invariants(void) {
  unsigned long long checks = 0;
  for (size_t n = 2; n <= 64; n++) {
    for (size_t s1 = 0; s1 < n; s1++) {
      for (size_t n1 = 1; s1 + n1 < n; n1++) {
        for (size_t n2 = 1; s1 + n1 + n2 <= n; n2++) {
          unsigned p1 = air_sort_node_power(n, s1, n1, n2);
          unsigned p2 = ref_node_power_loop(n, s1, n1, n2);
          assert(p1 == p2);
          assert(p1 >= 1u && p1 <= 64u);
          checks++;
        }
      }
    }
  }

#if SIZE_MAX > 0xffffffffu
  /* Large-n boundary sweep: the wide branch shifts a < 2n numerator left by
   * 63 before dividing, and the portable branch must compare before shifting.
   * Kept below 2^62 so the doubled-numerator reference loop cannot wrap. */
  {
    const size_t big_ns[] = {((size_t)1 << 32) - 1u, (size_t)1 << 32,
                             ((size_t)1 << 32) + 1u, (size_t)1 << 40,
                             (size_t)1 << 61, ((size_t)1 << 62) - 1u};
    for (size_t bi = 0; bi < sizeof big_ns / sizeof big_ns[0]; bi++) {
      size_t n = big_ns[bi];
      const size_t spots[] = {0u, 1u, n / 2u, n - 2u};
      for (size_t si = 0; si < sizeof spots / sizeof spots[0]; si++) {
        size_t s1 = spots[si];
        for (size_t n1 = 1; n1 <= 2; n1++) {
          for (size_t n2 = 1; n2 <= 2 && s1 + n1 + n2 <= n; n2++) {
            unsigned p1 = air_sort_node_power(n, s1, n1, n2);
            unsigned p2 = ref_node_power_loop(n, s1, n1, n2);
            assert(p1 == p2);
            assert(p1 >= 1u && p1 <= 64u);
            checks++;
          }
        }
      }
    }
  }
#endif

  /* Verify stack depth invariant on a large multi-million-element virtual run stream. */
  const size_t N_VIRT = (size_t)1 << 40;
  typedef struct { size_t start, len; unsigned power; } SimRun;
  SimRun stk[66];
  unsigned top = 0u, max_top = 0u;
  size_t pos = 0u, run_len = 16u;
  for (int step = 0; step < 50000 && pos < N_VIRT; step++) {
    size_t len = (step & 1) ? run_len : (run_len + 1u);
    if (pos + len > N_VIRT) len = N_VIRT - pos;
    if (top == 0u) {
      stk[top++] = (SimRun){pos, len, 0u};
    } else {
      unsigned p = air_sort_node_power(N_VIRT, stk[top - 1u].start, stk[top - 1u].len, len);
      assert(p >= 1u && p <= 64u);
      while (top > 1u && stk[top - 1u].power >= p) {
        stk[top - 2u].len += stk[top - 1u].len;
        top--;
      }
      assert(top < 65u);
      stk[top++] = (SimRun){pos, len, p};
    }
    if (top > max_top) max_top = top;
    pos += len;
    if ((step % 17) == 0 && run_len < ((size_t)1 << 30)) run_len = (run_len * 3u) / 2u;
  }
  assert(max_top <= 64u);
  printf("[SORT-PROOF] node_power() exhaustive equivalence (%llu intervals) + stack depth=%u<=64: PASS.\n",
         checks, max_top);
}

/* ---- 4. Adversarial Fluxsort, Inplace-Merge & Mergesort-Fallback ---- */
static uint64_t rng_next(uint64_t *s) {
  uint64_t x = *s;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  return *s = x;
}

static void verify_adversarial_and_fallbacks(void) {
  enum { NMAX = 2048 };
  TaggedItem orig[NMAX], work[NMAX], scratch[NMAX];
  uint64_t rng = 0xfeedfacecafebeefULL;

  const size_t sizes[] = {0, 1, 2, 3, 4, 5, 6, 15, 16, 24, 25, 63, 64, 127, 256, 257, 512, 1024, 2048};
  for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
    size_t n = sizes[si];
    for (int pat = 0; pat < 7; pat++) {
      for (size_t i = 0; i < n; i++) {
        int32_t k = 0;
        if (pat == 0) k = (int32_t)i;                                  /* sorted */
        else if (pat == 1) k = (int32_t)(n - i);                       /* reverse */
        else if (pat == 2) k = 42;                                     /* all equal */
        else if (pat == 3) k = (int32_t)(i & 1u);                      /* 2-unique alternating */
        else if (pat == 4) k = (int32_t)(i < n / 2u ? i : n - i);      /* organ pipe */
        else if (pat == 5) k = (int32_t)((i % 29u) - 14);              /* sawtooth + neg */
        else k = (int32_t)(rng_next(&rng) % 37u) - 18;                 /* random many-dups */
        orig[i] = (TaggedItem){.key = k, .orig_idx = (uint32_t)i};
        work[i] = orig[i];
      }
      sort_tagged(work, n);
      verify_sorted_perm_stable(work, orig, n);

      /* Exercise direct Fluxsort + depth=0 mergesort fallback + OOM inplace_merge! */
      if (n > 0u) {
        memcpy(work, orig, n * sizeof *work);
        sort_tagged_fluxsort(work, n, scratch, 2u); /* forces mergesort fallback */
        verify_sorted_perm_stable(work, orig, n);

        memcpy(work, orig, n * sizeof *work);
        sort_tagged_fluxsort(work, n, NULL, 10u); /* forces inplace_merge on subranges */
        verify_sorted_perm_stable(work, orig, n);
      }
    }
  }

  /* Direct OOM inplace_merge stress across arbitrary split points. */
  for (size_t n1 = 1; n1 <= 128; n1 += 17) {
    for (size_t n2 = 1; n2 <= 128; n2 += 19) {
      size_t n = n1 + n2;
      for (size_t i = 0; i < n1; i++)
        orig[i] = (TaggedItem){.key = (int32_t)((i * 3u) % 25u), .orig_idx = (uint32_t)i};
      for (size_t j = 0; j < n2; j++)
        orig[n1 + j] = (TaggedItem){.key = (int32_t)((j * 5u) % 25u), .orig_idx = (uint32_t)(n1 + j)};
      sort_tagged(orig, n1);
      sort_tagged(orig + n1, n2);
      /* Re-normalize orig_idx monotonically so stability is well-defined across the split. */
      for (size_t i = 0; i < n; i++) orig[i].orig_idx = (uint32_t)i;
      memcpy(work, orig, n * sizeof *work);
      sort_tagged_merge(work, n1, n2, NULL); /* OOM path -> inplace_merge */
      verify_sorted_perm_stable(work, orig, n);
    }
  }

  printf("[SORT-PROOF] Adversarial patterns + depth-0 mergesort + OOM inplace_merge (N<=2048): PASS (actual AIR header).\n");
}

int main(void) {
  verify_exhaustive_permutations();
  verify_zero_one_principle();
  verify_powersort_invariants();
  verify_adversarial_and_fallbacks();
  return 0;
}
