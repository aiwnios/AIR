/* Standalone, zero-dependency, deterministic, stable SoTA sorting for AIR.
 *
 * Hybrid architecture (Powersort + Driftsort run detection + E2K-prioritized
 * branchless stable Fluxsort):
 *   - N <= 5:  branchless stable odd-even sorting networks (zero branches,
 *              2-wide VLIW-parallelizable, strictly adjacent swaps).
 *   - N <= 24: adaptive stable insertion sort (O(n) on nearly-sorted inputs).
 *   - N > 24:  single-pass natural run detection (ascending & strictly
 *              descending) + Munro & Wild Powersort optimal merge policy
 *              (__builtin_clzll) + branchless stable Fluxsort partitioning for
 *              unsorted regions, with stack scratch buffer (N <= 256 zero
 *              heap allocations), O(n log n) worst-case merge fallback, and
 *              O(1)-space in-place stable merge fallback on OOM.
 *
 * Usage:
 *   AIR_DEFINE_SORT(my_sort, MyType, my_less_expr)
 * defines `static void my_sort(MyType *arr, size_t n)` where `my_less_expr(a, b)`
 * returns non-zero iff `a < b` under a strict weak ordering.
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
 * [s1+n1, s1+n1+n2) inside an array of length n (both runs nonempty,
 * n <= 2^63 so their doubled midpoints fit in uint64_t). */
