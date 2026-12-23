#ifndef AIR_ASSEMBLAIR_INLINE_H
#define AIR_ASSEMBLAIR_INLINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Explicit inline-assembly dialect modes. Keeping the dialect as an explicit
 * tag avoids heuristic syntax guessing and lets the lexer, effect extractor,
 * and scheduler enforce mode-specific safety rules (e.g., classic HolyC asm
 * blocks are always volatile, while extended HolyC blocks may opt out). */
typedef enum AssemblairInlineDialect {
    ASSEMBLAIR_DIALECT_HOLYC = 0,     /* Classic TempleOS/HolyC Intel asm; always volatile. */
    ASSEMBLAIR_DIALECT_GNU = 1,       /* GCC/GAS extended asm (AT&T or .intel_syntax). */
    ASSEMBLAIR_DIALECT_HOLYC_EXT = 2, /* HolyC syntax + GNU constraints/clobbers/barriers. */
} AssemblairInlineDialect;

/* Normalized binding category for an inline-asm operand after constraint
 * parsing. Downstream register allocation consumes these bindings directly
 * rather than re-parsing raw constraint characters. */
typedef enum AirAsmBindKind {
    AIR_ASM_BIND_NONE = 0,
    AIR_ASM_BIND_REG,       /* Allocatable GPR or FPR matching reg_class. */
    AIR_ASM_BIND_MEM,       /* Memory operand ("m", HolyC "&local", or noreg). */
    AIR_ASM_BIND_IMM,       /* Compile-time constant immediate ("i", "n", "I"). */
    AIR_ASM_BIND_FIXED_REG, /* Architectural register forced by constraint ("a","d","c",...). */
} AirAsmBindKind;

typedef enum AirAsmOperandRole {
    AIR_ASM_ROLE_INPUT = 0,
    AIR_ASM_ROLE_OUTPUT = 1,
    AIR_ASM_ROLE_INOUT = 2,
} AirAsmOperandRole;

typedef enum AirAsmOperandClass {
    AIR_ASM_CLASS_GPR = 0,
    AIR_ASM_CLASS_FPR = 1,
    AIR_ASM_CLASS_ANY = 2,
} AirAsmOperandClass;

/* Unified HolyC reg/noreg placement hint mapped onto AIR register allocator
 * constraints. AIR_ASM_HINT_NOREG forces memory residency even if a generic
 * register constraint would otherwise permit keeping the value in a GPR. */
typedef enum AirAsmRegHint {
    AIR_ASM_HINT_DEFAULT = 0,
    AIR_ASM_HINT_REG = 1,
    AIR_ASM_HINT_NOREG = 2,
} AirAsmRegHint;

enum {
    ASSEMBLAIR_INLINE_NAME_CAP = 64,
    ASSEMBLAIR_INLINE_CONSTRAINT_CAP = 32,
};

typedef struct AssemblairInlineOperand {
    char name[ASSEMBLAIR_INLINE_NAME_CAP];
    char constraint[ASSEMBLAIR_INLINE_CONSTRAINT_CAP];
    AirAsmOperandRole role;
    AirAsmBindKind bind;
    AirAsmOperandClass reg_class;
    AirAsmRegHint hint;
    bool early_clobber;  /* GNU '&' output modifier: cannot share reg with any input. */
    bool is_sf_relative; /* HolyC stack-frame (SF) relative operand reference. */
    bool is_local_addr;  /* HolyC '&var' local-variable address operand. */
    int fixed_reg;       /* Architectural register index (0..15) or -1 if unpinned. */
    int tied_to;         /* Paired output operand index for digit ties, or -1. */
    int64_t imm_value;   /* Immediate constant when bind == AIR_ASM_BIND_IMM. */
    unsigned width;      /* Operand width in bytes (1, 2, 4, 8) or 0 if unspecified. */
} AssemblairInlineOperand;

/* Conservative, data-dependency-aware liveness summary for an inline-asm block.
 * Bit n in GPR masks corresponds to x86-64 architectural GPR n (RAX=0..R15=15);
 * bit n in FPR masks corresponds to XMM/YMM/ZMM register n (0..15). */
typedef struct AssemblairInlineEffects {
    uint32_t reads_gpr_mask;
    uint32_t writes_gpr_mask;
    uint32_t clobbers_gpr_mask;
    uint32_t reads_fpr_mask;
    uint32_t writes_fpr_mask;
    uint32_t clobbers_fpr_mask;
    bool reads_flags;
    bool writes_flags;
    bool reads_mem;
    bool writes_mem;
    bool is_volatile;
    bool has_control_flow;
    bool is_opaque;
    bool has_memory_barrier;
} AssemblairInlineEffects;

