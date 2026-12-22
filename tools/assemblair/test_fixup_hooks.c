#include "source.h"
#include "targets.h"
#include "../../include/air/risc64_bits.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void fail(const char *msg) {
    fprintf(stderr, "FAIL: %s\n", msg);
    exit(1);
}

static void check(bool cond, const char *msg) {
    if (!cond) fail(msg);
}

static void check_contains(const char *haystack, const char *needle, const char *ctx) {
    if (!haystack || !strstr(haystack, needle)) {
        fprintf(stderr, "FAIL: %s (expected '%s' in '%s')\n",
                ctx, needle, haystack ? haystack : "(null)");
        exit(1);
    }
}

static void test_x64_rel32(void) {
    uint8_t bytes[ASSEMBLAIR_TARGET_INSN_CAP];
    unsigned size = 0;
    AssemblairTargetFixup fixup;
    char err[256];

    /* Valid AT&T call with label */
    check(assemblair_target_assemble(ASSEMBLAIR_TARGET_ATT, "call Loop_A$1",
                                     bytes, &size, &fixup, err, sizeof(err)),
          "x64 call label should assemble");
    check(size == 5, "x64 call size should be 5");
    check(fixup.kind == ASSEMBLAIR_FIXUP_X64_PLT32, "x64 call fixup kind should be PLT32");
    check(fixup.field_offset == 1, "x64 call field_offset");
    check(strcmp(fixup.symbol, "Loop_A$1") == 0, "x64 case-preserving symbol");

    /* Direct jmp/je/jne should produce PLT32; RIP-relative memory should produce REL32 */
    {
        AssemblairTargetFixup f2;
        uint8_t extra[ASSEMBLAIR_TARGET_INSN_CAP];
        unsigned s2 = 0;
        const char *plt_stmts[] = { "jmp ext", "je ext", "jne ext" };
        for (size_t i = 0; i < sizeof(plt_stmts) / sizeof(plt_stmts[0]); ++i) {
            check(assemblair_target_assemble(ASSEMBLAIR_TARGET_ATT, plt_stmts[i],
                                             extra, &s2, &f2, err, sizeof(err)),
                  "x64 direct branch should assemble");
            check(f2.kind == ASSEMBLAIR_FIXUP_X64_PLT32, "x64 direct branch should be PLT32");
            check(strcmp(f2.symbol, "ext") == 0, "x64 direct branch symbol");
        }
        check(assemblair_target_assemble(ASSEMBLAIR_TARGET_ATT, "movq foo(%rip), %rax",
                                         bytes, &s2, &f2, err, sizeof(err)),
              "x64 movq rip-rel should assemble");
        check(f2.kind == ASSEMBLAIR_FIXUP_X64_REL32, "x64 movq rip-rel should be REL32");
        check(strcmp(f2.symbol, "foo") == 0, "x64 movq rip-rel symbol");

        /* HolyC explicit [RIP+label+signed_addend] */
        check(assemblair_target_assemble(ASSEMBLAIR_TARGET_HOLYC, "LEA R9,[RIP+foo+17]",
                                         extra, &s2, &f2, err, sizeof(err)),
              "holyc lea rip-rel should assemble");
        check(s2 == 7 && f2.kind == ASSEMBLAIR_FIXUP_X64_REL32 &&
              f2.field_offset == 3 && f2.addend == 13 &&
              strcmp(f2.symbol, "foo") == 0,
              "holyc lea rip-rel metadata");
        check(assemblair_target_assemble(ASSEMBLAIR_TARGET_HOLYC, "MOV R11,[RIP+foo-17]",
                                         extra, &s2, &f2, err, sizeof(err)),
              "holyc mov load rip-rel should assemble");
        check(s2 == 7 && f2.kind == ASSEMBLAIR_FIXUP_X64_REL32 &&
              f2.field_offset == 3 && f2.addend == -21 &&
              strcmp(f2.symbol, "foo") == 0,
              "holyc mov load rip-rel metadata");
        check(assemblair_target_assemble(ASSEMBLAIR_TARGET_HOLYC, "MOV U32 [RIP+foo+4],0x12345678",
                                         extra, &s2, &f2, err, sizeof(err)),
              "holyc mov imm32 rip-rel should assemble");
        check(s2 == 10 && f2.kind == ASSEMBLAIR_FIXUP_X64_REL32 &&
              f2.field_offset == 2 && f2.addend == -4 &&
              strcmp(f2.symbol, "foo") == 0,
              "holyc mov imm32 rip-rel metadata");
        /* Exact INT32_MIN/MAX and overflow no-clobber on trailing-immediate store */
        uint8_t saved_extra[ASSEMBLAIR_TARGET_INSN_CAP];
        uint64_t pc_base = UINT64_C(0x100000000);
        uint64_t max_tgt = pc_base + f2.field_offset + (uint64_t)INT32_MAX - (uint64_t)f2.addend;
        uint64_t min_tgt = pc_base + f2.field_offset - (uint64_t)(-(int64_t)INT32_MIN) - (uint64_t)f2.addend;
        check(assemblair_target_apply_fixup(extra, s2, pc_base, max_tgt, &f2, err, sizeof(err)),
              "holyc rip-rel imm32 max boundary");
        check(get_le32(extra + f2.field_offset) == (uint32_t)INT32_MAX,
              "holyc rip-rel imm32 max value");
        memcpy(saved_extra, extra, s2);
        check(!assemblair_target_apply_fixup(extra, s2, pc_base, max_tgt + 1, &f2, err, sizeof(err)),
              "holyc rip-rel imm32 max+1 fail");
        check(memcmp(extra, saved_extra, s2) == 0,
              "holyc rip-rel imm32 max+1 no-clobber");
        check(assemblair_target_apply_fixup(extra, s2, pc_base, min_tgt, &f2, err, sizeof(err)),
              "holyc rip-rel imm32 min boundary");
        check(get_le32(extra + f2.field_offset) == (uint32_t)INT32_MIN,
              "holyc rip-rel imm32 min value");
        memcpy(saved_extra, extra, s2);
        check(!assemblair_target_apply_fixup(extra, s2, pc_base, min_tgt - 1, &f2, err, sizeof(err)),
              "holyc rip-rel imm32 min-1 fail");
        check(memcmp(extra, saved_extra, s2) == 0,
              "holyc rip-rel imm32 min-1 no-clobber");
    }

    /* Exact INT32_MAX / INT32_MIN boundaries */
    uint8_t patch[ASSEMBLAIR_TARGET_INSN_CAP];
    memcpy(patch, bytes, size);
    /* target - (insn_off + 1) + (-4) = INT32_MAX => target = INT32_MAX + 5 */
    uint64_t insn_off = 0x1000;
    uint64_t target_max = insn_off + fixup.field_offset + (uint64_t)INT32_MAX - (uint64_t)fixup.addend;
    check(assemblair_target_apply_fixup(patch, size, insn_off, target_max, &fixup, err, sizeof(err)),
          "x64 rel32 max boundary");
    check(get_le32(patch + 1) == (uint32_t)INT32_MAX, "x64 rel32 max value");

    /* max + 1 should fail */
    check(!assemblair_target_apply_fixup(patch, size, insn_off, target_max + 1, &fixup, err, sizeof(err)),
          "x64 rel32 max+1 should fail");
    check_contains(err, "range", "x64 rel32 max+1 err");

    /* Exact INT32_MIN boundary */
    uint64_t base = UINT64_C(0x100000000);
    uint64_t target_min = base + fixup.field_offset - (uint64_t)(-(int64_t)INT32_MIN) - (uint64_t)fixup.addend;
    check(assemblair_target_apply_fixup(patch, size, base, target_min, &fixup, err, sizeof(err)),
          "x64 rel32 min boundary");
    check(get_le32(patch + 1) == (uint32_t)INT32_MIN, "x64 rel32 min value");

    /* min - 1 should fail */
    check(!assemblair_target_apply_fixup(patch, size, base, target_min - 1, &fixup, err, sizeof(err)),
          "x64 rel32 min-1 should fail");
    check_contains(err, "range", "x64 rel32 min-1 err");

    /* Huge 64-bit delta overflow */
    check(!assemblair_target_apply_fixup(patch, size, 0, UINT64_MAX, &fixup, err, sizeof(err)),
          "x64 rel32 uint64_max delta should fail");
    check_contains(err, "range", "x64 rel32 uint64_max err");

    /* @PLT rejection */
    check(!assemblair_target_assemble(ASSEMBLAIR_TARGET_ATT, "call foo@PLT",
                                      bytes, &size, &fixup, err, sizeof(err)),
          "x64 @PLT should be rejected");
    check_contains(err, "@PLT", "x64 @PLT err");
    check(!assemblair_target_assemble(ASSEMBLAIR_TARGET_ATT, "call foo@PLT+7",
                                      bytes, &size, &fixup, err, sizeof(err)),
          "x64 @PLT+7 should be rejected");
    check_contains(err, "@PLT", "x64 @PLT+7 err");
}

