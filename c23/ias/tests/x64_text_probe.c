/* Canonical public-API output for the incumbent x64 IAS text differential. */
#include "ias_x64.h"
#include <stdio.h>
#include <string.h>

int main(void) {
    char line[4096];
    while (fgets(line, sizeof line, stdin)) {
        char *end = strchr(line, '\n');
        if (!end) return 2;
        *end = 0;
        AirIasX64Insn out;
        memset(&out, 0x5a, sizeof out);
        int rc = air_ias_x64_encode(line, &out);
        printf("%d", rc);
        /* API contract: only success makes output observable. */
        if (rc == 1) {
            if (!out.size || out.size > sizeof out.bytes ||
                !memchr(out.symbol, 0, sizeof out.symbol)) return 3;
            putchar('|');
            for (unsigned i = 0; i < out.size; i++) printf("%02x", out.bytes[i]);
            printf("|%d|%u|%lld|%s", (int)out.fixup_kind, out.reloc_offset, out.addend, out.symbol);
        }
        putchar('\n');
    }
    return ferror(stdin) || ferror(stdout);
}
