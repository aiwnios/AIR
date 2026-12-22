#include "source.h"
#include "assemblair.h"
#include "targets.h"
#include <limits.h>
#include <stdio.h>
#include <string.h>

static void set_err(char *err, size_t err_cap, const char *msg) {
    if (err && err_cap) snprintf(err, err_cap, "%s", msg);
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

/* Compute (target_off - base_off + addend) in exact Z without __int128. */
static bool checked_delta(uint64_t target_off, uint64_t base_off,
                          int64_t addend, int64_t *out) {
    if (target_off >= base_off) {
        uint64_t diff = target_off - base_off;
        if (addend >= 0) {
            uint64_t a = (uint64_t)addend;
            if (diff > (uint64_t)INT64_MAX - a) return false;
            *out = (int64_t)(diff + a);
            return true;
        }
        uint64_t a = UINT64_C(0) - (uint64_t)addend;
        if (diff >= a) {
            uint64_t r = diff - a;
            if (r > (uint64_t)INT64_MAX) return false;
            *out = (int64_t)r;
            return true;
        }
        uint64_t mag = a - diff;
        if (mag > (uint64_t)INT64_MAX + 1u) return false;
        *out = (mag == (uint64_t)INT64_MAX + 1u) ? INT64_MIN : -(int64_t)mag;
        return true;
    }
    uint64_t neg = base_off - target_off;
    if (addend >= 0) {
        uint64_t a = (uint64_t)addend;
        if (a >= neg) {
            uint64_t r = a - neg;
            if (r > (uint64_t)INT64_MAX) return false;
            *out = (int64_t)r;
            return true;
        }
        uint64_t mag = neg - a;
        if (mag > (uint64_t)INT64_MAX + 1u) return false;
        *out = (mag == (uint64_t)INT64_MAX + 1u) ? INT64_MIN : -(int64_t)mag;
        return true;
    }
    uint64_t a = UINT64_C(0) - (uint64_t)addend;
    if (neg > (uint64_t)INT64_MAX + 1u - a) return false;
    uint64_t mag = neg + a;
    *out = (mag == (uint64_t)INT64_MAX + 1u) ? INT64_MIN : -(int64_t)mag;
    return true;
}

bool assemblair_target_assemble(AssemblairTarget target, const char *stmt,
                                uint8_t bytes[ASSEMBLAIR_TARGET_INSN_CAP], unsigned *size,
                                AssemblairTargetFixup *fixup,
                                char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!stmt || !bytes || !size || !fixup) {
        set_err(err, err_cap, "invalid argument to target assembler");
        return false;
    }
    memset(fixup, 0, sizeof(*fixup));
    *size = 0;

    switch (target) {
    case ASSEMBLAIR_TARGET_ATT:
    case ASSEMBLAIR_TARGET_HOLYC: {
        AssemblairDialect dialect =
            (target == ASSEMBLAIR_TARGET_ATT) ? ASSEMBLAIR_ATT : ASSEMBLAIR_HOLYC_X64;
        AssemblairInsn insn;
        AssemblairStatus st = assemblair_parse(dialect, stmt, &insn);
        if (st == ASSEMBLAIR_BAD_INPUT) {
            set_err(err, err_cap, "malformed instruction");
            return false;
        }
        if (st == ASSEMBLAIR_UNSUPPORTED) {
            set_err(err, err_cap, "unsupported instruction");
            return false;
        }
        if (st != ASSEMBLAIR_OK) {
            set_err(err, err_cap, "failed to parse instruction");
            return false;
        }
        if (insn.opcode >= ASSEMBLAIR_CALL && insn.opcode <= ASSEMBLAIR_JNE &&
            insn.count >= 1 && insn.arg[0].kind == ASSEMBLAIR_SYMBOL &&
            insn.arg[0].symbol.plt) {
            set_err(err, err_cap, "external @PLT relocation is not supported in source mode");
            return false;
        }
        AssemblairCode code;
        st = assemblair_encode(&insn, &code);
        if (st == ASSEMBLAIR_BAD_INPUT) {
            set_err(err, err_cap, "malformed instruction");
            return false;
        }
        if (st == ASSEMBLAIR_UNSUPPORTED) {
            set_err(err, err_cap, "unsupported instruction");
            return false;
        }
        if (st != ASSEMBLAIR_OK || code.size > ASSEMBLAIR_INSN_CAP) {
            set_err(err, err_cap, "failed to encode instruction");
            return false;
        }
        memcpy(bytes, code.bytes, code.size);
        *size = code.size;
        if (code.fixup.kind != ASSEMBLAIR_NO_FIXUP) {
            if (code.fixup.kind == ASSEMBLAIR_PLT_REL32) {
                fixup->kind = ASSEMBLAIR_FIXUP_X64_PLT32;
            } else if (code.fixup.kind == ASSEMBLAIR_PC_REL32) {
                fixup->kind = ASSEMBLAIR_FIXUP_X64_REL32;
            } else {
                set_err(err, err_cap, "unsupported x86-64 fixup kind");
                return false;
            }
            fixup->field_offset = code.fixup.offset;
            fixup->addend = code.fixup.addend;
            memcpy(fixup->symbol, code.fixup.symbol, ASSEMBLAIR_NAME_CAP);
            fixup->symbol[ASSEMBLAIR_NAME_CAP - 1] = '\0';
        }
        return true;
    }
    case ASSEMBLAIR_TARGET_AARCH64: {
        uint32_t word = 0;
        if (!assemblair_aarch64_ex(stmt, &word, fixup, err, err_cap)) {
            if (err && err_cap && !err[0]) set_err(err, err_cap, "invalid AArch64 instruction");
            return false;
        }
        put_le32(bytes, word);
        *size = 4;
        return true;
    }
    case ASSEMBLAIR_TARGET_S390X:
        return assemblair_s390x(stmt, bytes, size, fixup, err, err_cap);
    case ASSEMBLAIR_TARGET_RV64: {
        uint32_t word = 0;
        if (!assemblair_rv64_ex(stmt, &word, fixup, err, err_cap)) {
            if (err && err_cap && !err[0]) set_err(err, err_cap, "invalid RV64 instruction");
            return false;
        }
        put_le32(bytes, word);
        *size = 4;
        return true;
    }
    case ASSEMBLAIR_TARGET_E2K:
        return assemblair_e2k(stmt,bytes,size,fixup,err,err_cap);
    }
    set_err(err, err_cap, "unsupported target");
    return false;
}

