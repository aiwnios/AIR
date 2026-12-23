/* Probe compiled and executed by the TinyCC built from corpus sources.
 * It only uses scalar C so every corpus compiler can build the compiler
 * that then has to build and run this file. */
#include <stdio.h>
#include <stdint.h>

struct row { uint32_t key; uint16_t weight; };
static struct row rows[64];

static uint64_t mix(uint64_t h, uint64_t v) {
  h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  return h;
}

int main(void) {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (int i = 0; i < 64; ++i) {
    rows[i].key = (uint32_t)(i * 2654435761u);
    rows[i].weight = (uint16_t)(i * 37);
  }
  for (int i = 1; i < 64; ++i) {
    struct row r = rows[i];
    int j = i - 1;
    while (j >= 0 && rows[j].key > r.key) {
      rows[j + 1] = rows[j];
      --j;
    }
    rows[j + 1] = r;
  }
  for (int i = 0; i < 64; ++i) h = mix(h, (uint64_t)rows[i].key * rows[i].weight);
  printf("tcc-probe %016llx\n", (unsigned long long)h);
  return 0;
}
