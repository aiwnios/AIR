#define _GNU_SOURCE
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

void *search_bytes(const void *, int, size_t);
const unsigned char *literal_hit(void), *literal_first(void), *literal_nul(void);
void *literal_miss(void), *literal_empty(void);
int search_effects(const void *, size_t, const void *);
int search_const_zero_effects(const void *);

static void check(int ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "memchr: %s\n", what);
        exit(1);
    }
}

int main(void) {
    long page = sysconf(_SC_PAGESIZE);
    if (page < 64) return 1;
    unsigned char *memory = mmap(0, (size_t)page * 2, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED || mprotect(memory + page, (size_t)page, PROT_NONE))
        return 1;
    unsigned char *end = memory + page;
    unsigned long cases = 0;
    for (size_t n = 1; n <= 64; ++n) {
        unsigned char *p = end - n;
        for (unsigned byte = 0; byte < 256; ++byte) {
            for (size_t j = 0; j < n; ++j) p[j] = (unsigned char)(byte ^ 1);
            check(search_bytes(p, byte + 256, n) == NULL, "no match before guard page");
            ++cases;
            for (size_t j = 0; j < n; ++j) {
                p[j] = p[n - 1] = (unsigned char)byte;
                check(search_bytes(p, (int)byte - 256, n) == p + j, "first matching byte");
                p[j] = (unsigned char)(byte ^ 1);
                ++cases;
            }
        }
        check(search_bytes(p, 0, 0) == NULL, "zero count");
    }
    end[-1] = 't';
    check(search_bytes(end - 1, 't', 32) == end - 1, "early match must not read guard page");
    check(search_effects(end - 1, 1, end - 1), "evaluate every dynamic argument once");
    check(search_effects(end - 1, 0, NULL), "evaluate arguments for dynamic zero count");
    check(search_const_zero_effects(end - 1), "evaluate arguments for literal zero count");
    const unsigned char *hit = literal_hit(), *first = literal_first(), *nul = literal_nul();
    check(hit && hit[0] == 255 && hit[1] == 'b', "fold binary literal");
    check(first && first[0] == 'a' && first[1] == 'b', "fold first match");
    check(nul && *nul == 0, "fold literal terminator");
    check(!literal_miss() && !literal_empty(), "fold no match and zero count");
    check(munmap(memory, (size_t)page * 2) == 0, "munmap");
    printf("memchr: %lu guard-page cases\n", cases);
    return 0;
}