bool assemblair_target_apply_fixup(uint8_t *insn_bytes, unsigned insn_size,
                                   uint64_t insn_off, uint64_t target_off,
                                   const AssemblairTargetFixup *fixup,
                                   char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!insn_bytes || !fixup) {
        set_err(err, err_cap, "invalid fixup argument");
        return false;
    }
    switch (fixup->kind) {
    case ASSEMBLAIR_FIXUP_X64_REL32:
    case ASSEMBLAIR_FIXUP_X64_PLT32: {
        if (insn_size < 4 || fixup->field_offset > insn_size - 4) {
            set_err(err, err_cap, "invalid x86-64 fixup field offset");
            return false;
        }
        if (insn_off > UINT64_MAX - fixup->field_offset) {
            set_err(err, err_cap, "branch/PC-relative displacement out of signed 32-bit range");
            return false;
        }
        int64_t delta = 0;
        if (!checked_delta(target_off, insn_off + fixup->field_offset, fixup->addend, &delta) ||
            delta < INT32_MIN || delta > INT32_MAX) {
            set_err(err, err_cap, "branch/PC-relative displacement out of signed 32-bit range");
            return false;
        }
        put_le32(insn_bytes + fixup->field_offset, (uint32_t)(int32_t)delta);
        return true;
    }
    case ASSEMBLAIR_FIXUP_AARCH64_BRANCH26:
    case ASSEMBLAIR_FIXUP_AARCH64_CALL26:
    case ASSEMBLAIR_FIXUP_AARCH64_COND19: {
        int64_t delta = 0;
        if (!checked_delta(target_off, insn_off, fixup->addend, &delta)) {
            set_err(err, err_cap, "branch offset out of signed range");
            return false;
        }
        return assemblair_aarch64_apply_fixup(insn_bytes, insn_size, delta, fixup->kind, err, err_cap);
    }
    case ASSEMBLAIR_FIXUP_E2K_PCREL28: {
        int64_t delta=0;
        if (!checked_delta(target_off, insn_off, fixup->addend, &delta)) {
            set_err(err,err_cap,"E2K bundle target out of signed range");
            return false;
        }
        return assemblair_e2k_apply_fixup(insn_bytes,insn_size,delta,err,err_cap);
    }
    case ASSEMBLAIR_FIXUP_RV64_BRANCH13:
    case ASSEMBLAIR_FIXUP_RV64_JAL21: {
        int64_t delta = 0;
        if (!checked_delta(target_off, insn_off, fixup->addend, &delta)) {
            set_err(err, err_cap, "branch offset out of signed range");
            return false;
        }
        return assemblair_rv64_apply_fixup(insn_bytes, insn_size, delta, fixup->kind, err, err_cap);
    }
    case ASSEMBLAIR_FIXUP_S390X_PC16DBL:
    case ASSEMBLAIR_FIXUP_S390X_PC32DBL: {
        int64_t delta = 0;
        if (fixup->field_offset != 2 ||
            !checked_delta(target_off, insn_off, fixup->addend, &delta)) {
            set_err(err, err_cap, "invalid s390x fixup field or displacement out of range");
            return false;
        }
        return assemblair_s390x_apply_fixup(insn_bytes, insn_size, delta, fixup->kind, err, err_cap);
    }
    case ASSEMBLAIR_FIXUP_NONE:
        return true;
    }
    set_err(err, err_cap, "unsupported fixup kind");
    return false;
}

