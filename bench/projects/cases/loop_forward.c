#include <stdio.h>
#include <string.h>
#include <time.h>

/* Match the pinned puff.c helper exposed with objcopy. */
struct huffman {
  short *count, *symbol;
};
extern int construct(struct huffman *, const short *, int);
extern int puff(unsigned char *, unsigned long *, const unsigned char *, unsigned long *);
int main(int argc, char **argv) {
  if (argc != 2)
    return 1;
  unsigned char in[8192], out[16384];
  unsigned long n = fread(in, 1, sizeof in, stdin), sz;
  unsigned sum = 0;
  short c[16], s[288] = {0}, len[288] = {0};
  struct huffman h = {c, s};
  int count = 0;
  if (!strcmp(argv[1], "19")) {
    /* Read the code-length alphabet from the dynamic DEFLATE block. */
    static const unsigned order[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    if (n < 11 || ((in[0] >> 1) & 3) != 2)
      return 1;
    unsigned codes = 4 + (((in[1] >> 5) | (in[2] << 3)) & 15);
    for (unsigned i = 0; i < codes; i++) {
      unsigned bit = 17 + 3 * i;
      unsigned pair = in[bit / 8] | (in[bit / 8 + 1] << 8);
      len[order[i]] = (pair >> (bit % 8)) & 7;
    }
    count = 19;
  } else if (!strcmp(argv[1], "288")) {
    /* Fixed literal/length alphabet. */
    count = 288;
    for (int i = 0; i < count; i++)
      len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
  }
  struct timespec a, b;
  clock_gettime(CLOCK_MONOTONIC, &a);
  if (!strcmp(argv[1], "decode") || !strcmp(argv[1], "short")) {
    unsigned expected = !strcmp(argv[1], "short") ? 48 : 4096;
    for (int i = 0; i < (expected == 48 ? 15000 : 1000); i++) {
      unsigned long input = n;
      sz = sizeof out;
      if (puff(out, &sz, in, &input) || input != n || sz != expected)
        return 2;
      sum = sum * 33 + out[i % sz];
    }
  } else {
    if (!count)
      return 1;
    for (int i = 0; i < (count == 19 ? 200000 : 50000); i++) {
      int r = construct(&h, len, count);
      if (r != 0)
        return 3;
      sum = sum * 33 + s[i % count];
    }
  }
  clock_gettime(CLOCK_MONOTONIC, &b);
  printf("%.9f %u\n", b.tv_sec - a.tv_sec + 1e-9 * (b.tv_nsec - a.tv_nsec), sum);
}
