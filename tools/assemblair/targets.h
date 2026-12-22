#ifndef ASSEMBLAIR_TARGETS_H
#define ASSEMBLAIR_TARGETS_H
#include "source.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Assemble one resolved instruction. Branch operands are byte deltas from
 * the instruction address. Return false without changing *word on failure. */
bool assemblair_aarch64(const char *text, uint32_t *word);
bool assemblair_aarch64_ex(const char *text, uint32_t *word,
                           AssemblairTargetFixup *fixup,
                           char *err, size_t err_cap);
bool assemblair_aarch64_apply_fixup(uint8_t *insn_bytes, unsigned insn_size,
                                    int64_t delta, AssemblairTargetFixupKind kind,
                                    char *err, size_t err_cap);

bool assemblair_rv64(const char *text, uint32_t *word);
bool assemblair_rv64_ex(const char *text, uint32_t *word,
                        AssemblairTargetFixup *fixup,
                        char *err, size_t err_cap);
bool assemblair_rv64_apply_fixup(uint8_t *insn_bytes, unsigned insn_size,
                                 int64_t delta, AssemblairTargetFixupKind kind,
                                 char *err, size_t err_cap);
bool assemblair_s390x(const char *text, uint8_t *bytes, unsigned *size,
                      AssemblairTargetFixup *fixup, char *err, size_t err_cap);
bool assemblair_s390x_apply_fixup(uint8_t *bytes, unsigned size, int64_t delta,
                                  AssemblairTargetFixupKind kind, char *err, size_t err_cap);

/* Translate and pack one E2K bundle. Unlike x64, this may need 64 bytes.
 * Pass NULL fixup to disallow local symbols in one-statement mode. */
bool assemblair_e2k(const char *text, uint8_t bytes[ASSEMBLAIR_TARGET_INSN_CAP],
                    unsigned *size, AssemblairTargetFixup *fixup,
                    char *err, size_t err_cap);
bool assemblair_e2k_apply_fixup(uint8_t *bytes, unsigned size, int64_t delta,
                               char *err, size_t err_cap);
#endif
