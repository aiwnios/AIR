/* sort.h — Standalone, zero-dependency, deterministic, strictly stable
 * hybrid sorting algorithm in pure C11.
 *
 * Architecture:
 *   - N <= 5:   Branchless stable odd-even sorting networks (adjacent swaps).
 *   - N <= 24:  Strictly-descending prefix reversal (O(n) on reversed) +
 *               unguarded adaptive insertion sort (O(n) on sorted).
 *   - N > 24:   Single-pass natural run scanner using branchless 8-element
 *               aligned monotonicity probes inside unsorted regions (catches
 *               100% of runs >= 16 with ~0% branch mispredictions on random
 *               data) + Munro & Wild Powersort optimal merge tree + prefix/
 *               suffix-trimmed adaptive galloping merge + 4-way load-batched
 *               branchless ping-pong Fluxsort partitioning (med3 / Tukey
 *               ninther / 27-elem pseudomedian pivot + equal-key peeling).
 *   - Memory:   Byte-bounded stack scratch (up to 256 elems for <=16B types,
 *               capped at ~4 KiB for large structs), lazy single heap scratch,
 *               O(n log n) mergesort depth fallback, and O(1)-space in-place
 *               stable rotation merge on allocation failure (OOM).
 *
 * Usage:
 *   #include "air/sort.h"
 *
 *   // 1. Strict weak ordering predicate: returns non-zero iff (a < b)
 *   #define MY_LESS(a, b) ((a) < (b))
 *   AIR_DEFINE_SORT(sort_i64, int64_t, MY_LESS)
 *   // -> defines: static void sort_i64(int64_t *arr, size_t n)
 *
 *   // 2. Adapter for qsort-style 3-way comparator: int cmp(const void *, const void *)
 *   AIR_DEFINE_SORT_CMP(sort_records, MyRecord, my_qsort_cmp)
 *   // -> defines: static void sort_records(MyRecord *arr, size_t n)
 */
#ifndef AIR_SORT_H
#define AIR_SORT_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static inline unsigned air_sort_log2_size(size_t n) {
  if (n <= 1u) return 0u;
#if defined(__GNUC__) || defined(__clang__)
  return (unsigned)(63 - __builtin_clzll((unsigned long long)n));
#else
  unsigned r = 0u;
  while (n > 1u) {
    n >>= 1;
    r++;
  }
  return r;
#endif
}

/* Munro & Wild (2018) Powersort node power for adjacent runs [s1, s1+n1) and
 * [s1+n1, s1+n1+n2) in an array of length n (n <= 2^63). */
static inline unsigned air_sort_node_power(size_t n, size_t s1, size_t n1,
                                              size_t n2) {
  uint64_t l = (uint64_t)s1 * 2u + (uint64_t)n1;
  uint64_t r = l + (uint64_t)n1 + (uint64_t)n2;
  /* Compare successive binary digits of the two run midpoints directly.
   * For valid adjacent nonempty runs, l < r < 2*n and n <= 2^63;
   * after subtracting their common leading digit both are < n. The
   * doubling below therefore stays in uint64_t. This returns the same
   * first differing digit as the two scaled 128-bit divisions, without
   * materializing wide quotients (or requiring wide division support). */
  unsigned power = 0u;
  while (power < 64u) {
    power++;
    if (l >= n) {
      l -= n;
      r -= n;
    } else if (r >= n) {
      break;
    }
    l <<= 1;
    r <<= 1;
  }
  return power;
}

