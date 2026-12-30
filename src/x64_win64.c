#define AIR_X64_WIN64 1
#define AIR_X64_ENTRY air_compile_x64_win64
#define AIR_X64_CROSS_ENTRY air_compile_x64_win64_cross
#define AIR_X64_CODEGEN air_codegen_x64_win64
/* When x64_sysv.c is omitted (AIR_NO_X64_SYSV), instantiate the shared x64
 * layout/graph/var-home sorters here so Win64-only builds stay self-contained. */
#ifdef AIR_NO_X64_SYSV
#define AIR_X64_SORT_IMPLEMENT 1
#endif
#include "x64.inc"
