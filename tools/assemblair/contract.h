#ifndef AIR_ASSEMBLAIR_CONTRACT_H
#define AIR_ASSEMBLAIR_CONTRACT_H

#include <stddef.h>

#include "effects.h"
#include "assemblair.h"

enum { ASSEMBLAIR_CONTRACT_MAX_INSNS=1024 };
enum {
    ASSEMBLAIR_MEMORY_READ=1u<<0,
    ASSEMBLAIR_MEMORY_WRITE=1u<<1,
};

/* Private contract for an already allocated, straight-line typed block.
 * These are physical masks, not frontend constraints or virtual operands.
 * A GPR input may also be an output (one tied physical value); clobbers
 * are disjoint. Flags writes are permitted clobbers including undefined
 * results, not promises of a defined source-language output. */
typedef struct {
    uint16_t gpr_inputs,gpr_outputs,gpr_clobbers;
    /* Explicitly bound incoming physical values which may remain unchanged
     * at the exit (e.g. C GNU read/write compiler guards). Subset of both
     * inputs and outputs, never a claim of an actual instruction write. */
    uint16_t gpr_passthrough;
    uint16_t fpr_inputs,fpr_outputs,fpr_clobbers;
    uint8_t flags_inputs,flags_writes;
    uint8_t memory; /* permitted whole-memory effects, no alias/bounds proof */
    AssemblairFlow flow; /* only ASSEMBLAIR_FLOW_NEXT is admitted */
} AssemblairContract;

typedef struct {
    uint16_t gpr_read_before_full_write;
    uint16_t address_read_before_full_write;
    uint16_t gpr_written,gpr_full_written;
    uint16_t fpr_read_before_full_write;
    uint16_t fpr_written,fpr_full_written;
    uint8_t flags_read_before_write,flags_written,flags_defined_at_exit;
    uint8_t memory;
    bool gpr_only; /* every instruction has the positive integer-only proof */
} AssemblairContractSummary;

typedef enum {
    ASSEMBLAIR_CONTRACT_OK=0,
    ASSEMBLAIR_CONTRACT_INVALID,
    ASSEMBLAIR_CONTRACT_UNMODELED,
    ASSEMBLAIR_CONTRACT_OPAQUE,
    ASSEMBLAIR_CONTRACT_CONTROL,
    ASSEMBLAIR_CONTRACT_STACK_WRITE,
    ASSEMBLAIR_CONTRACT_GPR_READ,
    ASSEMBLAIR_CONTRACT_GPR_WRITE,
    ASSEMBLAIR_CONTRACT_FLAG_READ,
    ASSEMBLAIR_CONTRACT_FLAG_WRITE,
    ASSEMBLAIR_CONTRACT_UNDEFINED_FLAG,
    ASSEMBLAIR_CONTRACT_MEMORY,
    ASSEMBLAIR_CONTRACT_OUTPUT_NOT_WRITTEN,
    ASSEMBLAIR_CONTRACT_FPR_READ,
    ASSEMBLAIR_CONTRACT_FPR_WRITE,
    ASSEMBLAIR_CONTRACT_ENCODING_MISMATCH,
} AssemblairContractStatus;

typedef struct {
    size_t instruction; /* zero-based, count for block-exit checks, SIZE_MAX for bad declaration */
    uint16_t gprs,fprs;
    uint8_t flags,memory;
} AssemblairContractIssue;

/* On success optional *out receives the summary. On failure it is left
 * untouched and optional *issue receives the first blocker. This does not
 * certify GNU ties/early-clobber allocation, ABI preservation, or memory
 * safety. Legacy raw assembly stays on its separate opaque volatile path;
 * a rejected typed block must not be approved via that fallback. */
AssemblairContractStatus assemblair_check_contract(const AssemblairInsn *insns,size_t count,
                                                   const AssemblairContract *contract,
                                                   AssemblairContractSummary *out,
                                                   AssemblairContractIssue *issue);

/* Strict check of a fully substituted statement stream against measured
 * bytes. Every nonblank newline/semicolon-delimited statement must parse,
 * encode without a fixup, and match the complete byte span exactly; never
 * discard labels, directives, long lines, or an unmodeled prefix. No effect
 * inference from the declaration itself. */
AssemblairContractStatus assemblair_check_encoded_contract(
    AssemblairDialect dialect,const char *text,const unsigned char *bytes,size_t size,
    const AssemblairContract *contract,AssemblairContractSummary *out,
    AssemblairContractIssue *issue);

struct AssemblairInlineBlock;
/* Infer a contract from an already parsed inline block's effects and check
 * the block against it. UNMODELED means the typed scan could not describe
 * every template line; the caller decides whether that is acceptable. */
AssemblairContractStatus assemblair_inline_check(const struct AssemblairInlineBlock *blk,
                                                 AssemblairContractSummary *out,
                                                 AssemblairContractIssue *issue);

#endif
