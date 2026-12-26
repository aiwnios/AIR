/* Checksum verification is an upstream compile-time option. */
#define RBU_ENABLE_DELTA_CKSUM 1
#include "ext/rbu/sqlite3rbu.c"

int apply_delta(const char *src, int n, const char *delta, int len, char *out) {
    return rbuDeltaApply(src, n, delta, len, out);
}
