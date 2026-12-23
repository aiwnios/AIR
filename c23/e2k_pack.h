#ifndef AIR_C23_E2K_PACK_H
#define AIR_C23_E2K_PACK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Package the GNU-style assembly text emitted by airc23-fe for E2K into a
 * self-contained static ELF64 executable (EM_MCST_ELBRUS). The entry
 * trampoline calls `entry` (default "main") and exits with its low 8-bit
 * return value. Returns NULL on success or a static diagnostic string. */
const char *aircc_e2k_pack_file(const char *asm_path, const char *out_path,
                               const char *entry);

#ifdef __cplusplus
}
#endif

#endif