static void test_aarch64(void) {
    uint8_t bytes[ASSEMBLAIR_TARGET_INSN_CAP];
    unsigned size = 0;
    AssemblairTargetFixup fixup;
    char err[256];

    /* One-statement API must still reject labels without mutating *word */
    uint32_t sentinel = 0xdeadbeefu;
    check(!assemblair_aarch64("b loop", &sentinel), "aarch64 single-stmt rejects label");
    check(sentinel == 0xdeadbeefu, "aarch64 single-stmt preserves *word");

    /* Failure in _ex must not mutate *word or *fixup */
    memset(&fixup, 0x5a, sizeof(fixup));
    AssemblairTargetFixup saved_fixup = fixup;
    check(!assemblair_aarch64_ex("b loop, extra", &sentinel, &fixup, err, sizeof(err)),
          "aarch64_ex rejects trailing garbage");
    check(sentinel == 0xdeadbeefu, "aarch64_ex preserves *word on trailing garbage");
    check(memcmp(&fixup, &saved_fixup, sizeof(fixup)) == 0, "aarch64_ex preserves *fixup on trailing garbage");

    check(!assemblair_aarch64_ex("b #2", &sentinel, &fixup, err, sizeof(err)),
          "aarch64_ex rejects misaligned numeric");
    check_contains(err, "aligned", "aarch64 misaligned numeric err");
    check(sentinel == 0xdeadbeefu, "aarch64_ex preserves *word on misaligned numeric");
    check(memcmp(&fixup, &saved_fixup, sizeof(fixup)) == 0, "aarch64_ex preserves *fixup on misaligned numeric");

    /* Case-preserving labels */
    check(assemblair_target_assemble(ASSEMBLAIR_TARGET_AARCH64, "b .Lfoo",
                                     bytes, &size, &fixup, err, sizeof(err)),
          "aarch64 b .Lfoo");
    check(size == 4 && fixup.kind == ASSEMBLAIR_FIXUP_AARCH64_BRANCH26, "aarch64 branch26 kind");
    check(strcmp(fixup.symbol, ".Lfoo") == 0, "aarch64 .Lfoo symbol");

    /* BRANCH26 exact min/max */
    const int64_t b26_min = -134217728;
    const int64_t b26_max = 134217724;
    uint8_t buf[4];

    memcpy(buf, bytes, 4);
    check(assemblair_aarch64_apply_fixup(buf, 4, b26_min, ASSEMBLAIR_FIXUP_AARCH64_BRANCH26, err, sizeof(err)),
          "aarch64 branch26 min");
    check(get_le32(buf) == (0x14000000u | arm_scaled_disp(b26_min, 26)), "aarch64 branch26 min bits");

    memcpy(buf, bytes, 4);
    check(assemblair_aarch64_apply_fixup(buf, 4, b26_max, ASSEMBLAIR_FIXUP_AARCH64_BRANCH26, err, sizeof(err)),
          "aarch64 branch26 max");
    check(get_le32(buf) == (0x14000000u | arm_scaled_disp(b26_max, 26)), "aarch64 branch26 max bits");

    check(!assemblair_aarch64_apply_fixup(buf, 4, b26_min - 4, ASSEMBLAIR_FIXUP_AARCH64_BRANCH26, err, sizeof(err)),
          "aarch64 branch26 min-4 fail");
    check_contains(err, "range", "aarch64 branch26 min-4 err");
    check(!assemblair_aarch64_apply_fixup(buf, 4, b26_max + 4, ASSEMBLAIR_FIXUP_AARCH64_BRANCH26, err, sizeof(err)),
          "aarch64 branch26 max+4 fail");
    check_contains(err, "range", "aarch64 branch26 max+4 err");

    /* Overflow via target_fixup checked_delta */
    check(!assemblair_target_apply_fixup(buf, 4, 0, UINT64_MAX, &fixup, err, sizeof(err)),
          "aarch64 huge delta overflow");
    check_contains(err, "range", "aarch64 huge delta err");

    /* Misalignment */
    const int64_t bad_align[] = {1, 2, -2, 3};
    for (size_t i = 0; i < sizeof(bad_align) / sizeof(bad_align[0]); ++i) {
        check(!assemblair_aarch64_apply_fixup(buf, 4, bad_align[i], ASSEMBLAIR_FIXUP_AARCH64_BRANCH26, err, sizeof(err)),
              "aarch64 branch26 misalign fail");
        check_contains(err, "aligned", "aarch64 branch26 misalign err");
    }

    /* CALL26 (bl) distinct from BRANCH26 (b), exact min/max/misalign */
    check(assemblair_target_assemble(ASSEMBLAIR_TARGET_AARCH64, "bl ext_fn",
                                     bytes, &size, &fixup, err, sizeof(err)),
          "aarch64 bl ext_fn");
    check(size == 4 && fixup.kind == ASSEMBLAIR_FIXUP_AARCH64_CALL26, "aarch64 call26 kind");
    check(strcmp(fixup.symbol, "ext_fn") == 0, "aarch64 ext_fn symbol");
    check(get_le32(bytes) == 0x94000000u, "aarch64 bl placeholder bits");

    memcpy(buf, bytes, 4);
    check(assemblair_aarch64_apply_fixup(buf, 4, b26_min, ASSEMBLAIR_FIXUP_AARCH64_CALL26, err, sizeof(err)),
          "aarch64 call26 min");
    check(get_le32(buf) == (0x94000000u | arm_scaled_disp(b26_min, 26)), "aarch64 call26 min bits");

    memcpy(buf, bytes, 4);
    check(assemblair_aarch64_apply_fixup(buf, 4, b26_max, ASSEMBLAIR_FIXUP_AARCH64_CALL26, err, sizeof(err)),
          "aarch64 call26 max");
    check(get_le32(buf) == (0x94000000u | arm_scaled_disp(b26_max, 26)), "aarch64 call26 max bits");

    check(!assemblair_aarch64_apply_fixup(buf, 4, b26_min - 4, ASSEMBLAIR_FIXUP_AARCH64_CALL26, err, sizeof(err)),
          "aarch64 call26 min-4 fail");
    check_contains(err, "range", "aarch64 call26 min-4 err");
    check(!assemblair_aarch64_apply_fixup(buf, 4, b26_max + 4, ASSEMBLAIR_FIXUP_AARCH64_CALL26, err, sizeof(err)),
          "aarch64 call26 max+4 fail");
    check_contains(err, "range", "aarch64 call26 max+4 err");
    for (size_t i = 0; i < sizeof(bad_align) / sizeof(bad_align[0]); ++i) {
        check(!assemblair_aarch64_apply_fixup(buf, 4, bad_align[i], ASSEMBLAIR_FIXUP_AARCH64_CALL26, err, sizeof(err)),
              "aarch64 call26 misalign fail");
        check_contains(err, "aligned", "aarch64 call26 misalign err");
    }

    /* COND19 exact min/max */
    check(assemblair_target_assemble(ASSEMBLAIR_TARGET_AARCH64, "b.eq Loop_A$1",
                                     bytes, &size, &fixup, err, sizeof(err)),
          "aarch64 b.eq label");
    check(fixup.kind == ASSEMBLAIR_FIXUP_AARCH64_COND19, "aarch64 cond19 kind");
    check(strcmp(fixup.symbol, "Loop_A$1") == 0, "aarch64 Loop_A$1 symbol");

    const int64_t c19_min = -1048576;
    const int64_t c19_max = 1048572;
    memcpy(buf, bytes, 4);
    check(assemblair_aarch64_apply_fixup(buf, 4, c19_min, ASSEMBLAIR_FIXUP_AARCH64_COND19, err, sizeof(err)),
          "aarch64 cond19 min");
    check(get_le32(buf) == (0x54000000u | (arm_scaled_disp(c19_min, 19) << 5)), "aarch64 cond19 min bits");

    memcpy(buf, bytes, 4);
    check(assemblair_aarch64_apply_fixup(buf, 4, c19_max, ASSEMBLAIR_FIXUP_AARCH64_COND19, err, sizeof(err)),
          "aarch64 cond19 max");
    check(get_le32(buf) == (0x54000000u | (arm_scaled_disp(c19_max, 19) << 5)), "aarch64 cond19 max bits");

    check(!assemblair_aarch64_apply_fixup(buf, 4, c19_min - 4, ASSEMBLAIR_FIXUP_AARCH64_COND19, err, sizeof(err)),
          "aarch64 cond19 min-4 fail");
    check_contains(err, "range", "aarch64 cond19 min-4 err");
    check(!assemblair_aarch64_apply_fixup(buf, 4, c19_max + 4, ASSEMBLAIR_FIXUP_AARCH64_COND19, err, sizeof(err)),
          "aarch64 cond19 max+4 fail");
    check_contains(err, "range", "aarch64 cond19 max+4 err");
}

