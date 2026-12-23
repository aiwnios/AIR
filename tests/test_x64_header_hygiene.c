/* Including the x64 layout headers must not leave unused static helpers in
 * TUs that do not instantiate the hot sorters (the sorter implementations
 * live in src/x64_sysv.c behind AIR_X64_SORT_IMPLEMENT). Built with -Wall so
 * -Wunused-function is active; a leftover non-inline header helper fails. */
#include "air/x64_layout.h"

int main(void) { return 0; }
