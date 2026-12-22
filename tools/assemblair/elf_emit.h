#ifndef AIR_ASSEMBLAIR_ELF_EMIT_H
#define AIR_ASSEMBLAIR_ELF_EMIT_H

#include "source.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

bool assemblair_elf_validate(AssemblairTarget target, const char *filename,
                             const AssemblairImage *img,
                             const char *export_symbol,
                             char *err, size_t err_cap);

bool assemblair_elf_write(AssemblairTarget target, const char *filename,
                          const AssemblairImage *img,
                          const char *export_symbol,
                          FILE *out, char *err, size_t err_cap);

#endif