static void test_rv64(void) {
    uint8_t bytes[ASSEMBLAIR_TARGET_INSN_CAP];
    unsigned size = 0;
    AssemblairTargetFixup fixup;
    char err[256];

    /* One-statement API must still reject labels without mutating *word */
    uint32_t sentinel = 0xcafebabeu;
    check(!assemblair_rv64("jal ra, loop", &sentinel), "rv64 single-stmt rejects label");
    check(sentinel == 0xcafebabeu, "rv64 single-stmt preserves *word");

    /* Failure in _ex must not mutate *word or *fixup */
    memset(&fixup, 0xa5, sizeof(fixup));
    AssemblairTargetFixup saved_fixup = fixup;
    check(!assemblair_rv64_ex("jal ra, loop, extra", &sentinel, &fixup, err, sizeof(err)),
          "rv64_ex rejects trailing garbage");
    check(sentinel == 0xcafebabeu, "rv64_ex preserves *word on trailing garbage");
    check(memcmp(&fixup, &saved_fixup, sizeof(fixup)) == 0, "rv64_ex preserves *fixup on trailing garbage");

    check(!assemblair_rv64_ex("beq a0, a1, 3", &sentinel, &fixup, err, sizeof(err)),
          "rv64_ex rejects misaligned numeric");
    check_contains(err, "aligned", "rv64 misaligned numeric err");
    check(sentinel == 0xcafebabeu, "rv64_ex preserves *word on misaligned numeric");
    check(memcmp(&fixup, &saved_fixup, sizeof(fixup)) == 0, "rv64_ex preserves *fixup on misaligned numeric");

    /* BRANCH13 exact min/max */
    check(assemblair_target_assemble(ASSEMBLAIR_TARGET_RV64, "beq a0, a1, Loop_A$1",
                                     bytes, &size, &fixup, err, sizeof(err)),
          "rv64 beq label");
    check(size == 4 && fixup.kind == ASSEMBLAIR_FIXUP_RV64_BRANCH13, "rv64 branch13 kind");
    check(strcmp(fixup.symbol, "Loop_A$1") == 0, "rv64 Loop_A$1 symbol");

    const int64_t b13_min = -4096;
    const int64_t b13_max = 4094;
    uint8_t buf[4];

    memcpy(buf, bytes, 4);
    check(assemblair_rv64_apply_fixup(buf, 4, b13_min, ASSEMBLAIR_FIXUP_RV64_BRANCH13, err, sizeof(err)),
          "rv64 branch13 min");
    check(get_le32(buf) == rv_branch_cmp(0, 10, 11, (int)b13_min), "rv64 branch13 min bits");

    memcpy(buf, bytes, 4);
    check(assemblair_rv64_apply_fixup(buf, 4, b13_max, ASSEMBLAIR_FIXUP_RV64_BRANCH13, err, sizeof(err)),
          "rv64 branch13 max");
    check(get_le32(buf) == rv_branch_cmp(0, 10, 11, (int)b13_max), "rv64 branch13 max bits");

    check(!assemblair_rv64_apply_fixup(buf, 4, b13_min - 2, ASSEMBLAIR_FIXUP_RV64_BRANCH13, err, sizeof(err)),
          "rv64 branch13 min-2 fail");
    check_contains(err, "range", "rv64 branch13 min-2 err");
    check(!assemblair_rv64_apply_fixup(buf, 4, b13_max + 2, ASSEMBLAIR_FIXUP_RV64_BRANCH13, err, sizeof(err)),
          "rv64 branch13 max+2 fail");
    check_contains(err, "range", "rv64 branch13 max+2 err");

    /* Overflow via target_fixup checked_delta */
    check(!assemblair_target_apply_fixup(buf, 4, 0, UINT64_MAX, &fixup, err, sizeof(err)),
          "rv64 huge delta overflow");
    check_contains(err, "range", "rv64 huge delta err");

    /* Misalignment */
    const int64_t bad_align[] = {1, -1, 3};
    for (size_t i = 0; i < sizeof(bad_align) / sizeof(bad_align[0]); ++i) {
        check(!assemblair_rv64_apply_fixup(buf, 4, bad_align[i], ASSEMBLAIR_FIXUP_RV64_BRANCH13, err, sizeof(err)),
              "rv64 branch13 misalign fail");
        check_contains(err, "aligned", "rv64 branch13 misalign err");
    }

    /* JAL21 exact min/max */
    check(assemblair_target_assemble(ASSEMBLAIR_TARGET_RV64, "jal ra, .Lfoo",
                                     bytes, &size, &fixup, err, sizeof(err)),
          "rv64 jal .Lfoo");
    check(size == 4 && fixup.kind == ASSEMBLAIR_FIXUP_RV64_JAL21, "rv64 jal21 kind");
    check(strcmp(fixup.symbol, ".Lfoo") == 0, "rv64 .Lfoo symbol");

    const int64_t j21_min = -1048576;
    const int64_t j21_max = 1048574;
    memcpy(buf, bytes, 4);
    check(assemblair_rv64_apply_fixup(buf, 4, j21_min, ASSEMBLAIR_FIXUP_RV64_JAL21, err, sizeof(err)),
          "rv64 jal21 min");
    check(get_le32(buf) == rv_jal(1, j21_min), "rv64 jal21 min bits");

    memcpy(buf, bytes, 4);
    check(assemblair_rv64_apply_fixup(buf, 4, j21_max, ASSEMBLAIR_FIXUP_RV64_JAL21, err, sizeof(err)),
          "rv64 jal21 max");
    check(get_le32(buf) == rv_jal(1, j21_max), "rv64 jal21 max bits");

    check(!assemblair_rv64_apply_fixup(buf, 4, j21_min - 2, ASSEMBLAIR_FIXUP_RV64_JAL21, err, sizeof(err)),
          "rv64 jal21 min-2 fail");
    check_contains(err, "range", "rv64 jal21 min-2 err");
    check(!assemblair_rv64_apply_fixup(buf, 4, j21_max + 2, ASSEMBLAIR_FIXUP_RV64_JAL21, err, sizeof(err)),
          "rv64 jal21 max+2 fail");
    check_contains(err, "range", "rv64 jal21 max+2 err");
}

