#ifndef AIR_ASSEMBLAIR_EFFECTS_H
#define AIR_ASSEMBLAIR_EFFECTS_H

#include "assemblair_ir.h"

enum {
    ASSEMBLAIR_FLAG_CF=1u<<0, ASSEMBLAIR_FLAG_PF=1u<<1,
    ASSEMBLAIR_FLAG_AF=1u<<2, ASSEMBLAIR_FLAG_ZF=1u<<3,
    ASSEMBLAIR_FLAG_SF=1u<<4, ASSEMBLAIR_FLAG_OF=1u<<5,
    ASSEMBLAIR_STATUS_FLAGS=(1u<<6)-1,
};
typedef enum {
    ASSEMBLAIR_FLOW_NEXT,              /* only the next instruction */
    ASSEMBLAIR_FLOW_DIRECT_JUMP,       /* only the typed target */
    ASSEMBLAIR_FLOW_COND_JUMP,         /* typed target and next instruction */
    ASSEMBLAIR_FLOW_DIRECT_CALL,      /* typed callee; next instruction if it returns */
    ASSEMBLAIR_FLOW_RETURN,           /* dynamic return target, no immediate fallthrough */
    ASSEMBLAIR_FLOW_UNKNOWN,
} AssemblairFlow;

typedef struct {
    uint16_t gpr_read, gpr_write; /* bit n aliases the whole physical GPR n */
    uint16_t gpr_full_write;       /* definite whole-register writes, including dword writes */
    uint16_t address_gpr_read;    /* known address dependencies, a subset of gpr_read */
    uint16_t fpr_read, fpr_write; /* bit n aliases XMM/YMM/ZMM register n */
    uint8_t flags_read, flags_write; /* status flags only; write includes undefined */
    uint8_t flags_defined;          /* subset of flags_write given a defined result */
    bool memory_read, memory_write;
    bool opaque;       /* dependency masks cannot describe all behavior */
    bool asm_volatile; /* compiler retention marker; not a CPU memory fence */
    bool has_memory_barrier;
    /* Positive proof: ordinary integer GPR/address/memory operation only.
     * No vector state, call/control, or non-memory trap effects. Unknown
     * future typed operations must leave this false unless proven. */
    bool gpr_only;
    AssemblairFlow flow;
} AssemblairEffects;

struct AssemblairInlineBlock;

/* Return a summary only for an encodable typed record. A failed query
 * leaves *out unchanged; callers can explicitly use the legacy fallback.
 * The current query is independent of, and unused by, AIR scheduling. */
bool assemblair_effects(const AssemblairInsn *insn,AssemblairEffects *out);

/* Unknown legacy assembly has opaque register, memory and flow effects.
 * No guess is made based on text or on instruction mnemonics. */
AssemblairEffects assemblair_legacy_effects(void);

/* Union src into dst so sequential instructions or inline blocks accumulate
 * conservative register, flag, memory, barrier, and flow effects. */
void assemblair_effects_merge(AssemblairEffects *dst, const AssemblairEffects *src);

/* Project parsed inline-asm liveness masks into the shared AssemblairEffects
 * representation consumed by contract checks and AIR scheduling. */
bool assemblair_effects_from_inline(const struct AssemblairInlineBlock *blk,
                                    AssemblairEffects *out);

#endif
