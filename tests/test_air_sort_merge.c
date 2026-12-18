#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Distinct complete keys can be equivalent under the comparator. This makes
   stability observable independently of exact-key equality. */
typedef struct {
  uint32_t key, input_id;
  uint64_t payload;
} Item;

static size_t alloc_calls, free_calls, scratch_bytes;
static int deny_scratch;
static void *live_scratch;

static void *checked_malloc(size_t size) {
  assert(live_scratch == NULL);
  alloc_calls++;
  scratch_bytes = size;
  if (deny_scratch) return NULL;
  live_scratch = malloc(size);
  assert(live_scratch != NULL);
  return live_scratch;
}

static void checked_free(void *p) {
  assert(p != NULL && p == live_scratch);
  free_calls++;
  free(p);
  live_scratch = NULL;
}

static unsigned rank_of(Item v) { return v.key >> 8; }
static int less(Item a, Item b) { return rank_of(a) < rank_of(b); }

/* Interpose only the tested instantiation, not fixture/reference allocations. */
#define malloc checked_malloc
#define free checked_free
#include "air/sort.h"
AIR_DEFINE_SORT(checked_sort, Item, less)
#undef free
#undef malloc

static Item item(unsigned rank, unsigned i) {
  return (Item){(rank << 8) | ((i * 193u + 17u) & 255u), i,
                UINT64_C(0xb9f105203c649d81) ^ ((uint64_t)i * UINT64_C(0x9e3779b97f4a7c15))};
}

static const Item guard = {UINT32_MAX, UINT32_MAX, UINT64_C(0xdead49815395e7a5)};

static void equal_item(Item result, Item expected) {
  assert(result.key == expected.key);
  assert(result.input_id == expected.input_id);
  assert(result.payload == expected.payload);
}

enum { CLASSES = 4, RUN_MAX = 8, RUNS = 495, STRETCH = 3 };
enum { MERGE_MAX = 2 * RUN_MAX * STRETCH };
typedef struct { unsigned n; unsigned key[RUN_MAX]; } Run;
static Run runs[RUNS];
static unsigned run_count;

/* Enumerate every nondecreasing word of the given length over CLASSES. */
static void enumerate(Run *run, unsigned pos, unsigned minimum) {
  if (pos == run->n) {
    assert(run_count < RUNS);
    runs[run_count++] = *run;
    return;
  }
  for (unsigned rank = minimum; rank < CLASSES; rank++) {
    run->key[pos] = rank;
    enumerate(run, pos + 1, rank);
  }
}

static void merge_pair(const Run *l, const Run *r, unsigned stretch) {
  Item input[MERGE_MAX], expect[MERGE_MAX];
  const unsigned n1 = l->n * stretch, n2 = r->n * stretch, total = n1 + n2;
  for (unsigned i = 0; i < n1; i++) input[i] = item(l->key[i / stretch], i);
  for (unsigned i = 0; i < n2; i++) input[n1 + i] = item(r->key[i / stretch], n1 + i);
  /* Independent stable oracle: concatenate rank buckets in input order. */
  unsigned out = 0;
  for (unsigned k = 0; k < CLASSES; k++)
    for (unsigned i = 0; i < total; i++)
      if (rank_of(input[i]) == k) expect[out++] = input[i];
  assert(out == total);

  for (unsigned buffered = 0; buffered <= 1; buffered++) {
    Item work[MERGE_MAX + 2], scratch[MERGE_MAX + 2];
    for (unsigned i = 0; i < MERGE_MAX + 2; i++) work[i] = scratch[i] = guard;
    memcpy(work + 1, input, total * sizeof *work);
    checked_sort_merge(work + 1, n1, n2, buffered ? scratch + 1 : NULL);
    for (unsigned i = 0; i < total; i++) equal_item(work[i + 1], expect[i]);
    equal_item(work[0], guard);
    equal_item(scratch[0], guard);
    for (unsigned i = total + 1; i < MERGE_MAX + 2; i++) equal_item(work[i], guard);
    const unsigned used = buffered ? (n1 < n2 ? n1 : n2) : 0u;
    for (unsigned i = used + 1; i < MERGE_MAX + 2; i++) equal_item(scratch[i], guard);
  }
}

