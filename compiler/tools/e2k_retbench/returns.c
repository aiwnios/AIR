/* Pair with returns.S. Default mode is correctness-only (including under
 * QEMU); pass --measure only on real, CPU-pinned e2k hardware. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t Probe(uint64_t depth, uint64_t repetitions, uint64_t *stack_end,
                       uint64_t seed, uint64_t *results);
extern Probe rb_frame, rb_frame_ct, rb_link, rb_link_ct, rb_reg2, rb_reg4;
extern Probe rb_reg2_ct, rb_reg4_ct, rb_pipe2, rb_pipe4, rb_pipe4_ct;
extern Probe rb_delay, rb_delay_ct, rb_bypass, rb_bypass_ct;
extern Probe rb_cache2, rb_cache4, rb_cache4_ct;
#ifdef AIR_E2K_RET_QP
extern Probe rb_qp2, rb_qp2_ct;
#endif

typedef struct {
  const char *name;
  Probe *call;
  unsigned capacity, limit, lanes, frame_words;
} Variant;

enum { DEPTH = 128, TOP = 2 * DEPTH + 2, SAMPLES = 9 };
static const Variant variants[] = {
  {"frame",     rb_frame,     0,DEPTH,0,2},
  {"frame-ct",  rb_frame_ct,  0,DEPTH,0,2},
  {"link",      rb_link,      0,DEPTH,0,1},
  {"link-ct",   rb_link_ct,   0,DEPTH,0,1},
  {"reg2",      rb_reg2,      2,    2,2,0},
  {"reg4",      rb_reg4,      4,    4,4,0},
  {"cache2",    rb_cache2,    2,DEPTH,2,1},
  {"cache4",    rb_cache4,    4,DEPTH,4,1},
  {"cache4-ct", rb_cache4_ct, 4,DEPTH,4,1},
#ifdef AIR_E2K_RET_QP
  {"qp2",       rb_qp2,       2,DEPTH,1,1},
  {"qp2-ct",    rb_qp2_ct,    2,DEPTH,1,1},
#endif
  {"reg2-ct",   rb_reg2_ct,   2,    2,2,0},
  {"reg4-ct",   rb_reg4_ct,   4,    4,4,0},
  {"pipe2",     rb_pipe2,     2,DEPTH,2,1},
  {"pipe4",     rb_pipe4,     4,DEPTH,4,1},
  {"pipe4-ct",  rb_pipe4_ct,  4,DEPTH,4,1},
  {"delay",     rb_delay,     0,DEPTH,1,1},
  {"delay-ct",  rb_delay_ct,  0,DEPTH,1,1},
  {"bypass",    rb_bypass,    0,DEPTH,2,2},
  {"bypass-ct", rb_bypass_ct, 0,DEPTH,2,2},
};
#define LEN(x) (sizeof(x) / sizeof((x)[0]))
static _Alignas(64) uint64_t area[TOP + 2];
static unsigned checks;

static uint64_t reference(unsigned depth, unsigned repeats, uint64_t hash) {
  while (repeats--) {
    hash++;
    for (unsigned j = depth; j; --j)
      hash = ((hash << 7) | (hash >> 57)) ^ (j & 1 ? 3 : 5);
  }
  return hash;
}

static unsigned stack_words(const Variant *v, unsigned depth) {
  return depth > v->capacity ? (depth - v->capacity) * v->frame_words : 0;
}

static uint64_t run(const Variant *v, unsigned depth, unsigned repeats) {
  uint64_t result[4] = {0};
  uint64_t init = UINT64_C(0xe4c3a781fe50279d) ^ ((uint64_t)depth << 48) ^ repeats;
  uint64_t mark = UINT64_C(0xcacacacacacacacd);
  for (unsigned i = 0; i < LEN(area); i++) area[i] = mark;
  uintptr_t end = (uintptr_t)(area + TOP);
  uint64_t got = v->call(depth,repeats,area + TOP,init,result);
  uint64_t expected = reference(depth,repeats,init);
  if (got != expected || result[1] || result[2] != end || result[3] != end) {
    fprintf(stderr,"%s depth=%u repeats=%u: expected=%016" PRIx64 " got=%016" PRIx64
            " depth_out=%" PRIu64 " sp_ok=%d fp_ok=%d\n",v->name,depth,repeats,
            expected,got,result[1],result[2] == end,result[3] == end);
    exit(1);
  }
  /* Validate the actual memory high-water mark, not only the hash.
   * Valid return PCs and caller frame addresses are 8-byte aligned. */
  unsigned first = TOP - stack_words(v,depth);
  for (unsigned i = 0; i < LEN(area); i++) {
    int touched = i >= first && i < TOP;
    if (touched ? (!area[i] || (area[i] & 7)) : (area[i] != mark)) {
      fprintf(stderr,"%s depth=%u: invalid stack word at index %u\n",v->name,depth,i);
      exit(1);
    }
  }
  checks++;
  return result[0];
}

static void measure(const Variant *v, unsigned depth) {
  enum { SHORT = 1024, LONG = 2048 };
  uint64_t dt[SAMPLES];
  run(v,depth,64);
  for (unsigned i = 0; i < SAMPLES; i++) {
    uint64_t a = run(v,depth,SHORT), b = run(v,depth,LONG);
    if (b <= a) {
      /* A preempted short run cannot be subtracted from the longer one. */
      a = run(v,depth,SHORT);
      b = run(v,depth,LONG);
      if (b <= a) {
        fprintf(stderr,"%s depth=%u: noisy or unavailable CLKR\n",v->name,depth);
        exit(1);
      }
    }
    unsigned j = i;
    while (j && b-a < dt[j-1]) { dt[j] = dt[j-1]; j--; }
    dt[j] = b-a;
  }
  double scale = 1.0 / (LONG - SHORT);
  printf("%s,%u,%u,%u,%.3f,%.3f,%.3f\n",v->name,depth,v->lanes,
         16 * stack_words(v,depth),dt[1]*scale,dt[SAMPLES/2]*scale,dt[SAMPLES-2]*scale);
}

int main(int argc, char **argv) {
  int timing = argc == 2 && !strcmp(argv[1],"--measure");
  if (argc > 1 && !timing) {
    fprintf(stderr,"usage: %s [--measure]\n",argv[0]);
    return 2;
  }
  static const unsigned depths[] = {0,1,2,3,4,5,8,16,32,64,128};
  for (unsigned i = 0; i < LEN(variants); i++) {
    const Variant *v = variants+i;
    for (unsigned d = 0; d <= v->limit; d++) {
      if (d >= 16 && (d & (d-1)) && (d & (d+1))) continue;
      run(v,d,1);
      run(v,d,7);
    }
  }
  fprintf(stderr,"return links: %zu variants, %u hash/depth/stack checks passed\n",
          LEN(variants),checks);
  if (!timing) return 0;
  puts("variant,depth,cache_gprs,link_bytes_per_chain,low_cycles,median_cycles,high_cycles");
  for (unsigned j = 0; j < LEN(depths); j++)
    for (unsigned i = 0; i < LEN(variants); i++)
      if (depths[j] <= variants[i].limit) measure(variants+i,depths[j]);
  return 0;
}
