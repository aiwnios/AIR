/* Fixed GCC harness for paired project-library measurements. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}

static uint64_t digest = 14695981039346656037ULL;
static void record(const unsigned char *p, size_t n) {
  while (n--) digest = (digest ^ *p++) * 1099511628211ULL;
}

#ifdef B_LIBDEFLATE
#include "libdeflate.h"
#include <zlib.h>

/* Exercise the minimum-match heuristic on many independent short blocks,
 * then on a long stream. Check the raw DEFLATE streams outside the timer. */
static double measure(int loops) {
  static unsigned char data[1 << 20], out[2 << 20], check[1 << 20];
  unsigned r = 123;
  for (unsigned i = 0; i < sizeof data; ++i) {
    r = r * 1664525u + 1013904223u;
    data[i] = i % 127 < 100 ? (i / 11) % (9 + i / 16384) : r >> 24;
  }
  double elapsed = 0;
  struct libdeflate_compressor *c = libdeflate_alloc_compressor(6);
  if (!c) abort();
  for (unsigned j = 0; j < 65; ++j) {
    unsigned n = j == 64 ? sizeof data : 512 + 57 * j;
    const unsigned char *src = data + (j == 64 ? 0 : j * 16384);
    unsigned count = j == 64 ? loops / 16 + 1 : loops;
    size_t size = 0;
    double start = now();
    for (unsigned i = 0; i < count; ++i) {
      size = libdeflate_deflate_compress(c, src, n, out, sizeof out);
      if (!size) abort();
    }
    elapsed += now() - start;
    z_stream z = {0};
    z.next_in = out;
    z.avail_in = size;
    z.next_out = check;
    z.avail_out = sizeof check;
    if (inflateInit2(&z, -15) != Z_OK || inflate(&z, Z_FINISH) != Z_STREAM_END ||
        z.total_out != n || z.total_in != size || inflateEnd(&z) != Z_OK || memcmp(src, check, n))
      abort();
    record(out, size);
  }
  libdeflate_free_compressor(c);
  return elapsed;
}
#else
#include "stb_truetype.h"

/* Closed contours with variable winding counts on both sides of the
 * vector guard. Axis-aligned rectangles have exact byte coverage. */
static double measure(int loops) {
  static unsigned char pixels[128 * 128];
  stbtt__bitmap bitmap = {128, 128, 128, pixels};
  stbtt_vertex v[5 * 256] = {0};
  for (int i = 0; i < 256; ++i) {
    for (int j = 0; j < 5; ++j) {
      stbtt_vertex *q = &v[5 * i + j];
      q->type = j == 0 ? STBTT_vmove : STBTT_vline;
      q->x = (i % 16) * 8 + (j == 1 || j == 2 ? 6 : 1);
      q->y = (i / 16) * 8 + (j == 2 || j == 3 ? 6 : 1);
    }
  }
  double elapsed = 0;
  int counts[] = {1, 15, 16, 31, 32, 33, 79, 128, 255, 256};
  for (unsigned k = 0; k < sizeof counts / sizeof *counts; ++k) {
    int n = counts[k];
    double start = now();
    for (int i = 0; i < loops; ++i)
      stbtt_Rasterize(&bitmap, 0.35f, v, 5 * n, 1, 1, 0, 0, 0, 0, 0, NULL);
    elapsed += now() - start;
    for (int y = 0; y < 128; ++y)
      for (int x = 0; x < 128; ++x) {
        int inside = (y / 8 * 16 + x / 8 < n && x % 8 >= 1 && x % 8 < 6 &&
                      y % 8 >= 1 && y % 8 < 6);
        if (pixels[y * 128 + x] != (inside ? 255 : 0)) abort();
      }
    record(pixels, sizeof pixels);
  }
  return elapsed;
}
#endif

int main(int argc, char **argv) {
  if (argc != 2 || atoi(argv[1]) <= 0) return 1;
  double elapsed = measure(atoi(argv[1]));
  fprintf(stderr, "BENCH %.9f\n", elapsed);
  printf("%016llx\n", (unsigned long long)digest);
  return 0;
}