static void exhaustive_merges(void) {
  for (unsigned n = 0; n <= RUN_MAX; n++) {
    Run run = {.n = n};
    enumerate(&run, 0, 0);
  }
  assert(run_count == RUNS); /* binomial(RUN_MAX + CLASSES, CLASSES) */
  size_t ordinary = 0, stretched = 0;
  for (unsigned i = 0; i < run_count; i++) {
    for (unsigned j = 0; j < run_count; j++) {
      merge_pair(&runs[i], &runs[j], 1);
      ordinary++;
      if ((runs[i].n + runs[j].n) * STRETCH > 24u && runs[i].n && runs[j].n) {
        /* Cross the insertion cutoff to exercise the recursive rotate merge
           and asymmetric lower/upper-bound tie selection. */
        merge_pair(&runs[i], &runs[j], STRETCH);
        stretched++;
      }
    }
  }
  assert(ordinary == (size_t)RUNS * RUNS && stretched > 0);
  printf("adjacent merges: %zu exhaustive small pairs + %zu stretched pairs, both scratch modes\n",
         ordinary, stretched);
}

static int oracle_order(const void *l, const void *r) {
  const Item *a = l, *b = r;
  unsigned ka = rank_of(*a), kb = rank_of(*b);
  if (ka != kb) return (ka > kb) - (ka < kb);
  return (a->input_id > b->input_id) - (a->input_id < b->input_id);
}

static void check_public(unsigned n, unsigned pattern, int deny) {
  enum { MAX = 1537 };
  Item a[MAX + 2], expect[MAX];
  assert(n <= MAX);
  a[0] = a[n + 1] = guard;
  for (unsigned i = 0; i < n; i++) {
    unsigned rank;
    switch (pattern) {
      case 0: rank = i; break;                  /* single ascending run */
      case 1: rank = n - i; break;              /* single strict descending run */
      case 2: rank = 9u; break;                 /* equivalent, distinct keys */
      case 3: rank = i * 13u % 17u; break;       /* many short disordered runs */
      case 4: /* flush a short-run prefix before a long natural run */
        if (i < 19u) rank = i * 13u % 17u;
        else if (i < 56u) rank = 100u + i - 19u;
        else rank = (i / 37u) % 2u ? i % 37u : 37u - i % 37u;
        break;
      default: rank = (i ^ (i >> 2u)) % 3u; break;
    }
    a[i + 1] = expect[i] = item(rank, i);
  }
  qsort(expect, n, sizeof *expect, oracle_order);
  alloc_calls = free_calls = scratch_bytes = 0;
  deny_scratch = deny;
  checked_sort(a + 1, n);
  for (unsigned i = 0; i < n; i++) equal_item(a[i + 1], expect[i]);
  equal_item(a[0], guard);
  equal_item(a[n + 1], guard);
  if (n <= 256u || pattern < 3u) {
    assert(alloc_calls == 0 && free_calls == 0 && scratch_bytes == 0);
  } else {
    /* Real public macro route: verify the injected allocation was reached. */
    assert(alloc_calls == 1 && scratch_bytes == n * sizeof(Item));
    assert(free_calls == (deny ? 0u : 1u));
  }
  assert(live_scratch == NULL);
}

static void public_scratch_outcomes(void) {
  const unsigned sizes[] = {0, 1, 5, 6, 24, 25, 127, 128, 255, 256, 257, 353, 513, 1537};
  for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
    for (unsigned pattern = 0; pattern < 6; pattern++)
      for (int deny = 0; deny <= 1; deny++) check_public(sizes[i], pattern, deny);
  puts("public sort: 168 exact stable-oracle comparisons; 12 injected heap failures");
}

int main(void) {
  exhaustive_merges();
  public_scratch_outcomes();
  return 0;
}
