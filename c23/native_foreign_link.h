#ifndef AIR_C23_NATIVE_FOREIGN_LINK_H
#define AIR_C23_NATIVE_FOREIGN_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* This is routing, not IR validation. The linker/plugin owns the format,
   bitcode version and target checks. Accept LLVM's raw and wrapper magics
   (not textual IR, target assembly, or arbitrary .bc files). */
static bool aircc_bitcode_magic(const unsigned char *h, size_t n) {
    return n >= 8 && (!memcmp(h, "BC\xc0\xde", 4) ||
                      (n >= 20 && !memcmp(h, "\xde\xc0\x17\x0b", 4)));
}

static bool aircc_foreign_linker_option(const char *s) {
    return !strcmp(s,"-fuse-ld=bfd") || !strcmp(s,"-fuse-ld=gold") ||
           !strcmp(s,"-fuse-ld=lld") || !strcmp(s,"-fuse-ld=mold");
}

#endif