static inline unsigned air_sort_node_power(size_t n, size_t s1, size_t n1,
                                           size_t n2) {
  uint64_t l = (uint64_t)s1 * 2u + (uint64_t)n1;
  uint64_t r = l + (uint64_t)n1 + (uint64_t)n2;
#if defined(__SIZEOF_INT128__) && (defined(__GNUC__) || defined(__clang__))
  uint64_t a = (uint64_t)((((unsigned __int128)l) << 63) / (unsigned __int128)n);
  uint64_t b = (uint64_t)((((unsigned __int128)r) << 63) / (unsigned __int128)n);
  uint64_t x = a ^ b;
  return x ? (unsigned)__builtin_clzll((unsigned long long)x) + 1u : 64u;
#else
  unsigned power = 0u;
  while (power < 64u) {
    power++;
    /* The next bit of each midpoint / (2*n) splits at n. Compare
     * first, then double the residues (< n) so the shifts cannot wrap. */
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
#endif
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
  /* Branchless stable odd-even sorting networks for N <= 5.                   \
   * Strictly adjacent swaps guarantee 100% stability with zero branches. */   \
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
  static void NAME##_insertion_sort(NAME##_elem_t *arr, size_t n) {            \
    for (size_t i = 1u; i < n; i++) {                                          \
      NAME##_elem_t key = arr[i];                                              \
      if (!(LESS(key, arr[i - 1u]))) continue;                                 \
      if (LESS(key, arr[0])) {                                                 \
        memmove(arr + 1u, arr, i * sizeof(NAME##_elem_t));                     \
        arr[0] = key;                                                          \
        continue;                                                              \
      }                                                                        \
      /* arr[0] <= key guarantees an unguarded inner loop (zero j>0 check). */ \
      size_t j = i;                                                            \
      do {                                                                     \
        arr[j] = arr[j - 1u];                                                  \
        j--;                                                                   \
      } while (LESS(key, arr[j - 1u]));                                        \
      arr[j] = key;                                                            \
    }                                                                          \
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
  /* Stable merge of arr[0..n1) and arr[n1..n1+n2) using scratch buffer        \
   * (or O(1)-space rotation merge if scratch == NULL). Copies shorter half. */\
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
                                                                               \
  /* Guaranteed O(n log n) stable mergesort fallback. */                       \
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
  /* 4-way load-batched branchless partition: loading 4 elements ahead breaks  \
   * store-to-load aliasing when dst_l == src, preserving strict stability. */ \
  static inline size_t NAME##_flux_part_le(const NAME##_elem_t *src,           \
                                           size_t len, NAME##_elem_t pivot,    \
                                           NAME##_elem_t *dst_l,               \
                                           NAME##_elem_t *dst_r) {             \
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
  static inline size_t NAME##_flux_part_lt(const NAME##_elem_t *src,           \
                                           size_t len, NAME##_elem_t pivot,    \
                                           NAME##_elem_t *dst_l,               \
                                           NAME##_elem_t *dst_r) {             \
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
  /* Ping-pong companion: sorts src[0..len) directly into dst[0..len) using    \
   * src[0..len) as scratch, eliminating redundant right-half memcpy traffic. */\
  static void NAME##_fluxsort_to(NAME##_elem_t *src, size_t len,               \
                                 NAME##_elem_t *dst, unsigned depth) {         \
    while (len > 24u) {                                                        \
      if (depth == 0u) {                                                       \
        memcpy(dst, src, len * sizeof(NAME##_elem_t));                         \
        NAME##_mergesort(dst, len, src);                                       \
        return;                                                                \
      }                                                                        \
      NAME##_elem_t pivot = NAME##_pick_pivot(src, len);                       \
      size_t n_left = NAME##_flux_part_le(src, len, pivot, dst, src);          \
      size_t n_right = len - n_left;                                           \
      if (n_left == 0u) {                                                      \
        memcpy(dst, src, len * sizeof(NAME##_elem_t));                         \
        NAME##_mergesort(dst, len, src);                                       \
        return;                                                                \
      }                                                                        \
      if (n_right == 0u || n_left < (len >> 3) || n_right < (len >> 3)) {      \
        size_t n_lt = NAME##_flux_part_lt(dst, n_left, pivot, dst,             \
                                          src + n_right);                      \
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
  /* Branchless stable ping-pong Fluxsort partitioning (E2K VLIW prioritized). \
   * Writes <= pivot in-place into arr and > pivot into buf with zero          \
   * data-dependent branches and zero right-half memcpy between levels.        \
   * Falls back to stable mergesort if depth_limit is exhausted. */            \
  static void NAME##_fluxsort(NAME##_elem_t *arr, size_t len,                  \
                              NAME##_elem_t *buf, unsigned depth) {            \
    while (len > 24u) {                                                        \
      if (!buf || depth == 0u) {                                               \
        NAME##_mergesort(arr, len, buf);                                       \
        return;                                                                \
      }                                                                        \
      NAME##_elem_t pivot = NAME##_pick_pivot(arr, len);                       \
      size_t n_left = NAME##_flux_part_le(arr, len, pivot, arr, buf);          \
      size_t n_right = len - n_left;                                           \
      if (n_left == 0u) {                                                      \
        memcpy(arr, buf, len * sizeof(NAME##_elem_t));                         \
        NAME##_mergesort(arr, len, buf);                                       \
        return;                                                                \
      }                                                                        \
      if (n_right == 0u || n_left < (len >> 3) || n_right < (len >> 3)) {      \
        /* Peel elements equal to pivot out of the left partition using a      \
         * second branchless strict-< pass (O(n) on all-equal/few-unique). */  \
        size_t n_lt = NAME##_flux_part_lt(arr, n_left, pivot, arr,             \
                                          buf + n_right);                      \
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
  static void NAME(NAME##_elem_t *arr, size_t n) {                             \
    if (!arr || n <= 1u) return;                                               \
    if (n <= 5u) { NAME##_sort_small5(arr, n); return; }                       \
    if (n <= 24u) { NAME##_insertion_sort(arr, n); return; }                   \
                                                                               \
    /* Adaptive single-pass natural run detection + Powersort merge tree       \
     * + branchless Fluxsort for unsorted segments. */                         \
    struct { size_t start, len; unsigned power; } runs[66];                    \
    unsigned top = 0u;                                                         \
    NAME##_elem_t stack_buf[256];                                              \
    NAME##_elem_t *scratch = NULL;                                             \
    int scratch_ready = 0;                                                     \
    int heap_scratch = 0;                                                      \
                                                                               \
    size_t pos = 0u;                                                           \
    size_t uns_start = 0u;                                                     \
    int have_uns = 0;                                                          \
    unsigned max_depth = air_sort_log2_size(n) * 2u + 2u;                      \
                                                                               \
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
      /* Already sorted or strictly reverse-sorted: O(n), zero allocations. */ \
      if (pos == 0u && end == n) return;                                       \
                                                                               \
      size_t run_len = end - pos;                                              \
      if (run_len < 16u && (end < n || have_uns)) {                            \
        if (!have_uns) { uns_start = pos; have_uns = 1; }                      \
        pos = end;                                                             \
        continue;                                                              \
      }                                                                        \
                                                                               \
      if (!scratch_ready) {                                                    \
        scratch_ready = 1;                                                     \
        if (n <= 256u) {                                                       \
          scratch = stack_buf;                                                 \
        } else if (n <= SIZE_MAX / sizeof(NAME##_elem_t)) {                    \
          scratch = (NAME##_elem_t *)malloc(n * sizeof(NAME##_elem_t));        \
          heap_scratch = (scratch != NULL);                                    \
        }                                                                      \
      }                                                                        \
                                                                               \
      /* Flush any preceding unsorted region via branchless Fluxsort. */       \
      if (have_uns) {                                                          \
        size_t ulen = pos - uns_start;                                         \
        NAME##_fluxsort(arr + uns_start, ulen, scratch, max_depth);            \
        have_uns = 0;                                                          \
        if (top == 0u) {                                                       \
          runs[top].start = uns_start;                                         \
          runs[top].len = ulen;                                                \
          runs[top].power = 0u;                                                \
          top++;                                                               \
        } else {                                                               \
          unsigned p = air_sort_node_power(n, runs[top - 1u].start,            \
                                           runs[top - 1u].len, ulen);          \
          while (top > 1u && (runs[top - 1u].power >= p || top >= 65u)) {      \
            NAME##_merge(arr + runs[top - 2u].start, runs[top - 2u].len,       \
                         runs[top - 1u].len, scratch);                         \
            runs[top - 2u].len += runs[top - 1u].len;                          \
            top--;                                                             \
          }                                                                    \
          runs[top].start = uns_start;                                         \
          runs[top].len = ulen;                                                \
          runs[top].power = p;                                                 \
          top++;                                                               \
        }                                                                      \
      }                                                                        \
                                                                               \
      if (top == 0u) {                                                         \
        runs[top].start = pos;                                                 \
        runs[top].len = run_len;                                               \
        runs[top].power = 0u;                                                  \
        top++;                                                                 \
      } else {                                                                 \
        unsigned p = air_sort_node_power(n, runs[top - 1u].start,              \
                                         runs[top - 1u].len, run_len);         \
        while (top > 1u && (runs[top - 1u].power >= p || top >= 65u)) {        \
          NAME##_merge(arr + runs[top - 2u].start, runs[top - 2u].len,         \
                       runs[top - 1u].len, scratch);                           \
          runs[top - 2u].len += runs[top - 1u].len;                            \
          top--;                                                               \
        }                                                                      \
        runs[top].start = pos;                                                 \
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
        if (n <= 256u) {                                                       \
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
        unsigned p = air_sort_node_power(n, runs[top - 1u].start,              \
                                         runs[top - 1u].len, ulen);            \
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

#endif /* AIR_SORT_H */