#define AIR_DEFINE_SORT(NAME, T, LESS)                                      \
  typedef T NAME##_elem_t;                                                     \
  enum {                                                                       \
    NAME##_stack_cap = (sizeof(NAME##_elem_t) <= 16u)                          \
                           ? 256u                                              \
                           : ((4096u / sizeof(NAME##_elem_t)) > 32u            \
                                  ? (4096u / sizeof(NAME##_elem_t))            \
                                  : 32u)                                       \
  };                                                                           \
                                                                               \
  static inline void NAME##_cswap(NAME##_elem_t *a, NAME##_elem_t *b) {        \
    NAME##_elem_t va = *a;                                                     \
    NAME##_elem_t vb = *b;                                                     \
    int s = (LESS(vb, va)) != 0;                                               \
    *a = s ? vb : va;                                                          \
    *b = s ? va : vb;                                                          \
  }                                                                            \
                                                                               \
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
                                                                               \
  /* Branchless stable odd-even sorting networks for N <= 5. */                \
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
                                                                               \
  static void NAME##_insertion_from(NAME##_elem_t *arr, size_t n,              \
                                    size_t start) {                            \
    for (size_t i = start; i < n; i++) {                                       \
      NAME##_elem_t key = arr[i];                                              \
      if (!(LESS(key, arr[i - 1u]))) continue;                                 \
      if (LESS(key, arr[0])) {                                                 \
        memmove(arr + 1u, arr, i * sizeof(NAME##_elem_t));                     \
        arr[0] = key;                                                          \
        continue;                                                              \
      }                                                                        \
      size_t j = i;                                                            \
      do {                                                                     \
        arr[j] = arr[j - 1u];                                                  \
        j--;                                                                   \
      } while (LESS(key, arr[j - 1u]));                                        \
      arr[j] = key;                                                            \
    }                                                                          \
  }                                                                            \
                                                                               \
  static inline void NAME##_insertion_sort(NAME##_elem_t *arr, size_t n) {     \
    if (n <= 1u) return;                                                       \
    if (LESS(arr[1], arr[0])) {                                                \
      size_t i = 2u;                                                           \
      while (i < n && (LESS(arr[i], arr[i - 1u]))) i++;                        \
      NAME##_reverse(arr, i);                                                  \
      if (i == n) return;                                                      \
      NAME##_insertion_from(arr, n, i);                                        \
      return;                                                                  \
    }                                                                          \
    NAME##_insertion_from(arr, n, 1u);                                         \
  }                                                                            \
                                                                               \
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
                                                                               \
  static inline NAME##_elem_t NAME##_ninther(const NAME##_elem_t *arr,         \
                                             size_t len) {                     \
    size_t mid = len >> 1;                                                     \
    size_t s = len >> 3;                                                       \
    NAME##_elem_t m0 = NAME##_med3(arr[0], arr[s], arr[s * 2u]);               \
    NAME##_elem_t m1 = NAME##_med3(arr[s * 3u], arr[mid], arr[s * 5u]);        \
    NAME##_elem_t m2 = NAME##_med3(arr[s * 6u], arr[s * 7u], arr[len - 1u]);   \
    return NAME##_med3(m0, m1, m2);                                            \
  }                                                                            \
                                                                               \
  static inline NAME##_elem_t NAME##_pick_pivot(const NAME##_elem_t *arr,      \
                                                size_t len) {                  \
    if (len < 128u)                                                            \
      return NAME##_med3(arr[0], arr[len >> 1], arr[len - 1u]);                \
    if (len < 2048u)                                                           \
      return NAME##_ninther(arr, len);                                         \
    size_t third = len / 3u;                                                   \
    NAME##_elem_t a = NAME##_ninther(arr, third);                              \
    NAME##_elem_t b = NAME##_ninther(arr + third, third);                      \
    NAME##_elem_t c = NAME##_ninther(arr + third * 2u, len - third * 2u);      \
    return NAME##_med3(a, b, c);                                               \
  }                                                                            \
                                                                               \
  static void NAME##_rotate(NAME##_elem_t *arr, size_t n1, size_t n2) {        \
    if (!n1 || !n2) return;                                                    \
    NAME##_reverse(arr, n1);                                                   \
    NAME##_reverse(arr + n1, n2);                                              \
    NAME##_reverse(arr, n1 + n2);                                              \
  }                                                                            \
                                                                               \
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
                                                                               \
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
                                                                               \
  static size_t NAME##_gallop_upper(const NAME##_elem_t *arr, size_t len,      \
                                    NAME##_elem_t key) {                       \
    size_t lo = 0u, step = 1u;                                                 \
    while (step < len && !(LESS(key, arr[step]))) {                            \
      lo = step;                                                               \
      step = (step << 1) + 1u;                                                 \
    }                                                                          \
    size_t hi = (step < len) ? step : len;                                     \
    return lo + NAME##_upper_bound(arr + lo, hi - lo, key);                    \
  }                                                                            \
                                                                               \
  static size_t NAME##_gallop_lower(const NAME##_elem_t *arr, size_t len,      \
                                    NAME##_elem_t key) {                       \
    size_t lo = 0u, step = 1u;                                                 \
    while (step < len && (LESS(arr[step], key))) {                             \
      lo = step;                                                               \
      step = (step << 1) + 1u;                                                 \
    }                                                                          \
    size_t hi = (step < len) ? step : len;                                     \
    return lo + NAME##_lower_bound(arr + lo, hi - lo, key);                    \
  }                                                                            \
                                                                               \
  static size_t NAME##_gallop_upper_right(const NAME##_elem_t *arr, size_t len,\
                                          NAME##_elem_t key) {                 \
    size_t hi = len, step = 1u;                                                \
    while (step <= hi && (LESS(key, arr[hi - step]))) {                        \
      hi -= step;                                                              \
      step <<= 1;                                                              \
    }                                                                          \
    size_t lo = (step <= hi) ? (hi - step) : 0u;                               \
    return lo + NAME##_upper_bound(arr + lo, hi - lo, key);                    \
  }                                                                            \
                                                                               \
  static size_t NAME##_gallop_lower_right(const NAME##_elem_t *arr, size_t len,\
                                          NAME##_elem_t key) {                 \
    size_t hi = len, step = 1u;                                                \
    while (step <= hi && !(LESS(arr[hi - step], key))) {                       \
      hi -= step;                                                              \
      step <<= 1;                                                              \
    }                                                                          \
    size_t lo = (step <= hi) ? (hi - step) : 0u;                               \
    return lo + NAME##_lower_bound(arr + lo, hi - lo, key);                    \
  }                                                                            \
                                                                               \
  /* OOM fallback: O(1)-space stable rotation merge. */                        \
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
                                                                               \
  /* Stable prefix/suffix-trimmed adaptive galloping merge (uses <= min(n1,n2) \
   * scratch elements, or O(1)-space rotation merge when scratch == NULL). */  \
  static void NAME##_merge(NAME##_elem_t *arr, size_t n1, size_t n2,           \
                           NAME##_elem_t *scratch) {                           \
    if (!n1 || !n2 || !(LESS(arr[n1], arr[n1 - 1u]))) return;                  \
    if (!scratch) {                                                            \
      NAME##_inplace_merge(arr, n1, n2);                                       \
      return;                                                                  \
    }                                                                          \
    size_t skip_l = NAME##_gallop_upper(arr, n1, arr[n1]);                     \
    arr += skip_l;                                                             \
    n1 -= skip_l;                                                              \
    if (!n1) return;                                                           \
    n2 = NAME##_gallop_lower_right(arr + n1, n2, arr[n1 - 1u]);                \
    if (!n2) return;                                                           \
                                                                               \
    if (n1 <= n2) {                                                            \
      memcpy(scratch, arr, n1 * sizeof(NAME##_elem_t));                        \
      NAME##_elem_t *pl = scratch, *pl_end = scratch + n1;                     \
      NAME##_elem_t *pr = arr + n1, *pr_end = arr + n1 + n2;                   \
      NAME##_elem_t *dst = arr;                                                \
      unsigned min_gallop = 7u;                                                \
      while (pl < pl_end && pr < pr_end) {                                     \
        unsigned cl = 0u, cr = 0u;                                             \
        do {                                                                   \
          if (LESS(*pr, *pl)) {                                                \
            *dst++ = *pr++;                                                    \
            cr++; cl = 0u;                                                     \
            if (pr >= pr_end) goto done_fwd;                                   \
          } else {                                                             \
            *dst++ = *pl++;                                                    \
            cl++; cr = 0u;                                                     \
            if (pl >= pl_end) goto done_fwd;                                   \
          }                                                                    \
        } while ((cl | cr) < min_gallop);                                      \
        for (;;) {                                                             \
          size_t kl = NAME##_gallop_upper(pl, (size_t)(pl_end - pl), *pr);     \
          if (kl > 0u) {                                                       \
            memcpy(dst, pl, kl * sizeof(NAME##_elem_t));                       \
            dst += kl; pl += kl;                                               \
            if (pl >= pl_end) goto done_fwd;                                   \
          }                                                                    \
          *dst++ = *pr++;                                                      \
          if (pr >= pr_end) goto done_fwd;                                     \
          size_t kr = NAME##_gallop_lower(pr, (size_t)(pr_end - pr), *pl);     \
          if (kr > 0u) {                                                       \
            memmove(dst, pr, kr * sizeof(NAME##_elem_t));                      \
            dst += kr; pr += kr;                                               \
            if (pr >= pr_end) goto done_fwd;                                   \
          }                                                                    \
          *dst++ = *pl++;                                                      \
          if (pl >= pl_end) goto done_fwd;                                     \
          if (min_gallop > 1u) min_gallop--;                                   \
          if (kl < 7u && kr < 7u) break;                                       \
        }                                                                      \
        min_gallop += 2u;                                                      \
      }                                                                        \
    done_fwd:                                                                  \
      if (pl < pl_end)                                                         \
        memcpy(dst, pl, (size_t)(pl_end - pl) * sizeof(NAME##_elem_t));        \
    } else {                                                                   \
      memcpy(scratch, arr + n1, n2 * sizeof(NAME##_elem_t));                   \
      size_t il = n1, ir = n2, idst = n1 + n2;                                 \
      unsigned min_gallop = 7u;                                                \
      while (il > 0u && ir > 0u) {                                             \
        unsigned cl = 0u, cr = 0u;                                             \
        do {                                                                   \
          if (LESS(scratch[ir - 1u], arr[il - 1u])) {                          \
            arr[--idst] = arr[--il];                                           \
            cl++; cr = 0u;                                                     \
            if (il == 0u) goto done_bwd;                                       \
          } else {                                                             \
            arr[--idst] = scratch[--ir];                                       \
            cr++; cl = 0u;                                                     \
            if (ir == 0u) goto done_bwd;                                       \
          }                                                                    \
        } while ((cl | cr) < min_gallop);                                      \
        for (;;) {                                                             \
          size_t pos_l = NAME##_gallop_upper_right(arr, il, scratch[ir - 1u]); \
          size_t kl = il - pos_l;                                              \
          if (kl > 0u) {                                                       \
            idst -= kl; il -= kl;                                              \
            memmove(arr + idst, arr + il, kl * sizeof(NAME##_elem_t));         \
            if (il == 0u) goto done_bwd;                                       \
          }                                                                    \
          arr[--idst] = scratch[--ir];                                         \
          if (ir == 0u) goto done_bwd;                                         \
          size_t pos_r = NAME##_gallop_lower_right(scratch, ir, arr[il - 1u]); \
          size_t kr = ir - pos_r;                                              \
          if (kr > 0u) {                                                       \
            idst -= kr; ir -= kr;                                              \
            memcpy(arr + idst, scratch + ir, kr * sizeof(NAME##_elem_t));      \
            if (ir == 0u) goto done_bwd;                                       \
          }                                                                    \
          arr[--idst] = arr[--il];                                             \
          if (il == 0u) goto done_bwd;                                         \
          if (min_gallop > 1u) min_gallop--;                                   \
          if (kl < 7u && kr < 7u) break;                                       \
        }                                                                      \
        min_gallop += 2u;                                                      \
      }                                                                        \
    done_bwd:                                                                  \
      if (ir > 0u)                                                             \
        memcpy(arr, scratch, ir * sizeof(NAME##_elem_t));                      \
    }                                                                          \
  }                                                                            \
                                                                               \
  static void NAME##_mergesort(NAME##_elem_t *arr, size_t n,                   \
                               NAME##_elem_t *scratch) {                       \
    if (n <= 5u) { NAME##_sort_small5(arr, n); return; }                       \
    if (n <= 24u) { NAME##_insertion_sort(arr, n); return; }                   \
    size_t mid = n >> 1;                                                       \
    NAME##_mergesort(arr, mid, scratch);                                       \
    NAME##_mergesort(arr + mid, n - mid, scratch);                             \
    NAME##_merge(arr, mid, n - mid, scratch);                                  \
  }                                                                            \
                                                                               \
  /* 4-way load-batched branchless stable partition (breaks aliasing). */      \
  static inline size_t NAME##_part_le(const NAME##_elem_t *src, size_t len,    \
                                      NAME##_elem_t pivot,                     \
                                      NAME##_elem_t *dst_l,                    \
                                      NAME##_elem_t *dst_r) {                  \
    NAME##_elem_t *pl = dst_l, *pr = dst_r;                                    \
    size_t i = 0u;                                                             \
    for (; i + 4u <= len; i += 4u) {                                           \
      NAME##_elem_t v0 = src[i], v1 = src[i + 1u],                             \
                    v2 = src[i + 2u], v3 = src[i + 3u];                        \
      int le0 = !(LESS(pivot, v0)), le1 = !(LESS(pivot, v1));                  \
      int le2 = !(LESS(pivot, v2)), le3 = !(LESS(pivot, v3));                  \
      *pl = v0; pl += le0; *pr = v0; pr += !le0;                               \
      *pl = v1; pl += le1; *pr = v1; pr += !le1;                               \
      *pl = v2; pl += le2; *pr = v2; pr += !le2;                               \
      *pl = v3; pl += le3; *pr = v3; pr += !le3;                               \
    }                                                                          \
    for (; i < len; i++) {                                                     \
      NAME##_elem_t v = src[i];                                                \
      int le = !(LESS(pivot, v));                                              \
      *pl = v; pl += le; *pr = v; pr += !le;                                   \
    }                                                                          \
    return (size_t)(pl - dst_l);                                               \
  }                                                                            \
                                                                               \
  static inline size_t NAME##_part_lt(const NAME##_elem_t *src, size_t len,    \
                                      NAME##_elem_t pivot,                     \
                                      NAME##_elem_t *dst_l,                    \
                                      NAME##_elem_t *dst_r) {                  \
    NAME##_elem_t *pl = dst_l, *pr = dst_r;                                    \
    size_t i = 0u;                                                             \
    for (; i + 4u <= len; i += 4u) {                                           \
      NAME##_elem_t v0 = src[i], v1 = src[i + 1u],                             \
                    v2 = src[i + 2u], v3 = src[i + 3u];                        \
      int lt0 = (LESS(v0, pivot)) != 0, lt1 = (LESS(v1, pivot)) != 0;          \
      int lt2 = (LESS(v2, pivot)) != 0, lt3 = (LESS(v3, pivot)) != 0;          \
      *pl = v0; pl += lt0; *pr = v0; pr += !lt0;                               \
      *pl = v1; pl += lt1; *pr = v1; pr += !lt1;                               \
      *pl = v2; pl += lt2; *pr = v2; pr += !lt2;                               \
      *pl = v3; pl += lt3; *pr = v3; pr += !lt3;                               \
    }                                                                          \
    for (; i < len; i++) {                                                     \
      NAME##_elem_t v = src[i];                                                \
      int lt = (LESS(v, pivot)) != 0;                                          \
      *pl = v; pl += lt; *pr = v; pr += !lt;                                   \
    }                                                                          \
    return (size_t)(pl - dst_l);                                               \
  }                                                                            \
                                                                               \
  static void NAME##_fluxsort(NAME##_elem_t *arr, size_t len,                  \
                              NAME##_elem_t *buf, unsigned depth);             \
                                                                               \
  static void NAME##_fluxsort_to(NAME##_elem_t *src, size_t len,               \
                                 NAME##_elem_t *dst, unsigned depth) {         \
    while (len > 24u) {                                                        \
      if (depth == 0u) {                                                       \
        memcpy(dst, src, len * sizeof(NAME##_elem_t));                         \
        NAME##_mergesort(dst, len, src);                                       \
        return;                                                                \
      }                                                                        \
      NAME##_elem_t pivot = NAME##_pick_pivot(src, len);                       \
      size_t n_left = NAME##_part_le(src, len, pivot, dst, src);               \
      size_t n_right = len - n_left;                                           \
      if (n_left == 0u) {                                                      \
        memcpy(dst, src, len * sizeof(NAME##_elem_t));                         \
        NAME##_mergesort(dst, len, src);                                       \
        return;                                                                \
      }                                                                        \
      if (n_right == 0u || n_left < (len >> 3) || n_right < (len >> 3)) {      \
        size_t n_lt = NAME##_part_lt(dst, n_left, pivot, dst, src + n_right);  \
        size_t n_eq = n_left - n_lt;                                           \
        if (n_eq > 0u)                                                         \
          memcpy(dst + n_lt, src + n_right, n_eq * sizeof(NAME##_elem_t));     \
        depth--;                                                               \
        if (n_lt <= n_right) {                                                 \
          if (n_lt > 1u) NAME##_fluxsort(dst, n_lt, src + n_right, depth);     \
          dst += n_left;                                                       \
          len = n_right;                                                       \
        } else {                                                               \
          if (n_right > 0u) NAME##_fluxsort_to(src, n_right, dst + n_left, depth); \
          NAME##_fluxsort(dst, n_lt, src, depth);                              \
          return;                                                              \
        }                                                                      \
        continue;                                                              \
      }                                                                        \
      depth--;                                                                 \
      if (n_left <= n_right) {                                                 \
        NAME##_fluxsort(dst, n_left, src + n_right, depth);                    \
        dst += n_left;                                                         \
        len = n_right;                                                         \
      } else {                                                                 \
        NAME##_fluxsort_to(src, n_right, dst + n_left, depth);                 \
        NAME##_fluxsort(dst, n_left, src, depth);                              \
        return;                                                                \
      }                                                                        \
    }                                                                          \
    if (len > 0u) memcpy(dst, src, len * sizeof(NAME##_elem_t));               \
    if (len <= 5u) NAME##_sort_small5(dst, len);                               \
    else NAME##_insertion_sort(dst, len);                                      \
  }                                                                            \
                                                                               \
  static void NAME##_fluxsort(NAME##_elem_t *arr, size_t len,                  \
                              NAME##_elem_t *buf, unsigned depth) {            \
    while (len > 24u) {                                                        \
      if (!buf || depth == 0u) {                                               \
        NAME##_mergesort(arr, len, buf);                                       \
        return;                                                                \
      }                                                                        \
      NAME##_elem_t pivot = NAME##_pick_pivot(arr, len);                       \
      size_t n_left = NAME##_part_le(arr, len, pivot, arr, buf);               \
      size_t n_right = len - n_left;                                           \
      if (n_left == 0u) {                                                      \
        memcpy(arr, buf, len * sizeof(NAME##_elem_t));                         \
        NAME##_mergesort(arr, len, buf);                                       \
        return;                                                                \
      }                                                                        \
      if (n_right == 0u || n_left < (len >> 3) || n_right < (len >> 3)) {      \
        size_t n_lt = NAME##_part_lt(arr, n_left, pivot, arr, buf + n_right);  \
        size_t n_eq = n_left - n_lt;                                           \
        if (n_eq > 0u)                                                         \
          memcpy(arr + n_lt, buf + n_right, n_eq * sizeof(NAME##_elem_t));     \
        depth--;                                                               \
        if (n_lt <= n_right) {                                                 \
          if (n_lt > 1u) NAME##_fluxsort(arr, n_lt, buf + n_right, depth);     \
          if (n_right > 0u) NAME##_fluxsort_to(buf, n_right, arr + n_left, depth); \
          return;                                                              \
        } else {                                                               \
          if (n_right > 0u) NAME##_fluxsort_to(buf, n_right, arr + n_left, depth); \
          len = n_lt;                                                          \
        }                                                                      \
        continue;                                                              \
      }                                                                        \
      depth--;                                                                 \
      if (n_left <= n_right) {                                                 \
        NAME##_fluxsort(arr, n_left, buf + n_right, depth);                    \
        NAME##_fluxsort_to(buf, n_right, arr + n_left, depth);                 \
        return;                                                                \
      } else {                                                                 \
        NAME##_fluxsort_to(buf, n_right, arr + n_left, depth);                 \
        len = n_left;                                                          \
      }                                                                        \
    }                                                                          \
    if (len <= 5u) NAME##_sort_small5(arr, len);                               \
    else NAME##_insertion_sort(arr, len);                                      \
  }                                                                            \
                                                                               \
  static inline int NAME##_probe8(const NAME##_elem_t *p) {                    \
    unsigned inv =                                                             \
        (unsigned)((LESS(p[1], p[0])) != 0) +                                  \
        (unsigned)((LESS(p[2], p[1])) != 0) +                                  \
        (unsigned)((LESS(p[3], p[2])) != 0) +                                  \
        (unsigned)((LESS(p[4], p[3])) != 0) +                                  \
        (unsigned)((LESS(p[5], p[4])) != 0) +                                  \
        (unsigned)((LESS(p[6], p[5])) != 0) +                                  \
        (unsigned)((LESS(p[7], p[6])) != 0);                                   \
    if (inv == 0u) return 1;                                                   \
    if (inv == 7u) return -1;                                                  \
    return 0;                                                                  \
  }                                                                            \
                                                                               \
  static void NAME(NAME##_elem_t *arr, size_t n) {                             \
    if (!arr || n <= 1u) return;                                               \
    if (n <= 5u) { NAME##_sort_small5(arr, n); return; }                       \
    if (n <= 24u) { NAME##_insertion_sort(arr, n); return; }                   \
                                                                               \
    struct { size_t start, len; unsigned power; } runs[66];                    \
    unsigned top = 0u;                                                         \
    NAME##_elem_t stack_buf[NAME##_stack_cap];                                 \
    NAME##_elem_t *scratch = NULL;                                             \
    int scratch_ready = 0;                                                     \
    int heap_scratch = 0;                                                      \
                                                                               \
    size_t pos = 0u, uns_start = 0u;                                           \
    int have_uns = 0;                                                          \
    unsigned max_depth = air_sort_log2_size(n) * 2u + 2u;                        \
                                                                               \
    while (pos < n) {                                                          \
      size_t run_start = pos, end;                                             \
      if (have_uns) {                                                          \
        int dir = 0;                                                           \
        while (pos + 8u <= n) {                                                \
          dir = NAME##_probe8(arr + pos);                                      \
          if (dir != 0) break;                                                 \
          pos += 8u;                                                           \
        }                                                                      \
        if (dir == 0) { pos = n; break; }                                      \
        run_start = pos;                                                       \
        end = pos + 8u;                                                        \
        if (dir < 0) {                                                         \
          while (run_start > uns_start &&                                      \
                 (LESS(arr[run_start], arr[run_start - 1u])))                  \
            run_start--;                                                       \
          while (end < n && (LESS(arr[end], arr[end - 1u]))) end++;            \
          if (end - run_start < 16u) { pos = end; continue; }                  \
          NAME##_reverse(arr + run_start, end - run_start);                    \
        } else {                                                               \
          while (run_start > uns_start &&                                      \
                 !(LESS(arr[run_start], arr[run_start - 1u])))                 \
            run_start--;                                                       \
          while (end < n && !(LESS(arr[end], arr[end - 1u]))) end++;           \
          if (end - run_start < 16u) { pos = end; continue; }                  \
        }                                                                      \
      } else {                                                                 \
        end = pos + 1u;                                                        \
        if (end < n) {                                                         \
          if (LESS(arr[end], arr[pos])) {                                      \
            end++;                                                             \
            while (end < n && (LESS(arr[end], arr[end - 1u]))) end++;          \
            if (pos == 0u && end == n) { NAME##_reverse(arr, n); return; }     \
            if (end - pos >= 16u) {                                            \
              NAME##_reverse(arr + pos, end - pos);                            \
            } else {                                                           \
              uns_start = pos; have_uns = 1; pos = end; continue;              \
            }                                                                  \
          } else {                                                             \
            end++;                                                             \
            while (end < n && !(LESS(arr[end], arr[end - 1u]))) end++;         \
            if (pos == 0u && end == n) return;                                 \
            if (end - pos < 16u) {                                             \
              uns_start = pos; have_uns = 1; pos = end; continue;              \
            }                                                                  \
          }                                                                    \
        } else {                                                               \
          uns_start = pos; have_uns = 1; pos = end; break;                     \
        }                                                                      \
      }                                                                        \
                                                                               \
      size_t run_len = end - run_start;                                        \
      if (!scratch_ready) {                                                    \
        scratch_ready = 1;                                                     \
        if (n <= (size_t)NAME##_stack_cap) {                                   \
          scratch = stack_buf;                                                 \
        } else if (n <= SIZE_MAX / sizeof(NAME##_elem_t)) {                    \
          scratch = (NAME##_elem_t *)malloc(n * sizeof(NAME##_elem_t));        \
          heap_scratch = (scratch != NULL);                                    \
        }                                                                      \
      }                                                                        \
                                                                               \
      if (have_uns) {                                                          \
        size_t ulen = run_start - uns_start;                                   \
        have_uns = 0;                                                          \
        if (ulen > 0u) {                                                       \
          NAME##_fluxsort(arr + uns_start, ulen, scratch, max_depth);          \
          if (top == 0u) {                                                     \
            runs[top].start = uns_start;                                       \
            runs[top].len = ulen;                                              \
            runs[top].power = 0u;                                              \
            top++;                                                             \
          } else {                                                             \
            unsigned p = air_sort_node_power(n, runs[top - 1u].start,       \
                                                runs[top - 1u].len, ulen);     \
            while (top > 1u && (runs[top - 1u].power >= p || top >= 65u)) {    \
              NAME##_merge(arr + runs[top - 2u].start, runs[top - 2u].len,     \
                           runs[top - 1u].len, scratch);                       \
              runs[top - 2u].len += runs[top - 1u].len;                        \
              top--;                                                           \
            }                                                                  \
            runs[top].start = uns_start;                                       \
            runs[top].len = ulen;                                              \
            runs[top].power = p;                                               \
            top++;                                                             \
          }                                                                    \
        }                                                                      \
      }                                                                        \
                                                                               \
      if (top == 0u) {                                                         \
        runs[top].start = run_start;                                           \
        runs[top].len = run_len;                                               \
        runs[top].power = 0u;                                                  \
        top++;                                                                 \
      } else {                                                                 \
        unsigned p = air_sort_node_power(n, runs[top - 1u].start,           \
                                            runs[top - 1u].len, run_len);      \
        while (top > 1u && (runs[top - 1u].power >= p || top >= 65u)) {        \
          NAME##_merge(arr + runs[top - 2u].start, runs[top - 2u].len,         \
                       runs[top - 1u].len, scratch);                           \
          runs[top - 2u].len += runs[top - 1u].len;                            \
          top--;                                                               \
        }                                                                      \
        runs[top].start = run_start;                                           \
        runs[top].len = run_len;                                               \
        runs[top].power = p;                                                   \
        top++;                                                                 \
      }                                                                        \
      pos = end;                                                               \
    }                                                                          \
                                                                               \
    if (have_uns) {                                                            \
      if (!scratch_ready) {                                                    \
        scratch_ready = 1;                                                     \
        if (n <= (size_t)NAME##_stack_cap) {                                   \
          scratch = stack_buf;                                                 \
        } else if (n <= SIZE_MAX / sizeof(NAME##_elem_t)) {                    \
          scratch = (NAME##_elem_t *)malloc(n * sizeof(NAME##_elem_t));        \
          heap_scratch = (scratch != NULL);                                    \
        }                                                                      \
      }                                                                        \
      size_t ulen = n - uns_start;                                             \
      NAME##_fluxsort(arr + uns_start, ulen, scratch, max_depth);              \
      if (top == 0u) {                                                         \
        runs[top].start = uns_start;                                           \
        runs[top].len = ulen;                                                  \
        runs[top].power = 0u;                                                  \
        top++;                                                                 \
      } else {                                                                 \
        unsigned p = air_sort_node_power(n, runs[top - 1u].start,           \
                                            runs[top - 1u].len, ulen);         \
        while (top > 1u && (runs[top - 1u].power >= p || top >= 65u)) {        \
          NAME##_merge(arr + runs[top - 2u].start, runs[top - 2u].len,         \
                       runs[top - 1u].len, scratch);                           \
          runs[top - 2u].len += runs[top - 1u].len;                            \
          top--;                                                               \
        }                                                                      \
        runs[top].start = uns_start;                                           \
        runs[top].len = ulen;                                                  \
        runs[top].power = p;                                                   \
        top++;                                                                 \
      }                                                                        \
    }                                                                          \
                                                                               \
    while (top > 1u) {                                                         \
      NAME##_merge(arr + runs[top - 2u].start, runs[top - 2u].len,             \
                   runs[top - 1u].len, scratch);                               \
      runs[top - 2u].len += runs[top - 1u].len;                                \
      top--;                                                                   \
    }                                                                          \
    if (heap_scratch) free(scratch);                                           \
  }

/* Adapter for qsort-style 3-way comparators: int cmp(const void *, const void *). */
#define AIR_DEFINE_SORT_CMP(NAME, T, CMP3)                                  \
  static inline int NAME##_cmp3_less(T a, T b) {                               \
    return (CMP3)(&a, &b) < 0;                                                 \
  }                                                                            \
  AIR_DEFINE_SORT(NAME, T, NAME##_cmp3_less)


/* IBM Z (s390x z15–z17) Hardware Enhanced-Sort Facility (SORTL 0xB938, STFLE bit 150)
 * 8-byte integer key accelerators. */
#if defined(__s390x__)
static inline int air_s390x_has_sortl(void) {
  static int cached = -1;
  int c = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
  if (__builtin_expect(c >= 0, 1)) return c;
  c = 0;
  uint64_t fac[4] = {0, 0, 0, 0};
  register unsigned long r0 __asm__("r0") = 3;
  __asm__ volatile(".insn s,0xb2b00000,%0" : "=Q"(fac), "+d"(r0) : : "cc", "memory");
  /* Require both STFLE bit 150 (SORTL) and z15+/z17 real silicon (MI4 bit 84
   * or NNPA bit 165) so QEMU TCG -cpu max never faults on unimplemented 0xB938. */
  if (((fac[2] >> (63 - (150 - 128))) & 1ULL) != 0 &&
      (((fac[1] >> (63 - (84 - 64))) & 1ULL) != 0 ||
       ((fac[2] >> (63 - (165 - 128))) & 1ULL) != 0))
    c = 1;
  __atomic_store_n(&cached, c, __ATOMIC_RELEASE);
  return c;
}

static inline int air_s390x_sortl_u64(uint64_t *arr, size_t n) {
  if (n < 256u || !air_s390x_has_sortl()) return 0;
  uint64_t *tmp = (uint64_t *)malloc(n * sizeof(uint64_t));
  if (!tmp) return 0;
  struct __attribute__((aligned(16))) {
    uint64_t pad0[2];
    uint64_t key_off;
    uint64_t key_len;
    uint64_t rec_len;
    uint64_t pad1[27];
  } pb;
  memset(&pb, 0, sizeof pb);
  pb.key_off = 0;
  pb.key_len = 8;
  pb.rec_len = 8;
  register unsigned long r0 __asm__("r0") = 0x21UL; /* FLR ascending */
  register void *r1 __asm__("r1") = &pb;
  register unsigned long r2 __asm__("r2") = (unsigned long)(uintptr_t)tmp;
  register unsigned long r3 __asm__("r3") = (unsigned long)(n * 8u);
  register unsigned long r4 __asm__("r4") = (unsigned long)(uintptr_t)arr;
  register unsigned long r5 __asm__("r5") = (unsigned long)(n * 8u);
  unsigned cc = 0;
  __asm__ volatile(
      "0: .insn rre,0xb9380000,%[dst],%[src]\n"
      "   jo 0b\n"
      "   ipm %[cc]\n"
      "   srl %[cc],28\n"
      : [dst] "+d"(r2), "+d"(r3), [src] "+d"(r4), "+d"(r5), [cc] "=d"(cc)
      : "d"(r0), "d"(r1)
      : "cc", "memory");
  if (cc == 0u) memcpy(arr, tmp, n * sizeof(uint64_t));
  free(tmp);
  return cc == 0u;
}
#endif

static inline int air_sort_u64_less(uint64_t a, uint64_t b) { return a < b; }
static inline int air_sort_i64_less(int64_t a, int64_t b) { return a < b; }
AIR_DEFINE_SORT(air_sort_u64_sw, uint64_t, air_sort_u64_less)
AIR_DEFINE_SORT(air_sort_i64_sw, int64_t, air_sort_i64_less)

static inline void air_sort_u64(uint64_t *arr, size_t n) {
#if defined(__s390x__)
  if (air_s390x_sortl_u64(arr, n)) return;
#endif
  air_sort_u64_sw(arr, n);
}

static inline void air_sort_i64(int64_t *arr, size_t n) {
#if defined(__s390x__)
  if (n >= 256u && air_s390x_has_sortl()) {
    uint64_t *u = (uint64_t *)arr;
    for (size_t i = 0; i < n; i++) u[i] ^= UINT64_C(0x8000000000000000);
    int ok = air_s390x_sortl_u64(u, n);
    for (size_t i = 0; i < n; i++) u[i] ^= UINT64_C(0x8000000000000000);
    if (ok) return;
  }
#endif
  air_sort_i64_sw(arr, n);
}

#endif /* AIR_SORT_H */
