#ifndef AIR_ASSEMBLAIR_IR_H
#define AIR_ASSEMBLAIR_IR_H
#include <stdbool.h>
#include <stdint.h>

/* Internal instruction record shared by Assemblair dialect adapters and IAS.
 * No object relocation codes, textual mnemonics or source-parser state. */
enum { ASSEMBLAIR_NAME_CAP=256, ASSEMBLAIR_INSN_CAP=15 };
typedef enum {
    ASSEMBLAIR_MOV, ASSEMBLAIR_MOVABS, ASSEMBLAIR_ADD, ASSEMBLAIR_OR,
    ASSEMBLAIR_ADC, ASSEMBLAIR_SBB, ASSEMBLAIR_AND, ASSEMBLAIR_SUB,
    ASSEMBLAIR_XOR, ASSEMBLAIR_CMP, ASSEMBLAIR_TEST,
    ASSEMBLAIR_CALL, ASSEMBLAIR_JMP, ASSEMBLAIR_JE, ASSEMBLAIR_JNE,
    ASSEMBLAIR_RET, ASSEMBLAIR_NOP, ASSEMBLAIR_LEA, ASSEMBLAIR_VECTOR_INSN, ASSEMBLAIR_MASK_INSN, ASSEMBLAIR_HEADER_INSN,
} AssemblairOpcode;
typedef enum {
    ASSEMBLAIR_REGISTER, ASSEMBLAIR_IMMEDIATE, ASSEMBLAIR_SYMBOL, ASSEMBLAIR_MEMORY,
    ASSEMBLAIR_VECTOR, ASSEMBLAIR_MASK_REGISTER, ASSEMBLAIR_MMX_REGISTER,
} AssemblairOperandKind;

typedef struct AssemblairSymbol {
    char name[ASSEMBLAIR_NAME_CAP];
    int32_t addend;
    bool plt; /* explicit GNU @PLT request, not a symbol-name suffix */
} AssemblairSymbol;

typedef enum {
    ASSEMBLAIR_DISP_AUTO=0, ASSEMBLAIR_DISP8=1, ASSEMBLAIR_DISP32=4,
} AssemblairDispWidth;

typedef struct {
    int base, index; /* x86-64 GPR number; -1 means absent */
    unsigned scale; /* 1, 2, 4, or 8 with index; 1 otherwise */
    int64_t displacement; /* signed disp32 range; symbol addend when present */
    AssemblairDispWidth disp_width; /* AUTO chooses the shortest legal displacement */
    unsigned char segment; /* 0, FS (0x64), GS (0x65) */
    bool tpoff; /* ELF local-exec TLS offset (GAS IAS only) */
    bool addr32; /* long-mode address-size override */
    unsigned char vector_index_width; /* VSIB only; zero for a normal SIB */
    bool rip_relative; /* requires both base and index absent; disp32 only */
    bool based_symbol; /* full GAS IAS: symbol + addend in a non-RIP disp32 */
    char rip_symbol[ASSEMBLAIR_NAME_CAP]; /* optional displacement symbol; RIP-relative unless based_symbol */
} AssemblairMemory;

typedef struct {
    AssemblairOperandKind kind;
    union {
        struct { unsigned number,width; } gpr; /* x86 register index and size in bytes */
        struct { unsigned number,width; } vec; /* XMM/YMM/ZMM index and width in bytes */
        uint64_t immediate; /* integer bit pattern, checked against the selected encoding */
        AssemblairSymbol symbol;
        AssemblairMemory memory;
    };
} AssemblairOperand;

typedef struct AssemblairInsn {
    AssemblairOpcode opcode;
    unsigned width; /* bytes for data operations; zero for branches and nullary */
    unsigned count;
    AssemblairOperand arg[4]; /* canonical Intel operand order, including for AT&T input */
    unsigned vector_form; /* one-based form identity for vector or mask opcode */
    struct { unsigned char number,operand; bool zero; } mask; /* EVEX decorator, zero number means absent */
    unsigned char round_mode; /* 1..4 nearest/down/up/zero with SAE; 5 SAE only */
    struct { unsigned char count,operand; } broadcast; /* EVEX memory decorator; zero count means absent */
} AssemblairInsn;

#endif