typedef struct AssemblairInlineGotoLabel {
    char name[ASSEMBLAIR_INLINE_NAME_CAP];
} AssemblairInlineGotoLabel;

typedef struct AssemblairInlineBlock {
    AssemblairInlineDialect dialect;
    bool use_intel_syntax;
    bool explicit_volatile;
    bool explicit_non_volatile;
    bool memory_barrier;
    char *template_text;
    size_t template_len;
    AssemblairInlineOperand *outputs;
    size_t output_count;
    AssemblairInlineOperand *inputs;
    size_t input_count;
    char **clobbers;
    size_t clobber_count;
    AssemblairInlineGotoLabel *goto_labels;
    size_t goto_label_count;
    AssemblairInlineEffects effects;
} AssemblairInlineBlock;

/* Allocator-facing constraint projection produced by unifying HolyC reg/noreg
 * hints with inline-asm operand bindings and clobber lists. */
typedef struct AssemblairRegAllocConstraints {
    uint32_t allowed_gpr_mask;
    uint32_t forbidden_gpr_mask;
    uint32_t clobbered_gpr_mask;
    uint32_t allowed_fpr_mask;
    uint32_t forbidden_fpr_mask;
    uint32_t clobbered_fpr_mask;
    uint32_t pinned_gpr_mask;
    uint32_t spill_required_mask; /* Bit k set => operand index k must live in memory. */
    bool must_preserve_flags;
    bool memory_barrier;
    bool schedulable;
} AssemblairRegAllocConstraints;

typedef struct AssemblairInlineEmitOptions {
    uint32_t available_gpr_mask; /* 0 selects default allocatable GPRs (excludes RSP). */
    uint32_t available_fpr_mask; /* 0 selects XMM0..XMM15. */
    const int *output_regs;      /* Optional physical reg per output (or NULL). */
    const int *input_regs;       /* Optional physical reg per input (or NULL). */
    const AirAsmRegHint *var_hints;
    size_t var_hint_count;
    bool emit_nops_for_align;
} AssemblairInlineEmitOptions;

typedef struct AssemblairInlineEmitResult {
    uint8_t *bytes;
    size_t size;
    AssemblairInlineEffects effects;
    AssemblairRegAllocConstraints reg_constraints;
    bool used_air_emitter;
} AssemblairInlineEmitResult;

const char *assemblair_inline_dialect_name(AssemblairInlineDialect dialect);

void assemblair_inline_block_init(AssemblairInlineBlock *blk,
                                  AssemblairInlineDialect dialect);
void assemblair_inline_block_dispose(AssemblairInlineBlock *blk);
void assemblair_inline_emit_result_dispose(AssemblairInlineEmitResult *res);

/* Parse a single GNU/HOLYC_EXT operand constraint string (e.g. "=r", "+a", "m",
 * "=&r", "0", "i") into a typed binding descriptor. */
bool assemblair_inline_parse_constraint(AssemblairInlineDialect dialect,
                                        const char *constraint,
                                        AirAsmOperandRole default_role,
                                        AssemblairInlineOperand *out,
                                        char *err, size_t err_cap);

/* Parse a complete inline-asm block under the requested dialect mode.
 * For GNU and HOLYC_EXT, supports colon-separated sections:
 *   template [: outputs [: inputs [: clobbers [: goto_labels]]]]
 * Classic HOLYC treats the entire input as an Intel-syntax template and
 * automatically marks the block volatile. */
bool assemblair_inline_parse_block(AssemblairInlineDialect dialect,
                                   const char *src, size_t src_len,
                                   AssemblairInlineBlock *out,
                                   char *err, size_t err_cap);

/* Extract exact GPR/FPR/flag/memory/control-flow effects from the parsed block,
 * combining declared operand bindings, clobber list, and instruction scan. */
bool assemblair_inline_compute_effects(AssemblairInlineBlock *blk,
                                       char *err, size_t err_cap);

/* Map HolyC reg/noreg variable hints and inline-asm operand/clobber masks onto
 * AIR's register allocator constraints. */
bool air_assemblair_unify_reg_constraints(const AssemblairInlineBlock *blk,
                                          uint32_t available_gpr_mask,
                                          uint32_t available_fpr_mask,
                                          const AirAsmRegHint *var_hints,
                                          size_t var_hint_count,
                                          AssemblairRegAllocConstraints *out,
                                          char *err, size_t err_cap);

/* Emit machine code directly through AIR's typed X64Stream emitter, producing
 * bytes, verified effect masks, and unified register-allocator constraints.
 * Blocks with goto labels require a frontend that owns their CFG; this
 * byte-only API rejects them without emitting any code. */
bool air_assemblair_emit_inline(const AssemblairInlineBlock *blk,
                                const AssemblairInlineEmitOptions *opts,
                                AssemblairInlineEmitResult *out,
                                char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif

#endif
