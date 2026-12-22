#ifndef AIR_ASSEMBLAIR_H
#define AIR_ASSEMBLAIR_H

#include "assemblair_ir.h"

/* Internal first slice, not an installed API. Parser dialects are spellings
 * only. The encoder sees validated x86-64 registers, values and fixups. */
typedef enum {
    ASSEMBLAIR_BAD_INPUT=-1,
    ASSEMBLAIR_UNSUPPORTED=0,
    ASSEMBLAIR_OK=1,
} AssemblairStatus;

typedef enum { ASSEMBLAIR_ATT, ASSEMBLAIR_HOLYC_X64 } AssemblairDialect;
typedef enum { ASSEMBLAIR_NO_FIXUP, ASSEMBLAIR_PC_REL32, ASSEMBLAIR_PLT_REL32 } AssemblairFixupKind;
typedef struct {
    AssemblairFixupKind kind;
    unsigned offset; /* offset of the four-byte field in bytes[] */
    int64_t addend;  /* ELF-style S + A - P; includes instruction PC bias */
    char symbol[ASSEMBLAIR_NAME_CAP];
} AssemblairFixup;

typedef struct {
    unsigned char bytes[ASSEMBLAIR_INSN_CAP];
    unsigned size;
    AssemblairFixup fixup;
} AssemblairCode;

/* Parse exactly one statement in the admitted subset. Labels/directives,
 * general expressions and extended-assembly effects are out of scope.
 * Neither API changes *out on a non-success status. */
AssemblairStatus assemblair_parse(AssemblairDialect dialect,const char *line,AssemblairInsn *out);
/* HolyC's full parser resolves expressions and registers itself. Pass its
 * resolved operands by value, never text or pointers to guest symbol tables. */
AssemblairStatus assemblair_from_holyc_operands(const char *mnemonic, unsigned width,
    unsigned count, const AssemblairOperand *args, AssemblairInsn *out);
AssemblairStatus assemblair_encode(const AssemblairInsn *insn,AssemblairCode *out);
#endif