static void test_s390x(void) {
    uint8_t bytes[ASSEMBLAIR_TARGET_INSN_CAP], saved[ASSEMBLAIR_TARGET_INSN_CAP];
    unsigned n;
    AssemblairTargetFixup f;
    char err[128];
    const uint64_t base = UINT64_C(0x100000000);
    check(assemblair_target_assemble(ASSEMBLAIR_TARGET_S390X, "brc 8,.Case-2", bytes, &n,
                                     &f, err, sizeof err), "s390x short local target");
    check(n == 4 && f.kind == ASSEMBLAIR_FIXUP_S390X_PC16DBL && f.field_offset == 2 &&
          f.addend == -2 && !strcmp(f.symbol, ".Case"), "s390x short fixup metadata");
    check(assemblair_target_apply_fixup(bytes, n, base, base - 65534, &f, err, sizeof err),
          "s390x short min");
    check(!memcmp(bytes, "\xa7\x84\x80\x00", 4), "s390x short min exact bytes");
    check(assemblair_target_apply_fixup(bytes, n, base, base + 65536, &f, err, sizeof err),
          "s390x short max");
    check(!memcmp(bytes, "\xa7\x84\x7f\xff", 4), "s390x short max exact bytes");
    memcpy(saved, bytes, n);
    check(!assemblair_target_apply_fixup(bytes, n, base, base + 65538, &f, err, sizeof err),
          "s390x short overflow");
    check(!assemblair_target_apply_fixup(bytes, n, base, base + 1, &f, err, sizeof err),
          "s390x odd short displacement");
    check(!memcmp(bytes, saved, n), "s390x reject does not write");

    check(assemblair_target_assemble(ASSEMBLAIR_TARGET_S390X, "larl %r13,.Lend+2", bytes, &n,
                                     &f, err, sizeof err), "s390x long local target");
    check(n == 6 && f.kind == ASSEMBLAIR_FIXUP_S390X_PC32DBL && f.addend == 2,
          "s390x long fixup metadata");
    check(assemblair_target_apply_fixup(bytes, n, base + 2, 0, &f, err, sizeof err),
          "s390x long min");
    check(!memcmp(bytes, "\xc0\xd0\x80\x00\x00\x00", 6), "s390x long min exact bytes");
    check(assemblair_target_apply_fixup(bytes, n, 4, base, &f, err, sizeof err),
          "s390x long max");
    check(!memcmp(bytes, "\xc0\xd0\x7f\xff\xff\xff", 6), "s390x long max exact bytes");
    memcpy(saved, bytes, n);
    check(!assemblair_target_apply_fixup(bytes, n, 2, base, &f, err, sizeof err),
          "s390x long overflow");
    check(!assemblair_target_apply_fixup(bytes, n, 0, UINT64_MAX, &f, err, sizeof err),
          "s390x exact delta overflow");
    check(!assemblair_target_apply_fixup(bytes, n - 1, base, base, &f, err, sizeof err),
          "s390x invalid size");
    f.field_offset = 1;
    check(!assemblair_target_apply_fixup(bytes, n, base, base, &f, err, sizeof err),
          "s390x invalid field offset");
    check(!memcmp(bytes, saved, n), "s390x unpatched long bytes after failures");
}

