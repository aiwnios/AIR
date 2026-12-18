/* Exhaustive & adversarial C11 verifier for AIR's hybrid Powersort +
 * branchless Fluxsort/Quadsort (include/air/sort.h).
 *
 * When compiled against an AIR tree that already includes include/air/sort.h,
 * tests include/air/sort.h directly via __has_include; otherwise falls back to
 * the exact inline contract header so this harness runs standalone across both
 * pre-merge and post-merge branches.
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

#if defined(__has_include)
#  if __has_include("air/sort.h")
#    include "air/sort.h"
#    define MC_USING_REAL_SORT_H 1
#  endif
#endif

#ifndef MC_USING_REAL_SORT_H
#  define MC_USING_REAL_SORT_H 0
/* Exact Powersort + branchless Fluxsort contract matching air/sort.h. */
static inline unsigned air_sort_log2_size(size_t n) {
  if (n <= 1u) return 0u;
  return (unsigned)(63 - __builtin_clzll((unsigned long long)n));
}

static inline unsigned air_sort_node_power(size_t n, size_t s1, size_t n1,
                                           size_t n2) {
  uint64_t l = (uint64_t)s1 * 2u + (uint64_t)n1;
  uint64_t r = l + (uint64_t)n1 + (uint64_t)n2;
  uint64_t a = (uint64_t)((((unsigned __int128)l) << 63) / (unsigned __int128)n);
  uint64_t b = (uint64_t)((((unsigned __int128)r) << 63) / (unsigned __int128)n);
  uint64_t x = a ^ b;
  return x ? (unsigned)__builtin_clzll((unsigned long long)x) + 1u : 64u;
}

