/* HolyC inline-asm contracts live beside the IR, keyed by the emitted blob
   data pointer. Other passes never see them; the raw-asm lowering is the
   only consumer. A small spinlock covers concurrent JIT on several cores,
   and the round-robin slot reuse keeps a lost contract conservative. */
#pragma once
#include <stdint.h>

enum { AIR_ASM_CONTRACT_SLOTS = 64 };
typedef struct { const void *key; uint64_t regs, meta; } AirAsmContractSlot;

static AirAsmContractSlot air_asm_contract_slots[AIR_ASM_CONTRACT_SLOTS];
static unsigned air_asm_contract_next;
static int air_asm_contract_lock;

static inline void air_asm_contract_acquire(void) {
  while (__atomic_exchange_n(&air_asm_contract_lock, 1, __ATOMIC_ACQUIRE)) { }
}
static inline void air_asm_contract_release(void) {
  __atomic_store_n(&air_asm_contract_lock, 0, __ATOMIC_RELEASE);
}
void AirAsmContractRegister(const void *key, uint64_t regs, uint64_t meta) {
  if (!key) return;
  air_asm_contract_acquire();
  AirAsmContractSlot *slot = &air_asm_contract_slots[air_asm_contract_next++ % AIR_ASM_CONTRACT_SLOTS];
  *slot = (AirAsmContractSlot){key, regs, meta};
  air_asm_contract_release();
}
int AirAsmContractFind(const void *key, uint64_t *regs, uint64_t *meta) {
  if (!key) return 0;
  int found = 0;
  air_asm_contract_acquire();
  for (unsigned i = 0; i < AIR_ASM_CONTRACT_SLOTS; ++i)
    if (air_asm_contract_slots[i].key == key) {
      if (regs) *regs = air_asm_contract_slots[i].regs;
      if (meta) *meta = air_asm_contract_slots[i].meta;
      found = 1;
      break;
    }
  air_asm_contract_release();
  return found;
}
