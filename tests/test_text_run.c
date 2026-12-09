#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#if defined(__x86_64__)
/* Keep the two call sites separate: GCC can merge casts of the same
 * pointer in a conditional and emit only one calling convention. */
static __attribute__((noinline)) int64_t call_win64(void *p, int64_t i) {
  int64_t (__attribute__((ms_abi)) *fn)(int64_t) = p;
  return fn(i);
}
#endif

/* Execute only our own fixture. airc itself never executes its output. */
int main(int argc, char **argv) {
  assert(argc == 3);
  FILE *f = fopen(argv[1],"rb");
  assert(f);
  void *p = mmap(NULL,4096,PROT_READ | PROT_WRITE,MAP_PRIVATE | MAP_ANONYMOUS,-1,0);
  assert(p != MAP_FAILED);
  size_t len = fread(p,1,4096,f);
  assert(!ferror(f) && len && len < 4096);
  fclose(f);
  __builtin___clear_cache(p,(char *)p + len);
  assert(mprotect(p,4096,PROT_READ | PROT_EXEC) == 0);
  int64_t (*fn)(int64_t) = p;
  for (int64_t i=-8;i<128;i++) {
    int64_t result;
#if defined(__x86_64__)
    if (!strcmp(argv[2],"x64-win64")) {
      result = call_win64(p,i);
    } else
#endif
      result = fn(i);
    assert(result == (i > 0 ? i * (i+1) / 2 : 0));
  }
  assert(munmap(p,4096) == 0);
  return 0;
}
