#define AIR_X64_WIN64 0
#define AIR_EXPERIMENTAL_DEMAND_BITS 1
#define AIR_X64_ENTRY air_compile_x64_sysv
#define AIR_X64_CROSS_ENTRY air_compile_x64_sysv_cross
#define AIR_X64_CODEGEN air_codegen_x64_sysv
/* The layout headers' hot AIR_SORT sorters are instantiated in exactly one
 * TU; every other TU including them sees only extern declarations. */
#define AIR_X64_SORT_IMPLEMENT 1
#include "x64.inc"
