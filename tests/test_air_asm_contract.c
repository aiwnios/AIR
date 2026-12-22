#undef NDEBUG
/* The HolyC inline-asm contract side table is shared by concurrent JIT
 * compilations. Register/Find must never expose a torn entry, and the
 * round-robin bound must degrade to "not found", never to a wrong contract. */
#include "air/asm_contract.h"
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

enum { HAMMER_THREADS = 8, HAMMER_KEYS = 16, HAMMER_ROUNDS = 20000 };

static int keys[HAMMER_KEYS];

static uint64_t payload(uint64_t k) { return k * UINT64_C(0x9e3779b97f4a7c15); }

static void *hammer(void *arg) {
  uintptr_t tid = (uintptr_t)arg;
  for (unsigned i = 0; i < HAMMER_ROUNDS; i++) {
    uint64_t k = (uint64_t)(uintptr_t)&keys[(tid + i) % HAMMER_KEYS];
    uint64_t regs = payload(k), meta = ~regs;
    AirAsmContractRegister((const void *)(uintptr_t)k, regs, meta);
    uint64_t got_regs = 0, got_meta = 0;
    if (AirAsmContractFind((const void *)(uintptr_t)k, &got_regs, &got_meta))
      assert(got_regs == regs && got_meta == meta);
  }
  return NULL;
}

int main(void) {
  uint64_t regs = 0, meta = 0;
  int key = 0;

  /* Null keys are ignored on both sides; an unknown key is not found. */
  AirAsmContractRegister(NULL, 1, 2);
  assert(!AirAsmContractFind(NULL, &regs, &meta));
  assert(!AirAsmContractFind(&key, &regs, &meta));
  /* A registered entry round-trips, including the optional out pointers. */
  AirAsmContractRegister(&key, 0x1234, 0x5678);
  assert(AirAsmContractFind(&key, &regs, &meta) && regs == 0x1234 && meta == 0x5678);
  assert(AirAsmContractFind(&key, NULL, NULL));

  /* Bounded: after SLOTS+1 further entries the oldest is gone and its
     successor still reads back exactly. */
  static int many[AIR_ASM_CONTRACT_SLOTS + 1];
  for (unsigned i = 0; i < AIR_ASM_CONTRACT_SLOTS + 1; i++)
    AirAsmContractRegister(&many[i], i + 1, ~(uint64_t)i);
  assert(!AirAsmContractFind(&key, &regs, &meta));
  assert(AirAsmContractFind(&many[1], &regs, &meta) && regs == 2 && meta == ~UINT64_C(1));

  /* Concurrent hammer: every successful lookup must return the complete,
     untorn payload for its key. */
  pthread_t t[HAMMER_THREADS];
  for (uintptr_t i = 0; i < HAMMER_THREADS; i++)
    assert(!pthread_create(&t[i], NULL, hammer, (void *)i));
  for (unsigned i = 0; i < HAMMER_THREADS; i++) assert(!pthread_join(t[i], NULL));

  puts("AIR_ASM_CONTRACT_PASS");
  return 0;
}