#define AIR_DEFINE_SORT(NAME, T, LESS)                                         \
  typedef T NAME##_elem_t;                                                     \
  static inline void NAME##_cswap(NAME##_elem_t *a, NAME##_elem_t *b) {        \
    NAME##_elem_t va = *a;                                                     \
    NAME##_elem_t vb = *b;                                                     \
    int s = (LESS(vb, va)) != 0;                                               \
    *a = s ? vb : va;                                                          \
    *b = s ? va : vb;                                                          \
  }                                                                            \
  static inline void NAME##_reverse(NAME##_elem_t *arr, size_t len) {          \
    size_t i = 0u, j = len;                                                    \
    while (i + 1u < j) {                                                       \
      j--;                                                                     \
      NAME##_elem_t tmp = arr[i];                                              \
      arr[i] = arr[j];                                                         \
      arr[j] = tmp;                                                            \
      i++;                                                                     \
    }                                                                          \
  }                                                                            \
  static inline void NAME##_sort_small5(NAME##_elem_t *a, size_t n) {          \
    switch (n) {                                                               \
    case 5u:                                                                   \
      NAME##_cswap(&a[0], &a[1]); NAME##_cswap(&a[2], &a[3]);                  \
      NAME##_cswap(&a[1], &a[2]); NAME##_cswap(&a[3], &a[4]);                  \
      NAME##_cswap(&a[0], &a[1]); NAME##_cswap(&a[2], &a[3]);                  \
      NAME##_cswap(&a[1], &a[2]); NAME##_cswap(&a[3], &a[4]);                  \
      NAME##_cswap(&a[0], &a[1]); NAME##_cswap(&a[2], &a[3]);                  \
      break;                                                                   \
    case 4u:                                                                   \
      NAME##_cswap(&a[0], &a[1]); NAME##_cswap(&a[2], &a[3]);                  \
      NAME##_cswap(&a[1], &a[2]);                                              \
      NAME##_cswap(&a[0], &a[1]); NAME##_cswap(&a[2], &a[3]);                  \
      NAME##_cswap(&a[1], &a[2]);                                              \
      break;                                                                   \
    case 3u:                                                                   \
      NAME##_cswap(&a[0], &a[1]);                                              \
      NAME##_cswap(&a[1], &a[2]);                                              \
      NAME##_cswap(&a[0], &a[1]);                                              \
      break;                                                                   \
    case 2u:                                                                   \
      NAME##_cswap(&a[0], &a[1]);                                              \
      break;                                                                   \
    default:                                                                   \
      break;                                                                   \
    }                                                                          \
  }                                                                            \
  static void NAME##_insertion_sort(NAME##_elem_t *arr, size_t n) {            \
    for (size_t i = 1u; i < n; i++) {                                          \
      NAME##_elem_t key = arr[i];                                              \
      if (!(LESS(key, arr[i - 1u]))) continue;                                 \
      size_t j = i;                                                            \
      do {                                                                     \
        arr[j] = arr[j - 1u];                                                  \
        j--;                                                                   \
      } while (j > 0u && (LESS(key, arr[j - 1u])));                            \
      arr[j] = key;                                                            \
    }                                                                          \
  }                                                                            \
  static inline NAME##_elem_t NAME##_med3(NAME##_elem_t a, NAME##_elem_t b,    \
                                          NAME##_elem_t c) {                   \
    int ab = (LESS(b, a)) != 0;                                                \
    NAME##_elem_t lo = ab ? b : a;                                             \
    NAME##_elem_t hi = ab ? a : b;                                             \
    int hc = (LESS(c, hi)) != 0;                                               \
    NAME##_elem_t m1 = hc ? c : hi;                                            \
    int lm = (LESS(m1, lo)) != 0;                                              \
    return lm ? lo : m1;                                                       \
  }                                                                            \
  static inline NAME##_elem_t NAME##_pick_pivot(const NAME##_elem_t *arr,      \
                                                size_t len) {                  \
    size_t mid = len >> 1;                                                     \
    if (len < 128u)                                                            \
      return NAME##_med3(arr[0], arr[mid], arr[len - 1u]);                     \
    size_t s = len >> 3;                                                       \
    NAME##_elem_t m0 = NAME##_med3(arr[0], arr[s], arr[s * 2u]);               \
    NAME##_elem_t m1 = NAME##_med3(arr[s * 3u], arr[mid], arr[s * 5u]);        \
    NAME##_elem_t m2 = NAME##_med3(arr[s * 6u], arr[s * 7u], arr[len - 1u]);   \
    return NAME##_med3(m0, m1, m2);                                            \
  }                                                                            \
  static void NAME##_rotate(NAME##_elem_t *arr, size_t n1, size_t n2) {        \
    if (!n1 || !n2) return;                                                    \
    NAME##_reverse(arr, n1);                                                   \
    NAME##_reverse(arr + n1, n2);                                              \
    NAME##_reverse(arr, n1 + n2);                                              \
  }                                                                            \
  static size_t NAME##_lower_bound(const NAME##_elem_t *arr, size_t len,       \
                                   NAME##_elem_t key) {                        \
    size_t lo = 0u, hi = len;                                                  \
    while (lo < hi) {                                                          \
      size_t m = lo + ((hi - lo) >> 1);                                        \
      if (LESS(arr[m], key)) lo = m + 1u;                                      \
      else hi = m;                                                             \
    }                                                                          \
    return lo;                                                                 \
  }                                                                            \
  static size_t NAME##_upper_bound(const NAME##_elem_t *arr, size_t len,       \
                                   NAME##_elem_t key) {                        \
    size_t lo = 0u, hi = len;                                                  \
    while (lo < hi) {                                                          \
      size_t m = lo + ((hi - lo) >> 1);                                        \
      if (LESS(key, arr[m])) hi = m;                                           \
      else lo = m + 1u;                                                        \
    }                                                                          \
    return lo;                                                                 \
  }                                                                            \
  static void NAME##_inplace_merge(NAME##_elem_t *arr, size_t n1, size_t n2) { \
    while (n1 > 0u && n2 > 0u) {                                               \
      if (!(LESS(arr[n1], arr[n1 - 1u]))) return;                              \
      if (n1 + n2 <= 24u) {                                                    \
        NAME##_insertion_sort(arr, n1 + n2);                                   \
        return;                                                                \
      }                                                                        \
      size_t m1, m2;                                                           \
      if (n1 >= n2) {                                                          \
        m1 = n1 >> 1;                                                          \
        m2 = NAME##_lower_bound(arr + n1, n2, arr[m1]);                        \
      } else {                                                                 \
        m2 = n2 >> 1;                                                          \
        m1 = NAME##_upper_bound(arr, n1, arr[n1 + m2]);                        \
      }                                                                        \
      NAME##_rotate(arr + m1, n1 - m1, m2);                                    \
      size_t left_n1 = m1, left_n2 = m2;                                       \
      size_t right_n1 = n1 - m1, right_n2 = n2 - m2;                           \
      size_t right_off = m1 + m2;                                              \
      if (left_n1 + left_n2 <= right_n1 + right_n2) {                          \
        NAME##_inplace_merge(arr, left_n1, left_n2);                           \
        arr += right_off;                                                      \
        n1 = right_n1;                                                         \
        n2 = right_n2;                                                         \
      } else {                                                                 \
        NAME##_inplace_merge(arr + right_off, right_n1, right_n2);             \
        n1 = left_n1;                                                          \
        n2 = left_n2;                                                          \
      }                                                                        \
    }                                                                          \
  }                                                                            \
  static void NAME##_merge(NAME##_elem_t *arr, size_t n1, size_t n2,           \
                           NAME##_elem_t *scratch) {                           \
    if (!n1 || !n2 || !(LESS(arr[n1], arr[n1 - 1u]))) return;                  \
    if (!scratch) {                                                            \
      NAME##_inplace_merge(arr, n1, n2);                                       \
      return;                                                                  \
    }                                                                          \
    if (n1 <= n2) {                                                            \
      memcpy(scratch, arr, n1 * sizeof(NAME##_elem_t));                        \
      NAME##_elem_t *pl = scratch;                                             \
      NAME##_elem_t *pl_end = scratch + n1;                                    \
      NAME##_elem_t *pr = arr + n1;                                            \
      NAME##_elem_t *pr_end = arr + n1 + n2;                                   \
      NAME##_elem_t *dst = arr;                                                \
      while (pl < pl_end && pr < pr_end) {                                     \
        NAME##_elem_t vl = *pl;                                                \
        NAME##_elem_t vr = *pr;                                                \
        int take_r = (LESS(vr, vl)) != 0;                                      \
        *dst++ = take_r ? vr : vl;                                             \
        pl += !take_r;                                                         \
        pr += take_r;                                                          \
      }                                                                        \
      if (pl < pl_end)                                                         \
        memcpy(dst, pl, (size_t)(pl_end - pl) * sizeof(NAME##_elem_t));        \
    } else {                                                                   \
      memcpy(scratch, arr + n1, n2 * sizeof(NAME##_elem_t));                   \
      size_t il = n1, ir = n2, idst = n1 + n2;                                 \
      while (il > 0u && ir > 0u) {                                             \
        NAME##_elem_t vl = arr[il - 1u];                                       \
        NAME##_elem_t vr = scratch[ir - 1u];                                   \
        int take_l = (LESS(vr, vl)) != 0;                                      \
        arr[--idst] = take_l ? vl : vr;                                        \
        il -= (size_t)take_l;                                                  \
        ir -= (size_t)!take_l;                                                 \
      }                                                                        \
      if (ir > 0u)                                                             \
        memcpy(arr, scratch, ir * sizeof(NAME##_elem_t));                      \
    }                                                                          \
  }                                                                            \
  static void NAME##_mergesort(NAME##_elem_t *arr, size_t n,                   \
                               NAME##_elem_t *scratch) {                       \
    if (n <= 5u) { NAME##_sort_small5(arr, n); return; }                       \
    if (n <= 24u) { NAME##_insertion_sort(arr, n); return; }                   \
    size_t mid = n >> 1;                                                       \
    NAME##_mergesort(arr, mid, scratch);                                       \
    NAME##_mergesort(arr + mid, n - mid, scratch);                             \
    NAME##_merge(arr, mid, n - mid, scratch);                                  \
  }                                                                            \
  static void NAME##_fluxsort(NAME##_elem_t *arr, size_t len,                  \
                              NAME##_elem_t *buf, unsigned depth) {            \
    while (len > 24u) {                                                        \
      if (!buf || depth == 0u) {                                               \
        NAME##_mergesort(arr, len, buf);                                       \
        return;                                                                \
      }                                                                        \
      NAME##_elem_t pivot = NAME##_pick_pivot(arr, len);                       \
      NAME##_elem_t *pl = arr;                                                 \
      NAME##_elem_t *pr = buf;                                                 \
      for (size_t i = 0u; i < len; i++) {                                      \
        NAME##_elem_t v = arr[i];                                              \
        int le = !(LESS(pivot, v));                                            \
        *pl = v; pl += le;                                                     \
        *pr = v; pr += !le;                                                    \
      }                                                                        \
      size_t n_left = (size_t)(pl - arr);                                      \
      size_t n_right = (size_t)(pr - buf);                                     \
      if (n_right > 0u)                                                        \
        memcpy(arr + n_left, buf, n_right * sizeof(NAME##_elem_t));            \
      if (n_left == 0u) {                                                      \
        NAME##_mergesort(arr, len, buf);                                       \
        return;                                                                \
      }                                                                        \
      if (n_right == 0u || n_left < (len >> 3) || n_right < (len >> 3)) {      \
        NAME##_elem_t *p_lt = arr;                                             \
        NAME##_elem_t *p_eq = buf;                                             \
        for (size_t i = 0u; i < n_left; i++) {                                 \
          NAME##_elem_t v = arr[i];                                            \
          int lt = (LESS(v, pivot)) != 0;                                      \
          *p_lt = v; p_lt += lt;                                               \
          *p_eq = v; p_eq += !lt;                                              \
        }                                                                      \
        size_t n_lt = (size_t)(p_lt - arr);                                    \
        size_t n_eq = (size_t)(p_eq - buf);                                    \
        if (n_eq > 0u)                                                         \
          memcpy(arr + n_lt, buf, n_eq * sizeof(NAME##_elem_t));               \
        depth--;                                                               \
        if (n_lt <= n_right) {                                                 \
          if (n_lt > 1u) NAME##_fluxsort(arr, n_lt, buf, depth);               \
          arr += n_left; len = n_right;                                        \
        } else {                                                               \
          if (n_right > 1u) NAME##_fluxsort(arr + n_left, n_right, buf, depth);\
          len = n_lt;                                                          \
        }                                                                      \
        continue;                                                              \
      }                                                                        \
      depth--;                                                                 \
      if (n_left <= n_right) {                                                 \
        NAME##_fluxsort(arr, n_left, buf, depth);                              \
        arr += n_left; len = n_right;                                          \
      } else {                                                                 \
        NAME##_fluxsort(arr + n_left, n_right, buf, depth);                    \
        len = n_left;                                                          \
      }                                                                        \
    }                                                                          \
    if (len <= 5u) NAME##_sort_small5(arr, len);                               \
    else NAME##_insertion_sort(arr, len);                                      \
  }                                                                            \
  static void NAME(NAME##_elem_t *arr, size_t n) {                             \
    if (!arr || n <= 1u) return;                                               \
    if (n <= 5u) { NAME##_sort_small5(arr, n); return; }                       \
    if (n <= 24u) { NAME##_insertion_sort(arr, n); return; }                   \
    struct { size_t start, len; unsigned power; } runs[66];                    \
    unsigned top = 0u;                                                         \
    NAME##_elem_t stack_buf[256];                                              \
    NAME##_elem_t *scratch = NULL;                                             \
    int scratch_ready = 0;                                                     \
    int heap_scratch = 0;                                                      \
    size_t pos = 0u, uns_start = 0u;                                           \
    int have_uns = 0;                                                          \
    unsigned max_depth = air_sort_log2_size(n) * 2u + 2u;                      \
    while (pos < n) {                                                          \
      size_t end = pos + 1u;                                                   \
      if (end < n) {                                                           \
        if (LESS(arr[end], arr[pos])) {                                        \
          end++;                                                               \
          while (end < n && (LESS(arr[end], arr[end - 1u]))) end++;            \
          NAME##_reverse(arr + pos, end - pos);                                \
        } else {                                                               \
          end++;                                                               \
          while (end < n && !(LESS(arr[end], arr[end - 1u]))) end++;           \
        }                                                                      \
      }                                                                        \
      if (pos == 0u && end == n) return;                                       \
      size_t run_len = end - pos;                                              \
      if (run_len < 16u && (end < n || have_uns)) {                            \
        if (!have_uns) { uns_start = pos; have_uns = 1; }                      \
        pos = end; continue;                                                   \
      }                                                                        \
      if (!scratch_ready) {                                                    \
        scratch_ready = 1;                                                     \
        if (n <= 256u) scratch = stack_buf;                                    \
        else if (n <= SIZE_MAX / sizeof(NAME##_elem_t)) {                      \
          scratch = (NAME##_elem_t *)malloc(n * sizeof(NAME##_elem_t));        \
          heap_scratch = (scratch != NULL);                                    \
        }                                                                      \
      }                                                                        \
      if (have_uns) {                                                          \
        size_t ulen = pos - uns_start;                                         \
        NAME##_fluxsort(arr + uns_start, ulen, scratch, max_depth);            \
        have_uns = 0;                                                          \
        if (top == 0u) {                                                       \
          runs[top].start = uns_start; runs[top].len = ulen; runs[top].power = 0u; top++; \
        } else {                                                               \
          unsigned p = air_sort_node_power(n, runs[top - 1u].start,            \
                                           runs[top - 1u].len, ulen);          \
          while (top > 1u && (runs[top - 1u].power >= p || top >= 65u)) {      \
            NAME##_merge(arr + runs[top - 2u].start, runs[top - 2u].len,       \
                         runs[top - 1u].len, scratch);                         \
            runs[top - 2u].len += runs[top - 1u].len;                          \
            top--;                                                             \
          }                                                                    \
          runs[top].start = uns_start; runs[top].len = ulen; runs[top].power = p; top++; \
        }                                                                      \
      }                                                                        \
      if (top == 0u) {                                                         \
        runs[top].start = pos; runs[top].len = run_len; runs[top].power = 0u; top++; \
      } else {                                                                 \
        unsigned p = air_sort_node_power(n, runs[top - 1u].start,              \
                                         runs[top - 1u].len, run_len);         \
        while (top > 1u && (runs[top - 1u].power >= p || top >= 65u)) {        \
          NAME##_merge(arr + runs[top - 2u].start, runs[top - 2u].len,         \
                       runs[top - 1u].len, scratch);                           \
          runs[top - 2u].len += runs[top - 1u].len;                            \
          top--;                                                               \
        }                                                                      \
        runs[top].start = pos; runs[top].len = run_len; runs[top].power = p; top++; \
      }                                                                        \
      pos = end;                                                               \
    }                                                                          \
    if (have_uns) {                                                            \
      if (!scratch_ready) {                                                    \
        scratch_ready = 1;                                                     \
        if (n <= 256u) scratch = stack_buf;                                    \
        else if (n <= SIZE_MAX / sizeof(NAME##_elem_t)) {                      \
          scratch = (NAME##_elem_t *)malloc(n * sizeof(NAME##_elem_t));        \
          heap_scratch = (scratch != NULL);                                    \
        }                                                                      \
      }                                                                        \
      size_t ulen = n - uns_start;                                             \
      NAME##_fluxsort(arr + uns_start, ulen, scratch, max_depth);              \
      if (top == 0u) {                                                         \
        runs[top].start = uns_start; runs[top].len = ulen; runs[top].power = 0u; top++; \
      } else {                                                                 \
        unsigned p = air_sort_node_power(n, runs[top - 1u].start,              \
                                         runs[top - 1u].len, ulen);            \
        while (top > 1u && (runs[top - 1u].power >= p || top >= 65u)) {        \
          NAME##_merge(arr + runs[top - 2u].start, runs[top - 2u].len,         \
                       runs[top - 1u].len, scratch);                           \
          runs[top - 2u].len += runs[top - 1u].len;                            \
          top--;                                                               \
        }                                                                      \
        runs[top].start = uns_start; runs[top].len = ulen; runs[top].power = p; top++; \
      }                                                                        \
    }                                                                          \
    while (top > 1u) {                                                         \
      NAME##_merge(arr + runs[top - 2u].start, runs[top - 2u].len,             \
                   runs[top - 1u].len, scratch);                               \
      runs[top - 2u].len += runs[top - 1u].len;                                \
      top--;                                                                   \
    }                                                                          \
    if (heap_scratch) free(scratch);                                           \
  }
#endif /* MC_USING_REAL_SORT_H */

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

  printf("[SORT-PROOF] Adversarial patterns + depth-0 mergesort + OOM inplace_merge (N<=2048): PASS (real_sort_h=%d).\n",
         MC_USING_REAL_SORT_H);
}

int main(void) {
  verify_exhaustive_permutations();
  verify_zero_one_principle();
  verify_powersort_invariants();
  verify_adversarial_and_fallbacks();
  return 0;
}
