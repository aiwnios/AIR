/* Time complete SQLite delta creation and verified application. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int encode_delta(const char *, unsigned, const char *, unsigned, char *);
int apply_delta(const char *, int, const char *, int, char *);

enum { N = 256 * 1024 + 12 };
static char src[N], dst[N], delta[N + 128], out[N + 1];

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    if (argc != 3) return 1;
    int n = atoi(argv[1]) ? N : 0;
    int repeats = atoi(argv[2]);
    unsigned state = 17;
    for (int i = 0; i < N; ++i) {
        state = state * 1664525u + 1013904223u;
        src[i] = dst[i] = (char)(state >> 25);
    }
    memset(dst + N / 3, 42, 256);
    int len = 0;
    double start = now();
    for (int i = 0; i < repeats; ++i) {
        dst[N / 2] ^= 1;
        len = encode_delta(src, n, dst, N, delta);
        if (len <= 0 || len > (int)sizeof(delta) ||
            apply_delta(src, n, delta, len, out) != N || memcmp(dst, out, N)) return 2;
    }
    fprintf(stderr, "BENCH %.9f\n", now() - start);
    unsigned digest = 0;
    for (int i = 0; i < len; ++i) digest = 33 * digest + (unsigned char)delta[i];
    printf("%d %08x\n", len, digest);
    /* A corrupted checksum must fail even when the data is reconstructed. */
    delta[len - 2] = delta[len - 2] == '0' ? '1' : '0';
    return apply_delta(src, n, delta, len, out) != -1;
}
