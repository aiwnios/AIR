/* Compile the complete pinned tool, exposing its file-local delta encoder. */
#define main sqldiff_main
#include "tool/sqldiff.c"
#undef main

int encode_delta(const char *src, unsigned n, const char *dst, unsigned m, char *delta) {
    return rbuDeltaCreate(src, n, dst, m, delta);
}
