#ifndef __AIR_MM_MALLOC_H
#define __AIR_MM_MALLOC_H
/* Match the target's allocation family: Windows aligned pointers must be
 * released by _aligned_free. No external intrinsic header is required. */
#ifdef _WIN32
extern void *_aligned_malloc(__SIZE_TYPE__, __SIZE_TYPE__);
extern void _aligned_free(void *);
static __inline__ void *_mm_malloc(__SIZE_TYPE__ n, __SIZE_TYPE__ align) {
  return _aligned_malloc(n, align);
}
static __inline__ void _mm_free(void *p) { _aligned_free(p); }
#else
extern int posix_memalign(void **, __SIZE_TYPE__, __SIZE_TYPE__);
extern void *malloc(__SIZE_TYPE__);
extern void free(void *);
static __inline__ void *_mm_malloc(__SIZE_TYPE__ n, __SIZE_TYPE__ align) {
  if (align == 1) return malloc(n);
  if (!align || (align & (align-1))) return (void *)0;
  if (align < sizeof(void *)) align = sizeof(void *);
  void *p;
  return posix_memalign(&p, align, n) == 0 ? p : (void *)0;
}
static __inline__ void _mm_free(void *p) { free(p); }
#endif
#endif
