/* Linux-only standalone check of the actual short-identifier equality helper.
 * From the repository root, no system AIR install needed:
 * cc -O3 -ffunction-sections -fdata-sections -Wl,--gc-sections -Iinclude \
 *    bench/projects/c23_frontend/identifier_guard.c -o /tmp/air-id-guard
 * /tmp/air-id-guard
 */
#define _GNU_SOURCE 1
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
#include "../../../c23/frontend/lex.c"

static char *guarded_page(size_t size) {
  char *base = mmap(NULL, 3 * size, PROT_NONE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (base == MAP_FAILED ||
      mprotect(base + size, size, PROT_READ | PROT_WRITE) != 0)
    return NULL;
  return base + size;
}

int main(void) {
  long page = sysconf(_SC_PAGESIZE);
  if (page < 256) return 2;
  char *a = guarded_page((size_t)page), *b = guarded_page((size_t)page);
  if (!a || !b) return 2;
  size_t checks = 0;
  /* Put each operand at each end independently: a comparison reading even
   * one byte before the start or after the end must fault on some run. */
  for (size_t n = 2; n <= 256; ++n) {
    for (unsigned end = 0; end < 4; ++end) {
      char *x = end & 1 ? a : a + page - n;
      char *y = end & 2 ? b : b + page - n;
      for (size_t i = 0; i < n; ++i) x[i] = y[i] = (char)(31 + i * 71);
      if (!lex_equal_id(x, y, n)) return 3;
      ++checks;
      for (size_t i = 0; i < n; ++i) {
        y[i] ^= 31;
        if (lex_equal_id(x, y, n)) return 4;
        ++checks;
        y[i] ^= 31;
      }
    }
  }
  printf("%zu guard-page equality and mismatch cases passed\n", checks);
  return 0;
}
