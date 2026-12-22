#include "air/assemblair_inline.h"
#include <stdio.h>
#include <string.h>

static int check(AssemblairInlineDialect dialect, const char *src, bool has_edges) {
    AssemblairInlineBlock blk = {0};
    AssemblairInlineEmitResult out = {0};
    char err[160] = {0};
    if (!assemblair_inline_parse_block(dialect, src, strlen(src), &blk,
                                      err, sizeof(err))) {
        fprintf(stderr, "parse: %s\n", err);
        return 1;
    }
    bool emitted = air_assemblair_emit_inline(&blk, NULL, &out, err, sizeof(err));
    bool ok = has_edges
        ? blk.goto_label_count == 2 && !emitted && !out.bytes && !out.size &&
          strstr(err, "requires a caller with a control-flow graph")
        : emitted && out.size == 1 && out.bytes[0] == 0x90;
    if (!ok) fprintf(stderr, "asm emission: %s\n", err);
    assemblair_inline_emit_result_dispose(&out);
    assemblair_inline_block_dispose(&blk);
    return !ok;
}

int main(void) {
    return check(ASSEMBLAIR_DIALECT_HOLYC, "nop", false) ||
           check(ASSEMBLAIR_DIALECT_GNU, "nop::::first,second", true) ||
           check(ASSEMBLAIR_DIALECT_HOLYC_EXT, "nop::::first,second", true);
}