static void test_e2k_pcrel(void) {
    uint8_t bytes[ASSEMBLAIR_TARGET_INSN_CAP], original[ASSEMBLAIR_TARGET_INSN_CAP];
    AssemblairTargetFixup fixup;
    unsigned size;
    char err[256];
    check(assemblair_target_assemble(ASSEMBLAIR_TARGET_E2K, "ibranch .Lloop ? %pred2",
                                      bytes, &size, &fixup, err, sizeof(err)),
          "E2K symbolic branch");
    check(size==16 && fixup.kind==ASSEMBLAIR_FIXUP_E2K_PCREL28 &&
          !strcmp(fixup.symbol,".Lloop"),"E2K local label kind and spelling");
    memcpy(original,bytes,size);
    const uint64_t start=UINT64_C(0x40000000);
    check(assemblair_target_apply_fixup(bytes,size,start,0,&fixup,err,sizeof(err)),
          "E2K minimum signed displacement");
    check(get_le32(bytes+8)==0x08000000 && get_le32(bytes+4)==get_le32(original+4),
          "E2K branch delta written without touching condition");
    check(assemblair_target_apply_fixup(bytes,size,start,start+start-8,&fixup,err,sizeof(err)),
          "E2K maximum signed displacement");
    check(get_le32(bytes+8)==0x07ffffff,"E2K maximum signed bits");
    memcpy(original,bytes,size);
    const uint64_t rejected[]={ start+1, 0x80000000, UINT64_MAX };
    for (unsigned i=0;i<sizeof rejected/sizeof rejected[0];++i) {
        check(!assemblair_target_apply_fixup(bytes,size,start,rejected[i],&fixup,err,sizeof(err)),
              "E2K rejects misaligned or out-of-range fixup");
        check(!memcmp(bytes,original,size),"E2K failed fixup preserves bytes");
    }
    check(!assemblair_e2k_apply_fixup(bytes,size-8,8,err,sizeof(err)),
          "E2K rejects truncated packet");
    check(!memcmp(bytes,original,size),"E2K truncated fixup preserves bytes");
    check(assemblair_target_assemble(ASSEMBLAIR_TARGET_E2K, "return %ctpr3",
                                      bytes, &size, &fixup, err, sizeof(err)),
          "E2K return packet");
    check(!assemblair_e2k_apply_fixup(bytes,size,8,err,sizeof(err)) &&
          get_le32(bytes+4)==0xf0000000,"E2K fixup cannot rewrite a return packet");
}