bool assemblair_target_external_reloc_supported(AssemblairTarget target,
                                                const AssemblairTargetFixup *fixup,
                                                unsigned insn_size,
                                                uint64_t insn_off,
                                                uint64_t *out_reloc_off,
                                                int64_t *out_addend,
                                                char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!fixup || !out_reloc_off || !out_addend) {
        set_err(err, err_cap, "invalid argument to external relocation check");
        return false;
    }
    switch (target) {
    case ASSEMBLAIR_TARGET_ATT:
    case ASSEMBLAIR_TARGET_HOLYC:
        if (fixup->kind == ASSEMBLAIR_FIXUP_X64_PLT32) {
            if (insn_size < 4 || fixup->field_offset > insn_size - 4) {
                set_err(err, err_cap, "invalid x86-64 relocation field offset");
                return false;
            }
            if (insn_off > UINT64_MAX - fixup->field_offset) {
                set_err(err, err_cap, "relocation offset overflow");
                return false;
            }
            *out_reloc_off = insn_off + fixup->field_offset;
            *out_addend = fixup->addend;
            return true;
        }
        if (fixup->kind == ASSEMBLAIR_FIXUP_X64_REL32) {
            set_err(err, err_cap, "RIP-relative memory relocation to external symbol is not supported");
            return false;
        }
        set_err(err, err_cap, "unsupported external relocation kind for x86-64");
        return false;
    case ASSEMBLAIR_TARGET_AARCH64:
        if (fixup->kind == ASSEMBLAIR_FIXUP_AARCH64_BRANCH26 ||
            fixup->kind == ASSEMBLAIR_FIXUP_AARCH64_CALL26) {
            if (insn_size != 4 || fixup->field_offset != 0 ||
                fixup->addend != 0 || (insn_off % 4) != 0) {
                set_err(err, err_cap, "invalid AArch64 external branch relocation");
                return false;
            }
            *out_reloc_off = insn_off;
            *out_addend = 0;
            return true;
        }
        if (fixup->kind == ASSEMBLAIR_FIXUP_AARCH64_COND19) {
            set_err(err, err_cap, "conditional branch relocation to external symbol is not supported");
            return false;
        }
        set_err(err, err_cap, "unsupported external relocation kind for AArch64");
        return false;
    case ASSEMBLAIR_TARGET_RV64:
        if (fixup->kind == ASSEMBLAIR_FIXUP_RV64_JAL21) {
            if (insn_size != 4 || fixup->field_offset != 0 ||
                fixup->addend != 0 || (insn_off % 4) != 0) {
                set_err(err, err_cap, "invalid RV64 external jump relocation");
                return false;
            }
            *out_reloc_off = insn_off;
            *out_addend = 0;
            return true;
        }
        if (fixup->kind == ASSEMBLAIR_FIXUP_RV64_BRANCH13) {
            set_err(err, err_cap, "conditional branch relocation to external symbol is not supported");
            return false;
        }
        set_err(err, err_cap, "unsupported external relocation kind for RV64");
        return false;
    case ASSEMBLAIR_TARGET_S390X:
    case ASSEMBLAIR_TARGET_E2K:
        break; /* Both source targets remain raw-only. */
    }
    set_err(err, err_cap, "unsupported target");
    return false;
}
