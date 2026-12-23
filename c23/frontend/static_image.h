#ifndef AIR_C23_STATIC_IMAGE_H
#define AIR_C23_STATIC_IMAGE_H
#include "cir.h"

/* Only live while constructing one source translation unit. Ordinals in
   slots survive growth of the module's append-only data array. */
typedef struct CirLiteralIndex {
    size_t *slots;
    size_t cap, used, indexed;
    bool disabled;
} CirLiteralIndex;

/* A C static object before assigning CIR symbol numbers. bytes owns the
   target-order contents, with zeros under each relocation. The consumer must
   intern literal objects by AST identity, not by NUL-terminated spelling. */
typedef struct FeStaticRef {
    struct FeStaticRef *next;
    size_t offset;
    unsigned width;
    int64_t addend;
    const Expr *target; /* X_VAR, X_STRING, or X_LABEL_ADDR (with function) */
    const Expr *subtract; /* optional second symbol, for GNU label differences */
} FeStaticRef;
typedef struct { unsigned char *bytes; size_t len; FeStaticRef *references; } FeStaticImage;
/* Target byte order for multi-byte scalar fields in static images. */
void fe_static_set_big_endian(bool big);
size_t fe_static_storage_size(Type *type,const Expr *initializer);
FeStaticImage fe_static_image(Type *type,Expr *initializer);
/* Check a static initializer without allocating storage or relocations. */
void fe_validate_static_initializer(Type *type,Expr *initializer);
/* Pure validation after parsing a literal's closing brace. Only constant
   constraints are recoverable; no writer or lowering operation is caught. */
bool fe_check_compound_image(Type *type,Expr *initializer);
_Noreturn void fe_nonconstant(SrcLoc loc,const char *detail);
/* Fold a provable address truth value, never a dynamic pointer load. */
bool fe_static_address_truth(Expr *e,bool *out);
const char *cir_string_literal(CirModule *m,const Expr *e);
const char *cir_c_label(CirModule *m,const Var *function,const char *label);
const char *fe_link_name(const Var *v);
bool fe_static_asm_addressable(Expr *expr);
bool cir_static_asm_address(CirModule *m,Expr *expr,const char **symbol,int64_t *addend);
void cir_static_objects(CirModule *m,const Var *globals);
#endif