static void test_external_reloc_supported(void) {
    char err[256];
    uint64_t rel_off = 0;
    int64_t addend = 0;

    /* NULL argument checks */
    AssemblairTargetFixup f = { 0 };
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_ATT, NULL, 5, 0, &rel_off, &addend, err, sizeof(err)),
          "null fixup rejected");
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_ATT, &f, 5, 0, NULL, &addend, err, sizeof(err)),
          "null out_reloc_off rejected");
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_ATT, &f, 5, 0, &rel_off, NULL, err, sizeof(err)),
          "null out_addend rejected");

    /* x86-64 ATT & HolyC */
    AssemblairTargetFixup x64_plt = { .kind = ASSEMBLAIR_FIXUP_X64_PLT32, .field_offset = 1, .addend = -4 };
    check(assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_ATT, &x64_plt, 5, 16, &rel_off, &addend, err, sizeof(err)),
          "x64 att plt32 supported");
    check(rel_off == 17 && addend == -4, "x64 att plt32 out values");
    x64_plt.addend = 3;
    check(assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_HOLYC, &x64_plt, 5, 10, &rel_off, &addend, err, sizeof(err)),
          "x64 holyc plt32 supported");
    check(rel_off == 11 && addend == 3, "x64 holyc plt32 out values");
    /* Invalid x64 field offset / size / overflow */
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_ATT, &x64_plt, 3, 0, &rel_off, &addend, err, sizeof(err)),
          "x64 plt32 insn_size < 4 rejected");
    x64_plt.field_offset = 2;
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_ATT, &x64_plt, 5, 0, &rel_off, &addend, err, sizeof(err)),
          "x64 plt32 field_offset oob rejected");
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_ATT, &x64_plt, 6, UINT64_MAX, &rel_off, &addend, err, sizeof(err)),
          "x64 plt32 insn_off overflow rejected");
    /* Unsupported x64 kinds */
    AssemblairTargetFixup x64_rel = { .kind = ASSEMBLAIR_FIXUP_X64_REL32, .field_offset = 3, .addend = -4 };
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_ATT, &x64_rel, 7, 0, &rel_off, &addend, err, sizeof(err)),
          "x64 rel32 rejected for external");
    check_contains(err, "RIP-relative", "x64 rel32 external err");
    AssemblairTargetFixup x64_bad = { .kind = ASSEMBLAIR_FIXUP_AARCH64_BRANCH26 };
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_ATT, &x64_bad, 5, 0, &rel_off, &addend, err, sizeof(err)),
          "x64 foreign fixup kind rejected");

    /* AArch64 */
    AssemblairTargetFixup a64_b = { .kind = ASSEMBLAIR_FIXUP_AARCH64_BRANCH26, .field_offset = 0, .addend = 0 };
    check(assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_AARCH64, &a64_b, 4, 8, &rel_off, &addend, err, sizeof(err)),
          "aarch64 branch26 supported");
    check(rel_off == 8 && addend == 0, "aarch64 branch26 out values");
    AssemblairTargetFixup a64_bl = { .kind = ASSEMBLAIR_FIXUP_AARCH64_CALL26, .field_offset = 0, .addend = 0 };
    check(assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_AARCH64, &a64_bl, 4, 12, &rel_off, &addend, err, sizeof(err)),
          "aarch64 call26 supported");
    check(rel_off == 12 && addend == 0, "aarch64 call26 out values");
    /* AArch64 invalid size/offset/addend/align */
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_AARCH64, &a64_bl, 5, 0, &rel_off, &addend, err, sizeof(err)),
          "aarch64 insn_size != 4 rejected");
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_AARCH64, &a64_bl, 4, 2, &rel_off, &addend, err, sizeof(err)),
          "aarch64 misaligned insn_off rejected");
    a64_bl.addend = 4;
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_AARCH64, &a64_bl, 4, 0, &rel_off, &addend, err, sizeof(err)),
          "aarch64 nonzero addend rejected");
    a64_bl.addend = 0;
    a64_bl.field_offset = 1;
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_AARCH64, &a64_bl, 4, 0, &rel_off, &addend, err, sizeof(err)),
          "aarch64 nonzero field_offset rejected");
    /* AArch64 unsupported kinds */
    AssemblairTargetFixup a64_cond = { .kind = ASSEMBLAIR_FIXUP_AARCH64_COND19 };
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_AARCH64, &a64_cond, 4, 0, &rel_off, &addend, err, sizeof(err)),
          "aarch64 cond19 rejected for external");
    check_contains(err, "conditional branch", "aarch64 cond19 external err");
    AssemblairTargetFixup a64_bad = { .kind = ASSEMBLAIR_FIXUP_RV64_JAL21 };
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_AARCH64, &a64_bad, 4, 0, &rel_off, &addend, err, sizeof(err)),
          "aarch64 foreign fixup kind rejected");

    /* RV64 */
    AssemblairTargetFixup rv_jal = { .kind = ASSEMBLAIR_FIXUP_RV64_JAL21, .field_offset = 0, .addend = 0 };
    check(assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_RV64, &rv_jal, 4, 16, &rel_off, &addend, err, sizeof(err)),
          "rv64 jal21 supported");
    check(rel_off == 16 && addend == 0, "rv64 jal21 out values");
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_RV64, &rv_jal, 2, 0, &rel_off, &addend, err, sizeof(err)),
          "rv64 insn_size != 4 rejected");
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_RV64, &rv_jal, 4, 2, &rel_off, &addend, err, sizeof(err)),
          "rv64 misaligned insn_off rejected");
    rv_jal.addend = 4;
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_RV64, &rv_jal, 4, 0, &rel_off, &addend, err, sizeof(err)),
          "rv64 nonzero addend rejected");
    rv_jal.addend = 0;
    rv_jal.field_offset = 1;
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_RV64, &rv_jal, 4, 0, &rel_off, &addend, err, sizeof(err)),
          "rv64 nonzero field_offset rejected");
    AssemblairTargetFixup rv_br = { .kind = ASSEMBLAIR_FIXUP_RV64_BRANCH13 };
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_RV64, &rv_br, 4, 0, &rel_off, &addend, err, sizeof(err)),
          "rv64 branch13 rejected for external");
    check_contains(err, "conditional branch", "rv64 branch13 external err");
    AssemblairTargetFixup rv_bad = { .kind = ASSEMBLAIR_FIXUP_X64_PLT32 };
    check(!assemblair_target_external_reloc_supported(ASSEMBLAIR_TARGET_RV64, &rv_bad, 4, 0, &rel_off, &addend, err, sizeof(err)),
          "rv64 foreign fixup kind rejected");

    /* Invalid target */
    check(!assemblair_target_external_reloc_supported((AssemblairTarget)99, &rv_jal, 4, 0, &rel_off, &addend, err, sizeof(err)),
          "invalid target rejected");
}

int main(void) {
    test_x64_rel32();
    test_aarch64();
    test_rv64();
    test_s390x();
    test_e2k_pcrel();
    test_external_reloc_supported();
    printf("test_fixup_hooks: PASS\n");
    return 0;
}
