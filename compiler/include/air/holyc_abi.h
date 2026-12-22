#pragma once
/* Constants shared by the HolyC host runtime (c/) and the AIR HolyC lowering
 * (compiler/holyc/backend).
 *
 * Register variables are encoded as negative IDs below AIR_HOLYC_REGVAR_BASE,
 * and that encoding crosses the compiler/runtime boundary, so both sides must
 * use exactly one value. Keep this header free of C declarations: the host
 * preprocessor may include it from assembly as well. */

#define AIR_HOLYC_REGVAR_BASE (-2000)
