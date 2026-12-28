#ifndef AIRPL_FOREIGN_H
#define AIRPL_FOREIGN_H
#include "apl.h"
/* Host registration only. Source programs can call a binding but cannot load a library. */
AplStatus apl_foreign_bind(AplCtx *ctx, const char *alias, const char *path,
                           const char *symbol, const char *signature);
AplStatus apl_foreign_call(AplCtx *ctx, const AplArray *alias, const AplArray *args,
                           AplArray *out);
void apl_foreign_dispose(AplCtx *ctx);
#endif
